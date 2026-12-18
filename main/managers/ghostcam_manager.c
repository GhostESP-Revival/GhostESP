#include "managers/ghostcam_manager.h"

#include "sdkconfig.h"

#if defined(CONFIG_GHOSTCAM) && defined(CONFIG_IDF_TARGET_ESP32S3)

#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <string.h>

static const char *TAG = "ghostcam";

/* GhostCam's attached LED is on GPIO7 (active high), shared with the microSD
 * SPI clock (D8/SCK on the Sense expansion board). Only drive it when
 * illumination is requested and the SD bus is idle. */
#define GHOSTCAM_LED_GPIO GPIO_NUM_7
#define GHOSTCAM_BATTERY_CHANNEL ADC_CHANNEL_0 /* GPIO1 on ESP32-S3 */
#define GHOSTCAM_ADC_SAMPLES 8

typedef struct {
    int mv;
    uint8_t percentage;
} ghostcam_soc_point_t;

static const ghostcam_soc_point_t s_soc_curve[] = {
    {3000, 0},
    {3300, 5},
    {3500, 15},
    {3600, 25},
    {3700, 40},
    {3800, 55},
    {3900, 70},
    {4000, 82},
    {4100, 92},
    {4200, 100},
};

static SemaphoreHandle_t s_mutex;
static bool s_initialized;
static bool s_led_enabled;
static uint8_t s_led_brightness = 100;
static bool s_led_owned;
static bool s_sd_active;
static bool s_flash_override_active;
static bool s_flash_override_on;
static esp_pm_lock_handle_t s_camera_pm_lock;
static bool s_camera_power_active;

static adc_oneshot_unit_handle_t s_adc_unit;
static adc_cali_handle_t s_adc_cali;
static bool s_adc_ready;
static bool s_adc_attempted;
static int s_filtered_mv = -1;

bool ghostcam_manager_is_supported(void) {
    return true;
}

static uint8_t ghostcam_voltage_to_percentage(int mv) {
    const size_t count = sizeof(s_soc_curve) / sizeof(s_soc_curve[0]);

    if (mv <= s_soc_curve[0].mv) return s_soc_curve[0].percentage;
    if (mv >= s_soc_curve[count - 1].mv) return s_soc_curve[count - 1].percentage;

    for (size_t i = 1; i < count; ++i) {
        if (mv <= s_soc_curve[i].mv) {
            const ghostcam_soc_point_t *low = &s_soc_curve[i - 1];
            const ghostcam_soc_point_t *high = &s_soc_curve[i];
            int mv_range = high->mv - low->mv;
            int pct_range = high->percentage - low->percentage;
            return (uint8_t)(low->percentage +
                             (pct_range * (mv - low->mv)) / mv_range);
        }
    }

    return s_soc_curve[count - 1].percentage;
}

static bool ghostcam_led_should_be_on_locked(void) {
    /* The shared pin is on/off only; brightness is kept for API compatibility
     * but must not stop an explicit enable from lighting the LED. */
    return s_flash_override_active ? s_flash_override_on : s_led_enabled;
}

/* With the LED off, leave the clock entirely to SPI. In particular, avoid
 * resetting its mux or changing drive strength on every mount and status poll. */
static esp_err_t ghostcam_apply_led_locked(void) {
    bool drive = !s_sd_active && ghostcam_led_should_be_on_locked();
    if (drive == s_led_owned) return ESP_OK;

    esp_err_t ret = gpio_set_level(GHOSTCAM_LED_GPIO, drive ? 1 : 0);
    if (ret == ESP_OK) {
        ret = gpio_set_direction(GHOSTCAM_LED_GPIO, drive ? GPIO_MODE_OUTPUT : GPIO_MODE_DISABLE);
    }
    if (ret == ESP_OK) s_led_owned = drive;
    return ret;
}

static void ghostcam_init_adc(void) {
    s_adc_attempted = true;
    adc_oneshot_unit_init_cfg_t unit_config = {
        .unit_id = ADC_UNIT_1,
    };
    esp_err_t ret = adc_oneshot_new_unit(&unit_config, &s_adc_unit);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Battery ADC unit init failed: %s", esp_err_to_name(ret));
        return;
    }

    adc_oneshot_chan_cfg_t channel_config = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ret = adc_oneshot_config_channel(s_adc_unit,
                                     GHOSTCAM_BATTERY_CHANNEL,
                                     &channel_config);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Battery ADC channel init failed: %s", esp_err_to_name(ret));
        return;
    }

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_config = {
        .unit_id = ADC_UNIT_1,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ret = adc_cali_create_scheme_curve_fitting(&cali_config, &s_adc_cali);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Battery ADC calibration unavailable: %s", esp_err_to_name(ret));
    }
#endif

    s_adc_ready = true;
}

esp_err_t ghostcam_manager_init(void) {
    if (!ghostcam_manager_is_supported()) return ESP_ERR_NOT_SUPPORTED;
    if (s_initialized) return ESP_OK;

    s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;

    s_initialized = true;
    s_led_enabled = false;
    s_led_brightness = 100;
    s_flash_override_active = false;
    s_flash_override_on = false;
    s_led_owned = false;
    ghostcam_manager_power_init();

    ESP_LOGI(TAG, "GhostCam manager initialized (LED GPIO7 off, ADC lazy)");
    return ESP_OK;
}

void ghostcam_manager_power_init(void) {
#ifdef CONFIG_PM_ENABLE
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = 80,
        .light_sleep_enable = false,
    };
    esp_err_t err = esp_pm_configure(&pm_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Camera power management config failed: %s", esp_err_to_name(err));
        return;
    }
    err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "ghostcam_cam", &s_camera_pm_lock);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Camera PM lock create failed: %s", esp_err_to_name(err));
        s_camera_pm_lock = NULL;
        return;
    }
    ESP_LOGI(TAG, "CPU scaling enabled: %d MHz idle, %d MHz camera active",
             80, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
#endif
}

void ghostcam_manager_power_set_active(bool active) {
#ifdef CONFIG_PM_ENABLE
    if (!s_camera_pm_lock || active == s_camera_power_active) return;
    if (active) {
        if (esp_pm_lock_acquire(s_camera_pm_lock) == ESP_OK) {
            s_camera_power_active = true;
        }
    } else {
        if (esp_pm_lock_release(s_camera_pm_lock) == ESP_OK) {
            s_camera_power_active = false;
        }
    }
#else
    (void)active;
#endif
}

static bool ghostcam_read_battery_locked(ghostcam_battery_t *out) {
    if (!s_adc_ready) return false;

    int raw_total = 0;
    for (int i = 0; i < GHOSTCAM_ADC_SAMPLES; ++i) {
        int raw = 0;
        if (adc_oneshot_read(s_adc_unit, GHOSTCAM_BATTERY_CHANNEL, &raw) != ESP_OK) {
            return false;
        }
        raw_total += raw;
    }

    int raw = raw_total / GHOSTCAM_ADC_SAMPLES;
    int measured_mv = 0;
    if (s_adc_cali && adc_cali_raw_to_voltage(s_adc_cali, raw, &measured_mv) != ESP_OK) {
        measured_mv = (raw * 3300) / 4095;
    } else if (!s_adc_cali) {
        measured_mv = (raw * 3300) / 4095;
    }

    /* The 1M/1M divider presents half of the pack voltage to GPIO1. */
    int battery_mv = measured_mv * 2;
    if (battery_mv < 2500 || battery_mv > 4500) return false;

    if (s_filtered_mv < 0) {
        s_filtered_mv = battery_mv;
    } else {
        s_filtered_mv = (s_filtered_mv * 3 + battery_mv) / 4;
    }

    out->available = true;
    out->voltage_mv = s_filtered_mv;
    out->percentage = ghostcam_voltage_to_percentage(s_filtered_mv);
    /* GPIO1 only measures pack voltage; this board has no charger signal here. */
    out->charging = false;
    return true;
}

bool ghostcam_manager_get_battery(ghostcam_battery_t *out) {
    if (!out) return false;
    *out = (ghostcam_battery_t){
        .available = false,
        .voltage_mv = -1,
        .percentage = -1,
        .charging = false,
    };

    if (!ghostcam_manager_is_supported() || !s_initialized || !s_mutex) return false;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) return false;
    if (!s_adc_ready && !s_adc_attempted) ghostcam_init_adc();
    bool available = ghostcam_read_battery_locked(out);
    xSemaphoreGive(s_mutex);
    return available;
}

void ghostcam_manager_get_led(ghostcam_led_t *out) {
    if (!out) return;
    *out = (ghostcam_led_t){
        .enabled = false,
        .brightness = 0,
        .sd_active = false,
    };

    if (!ghostcam_manager_is_supported() || !s_mutex) return;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) return;
    out->enabled = s_led_enabled;
    out->brightness = s_led_brightness;
    out->sd_active = s_sd_active;
    xSemaphoreGive(s_mutex);
}

esp_err_t ghostcam_manager_set_led(bool enabled, uint8_t brightness) {
    if (!ghostcam_manager_is_supported()) return ESP_ERR_NOT_SUPPORTED;
    if (brightness > 100) return ESP_ERR_INVALID_ARG;
    if (!s_initialized || !s_mutex) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;

    s_led_enabled = enabled;
    s_led_brightness = brightness;
    esp_err_t ret = ghostcam_apply_led_locked();
    bool on = ghostcam_led_should_be_on_locked();
    ESP_LOGI(TAG, "LED %s request: enabled=%d brightness=%u sd_active=%d override=%d/%d ret=%s -> %s",
             enabled ? "on" : "off", enabled, (unsigned)brightness, s_sd_active,
             s_flash_override_active, s_flash_override_on, esp_err_to_name(ret),
             s_sd_active ? "deferred (SD owns GPIO7)" :
             (on ? "GPIO7 HIGH (LED on)" : "GPIO7 released (LED off)"));
    xSemaphoreGive(s_mutex);
    return ret;
}

esp_err_t ghostcam_manager_set_flash_override(bool active, bool enabled) {
    if (!ghostcam_manager_is_supported()) return ESP_ERR_NOT_SUPPORTED;
    if (!s_initialized || !s_mutex) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;

    s_flash_override_active = active;
    s_flash_override_on = active && enabled;
    esp_err_t ret = ghostcam_apply_led_locked();
    ESP_LOGI(TAG, "Flash override active=%d on=%d sd_active=%d", active, enabled, s_sd_active);
    xSemaphoreGive(s_mutex);
    return ret;
}

esp_err_t ghostcam_manager_sd_mount_begin(void) {
    // With no LED manager initialized, the pin has never been claimed.
    if (!s_mutex) return ESP_OK;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;

    esp_err_t ret = ESP_OK;
    if (!s_sd_active) {
        s_sd_active = true;
        ret = ghostcam_apply_led_locked();
        if (ret != ESP_OK) {
            s_sd_active = false;
            ESP_LOGW(TAG, "LED release failed: %s", esp_err_to_name(ret));
        } else {
            ESP_LOGI(TAG, "SD owns GPIO7 (LED released)");
        }
    }
    xSemaphoreGive(s_mutex);
    return ret;
}

void ghostcam_manager_sd_mount_end(void) {
    if (!ghostcam_manager_is_supported() || !s_mutex) return;
    if (xSemaphoreTake(s_mutex, portMAX_DELAY) != pdTRUE) return;

    if (s_sd_active) {
        s_sd_active = false;
        esp_err_t ret = ghostcam_apply_led_locked();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "LED restore failed: %s", esp_err_to_name(ret));
        } else {
            ESP_LOGI(TAG, "SD released GPIO7, LED %s", s_led_owned ? "on" : "off");
        }
    }
    xSemaphoreGive(s_mutex);
}

#else

bool ghostcam_manager_is_supported(void) { return false; }
esp_err_t ghostcam_manager_init(void) { return ESP_ERR_NOT_SUPPORTED; }

bool ghostcam_manager_get_battery(ghostcam_battery_t *out) {
    if (!out) return false;
    *out = (ghostcam_battery_t){
        .available = false,
        .voltage_mv = -1,
        .percentage = -1,
        .charging = false,
    };
    return false;
}

void ghostcam_manager_get_led(ghostcam_led_t *out) {
    if (!out) return;
    *out = (ghostcam_led_t){
        .enabled = false,
        .brightness = 0,
        .sd_active = false,
    };
}

esp_err_t ghostcam_manager_set_led(bool enabled, uint8_t brightness) {
    (void)enabled;
    (void)brightness;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t ghostcam_manager_set_flash_override(bool active, bool enabled) {
    (void)active;
    (void)enabled;
    return ESP_ERR_NOT_SUPPORTED;
}

void ghostcam_manager_power_init(void) {}
void ghostcam_manager_power_set_active(bool active) { (void)active; }

esp_err_t ghostcam_manager_sd_mount_begin(void) { return ESP_OK; }
void ghostcam_manager_sd_mount_end(void) {}

#endif
