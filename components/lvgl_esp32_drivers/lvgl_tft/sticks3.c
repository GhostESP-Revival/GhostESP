/**
 * @file sticks3.c
 *
 * M5Stack StickS3 board bring-up. Register map from the "M5PM1 Chip User
 * Manual" V1.9, wiring from the StickS3 schematic V0.6.
 */
#include "sticks3.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl_i2c/i2c_manager.h"

#define TAG "STICKS3"

#define KEY1_GPIO 11
#define KEY2_GPIO 12

#define PM1_PORT I2C_NUM_0
#define PM1_ADDR 0x6E

#define PM1_REG_DEVICE_ID  0x00
#define PM1_REG_PWR_CFG    0x06
#define PM1_REG_I2C_CFG    0x09
#define PM1_REG_GPIO_MODE  0x10 /* 1 = output */
#define PM1_REG_GPIO_OUT   0x11
#define PM1_REG_GPIO_DRV   0x13 /* 1 = open drain */
#define PM1_REG_GPIO_FUNC0 0x16 /* two bits per pin, 00 = GPIO */
#define PM1_REG_VBAT_L     0x22 /* millivolts, little endian */
#define PM1_REG_VIN_L      0x24

#define PM1_DEVICE_ID    0x50
#define PM1_PWR_BOOST_5V (1U << 3) /* Grove, Hat and infrared supply */
#define PM1_PYG2_L3B_EN  (1U << 2) /* LCD, microphone and speaker rail */
#define PM1_PYG2_FUNC    (3U << 4)
#define PM1_PYG3_SPK_EN  (1U << 3) /* speaker amplifier */
#define PM1_PYG3_FUNC    (3U << 6)

#define USB_PRESENT_MV 4500

static bool s_done;
static esp_err_t s_result = ESP_FAIL;

/* The bus is shared and a sleeping controller needs more than 100 ms to answer,
 * so every transfer is retried. The controller starts at 100 kHz. */
static esp_err_t reg_read(uint8_t reg, uint8_t *data, uint16_t len)
{
    esp_err_t ret = ESP_FAIL;
    for (int i = 0; i < 8 && ret != ESP_OK; i++) {
        ret = lvgl_i2c_read(PM1_PORT, PM1_ADDR, reg, data, len);
        if (ret != ESP_OK) vTaskDelay(pdMS_TO_TICKS(30));
    }
    return ret;
}

static esp_err_t reg_update(uint8_t reg, uint8_t clear, uint8_t set)
{
    uint8_t value = 0;
    esp_err_t ret = reg_read(reg, &value, 1);
    if (ret != ESP_OK) return ret;
    value = (uint8_t)((value & ~clear) | set);
    ret = ESP_FAIL;
    for (int i = 0; i < 8 && ret != ESP_OK; i++) {
        ret = lvgl_i2c_write(PM1_PORT, PM1_ADDR, reg, &value, 1);
        if (ret != ESP_OK) vTaskDelay(pdMS_TO_TICKS(30));
    }
    return ret;
}

static void keys_init(void)
{
    const gpio_config_t keys = {
        .pin_bit_mask = (1ULL << KEY1_GPIO) | (1ULL << KEY2_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&keys));
}

esp_err_t sticks3_init(void)
{
    if (s_done) return s_result;
    s_done = true;

    keys_init();

    esp_err_t ret = lvgl_i2c_init(PM1_PORT);
    if (ret == ESP_ERR_INVALID_STATE) ret = ESP_OK; /* already installed */

    uint8_t id = 0;
    if (ret == ESP_OK) ret = reg_read(PM1_REG_DEVICE_ID, &id, 1);
    if (ret == ESP_OK && id != PM1_DEVICE_ID) ret = ESP_ERR_NOT_FOUND;

    /* No I2C idle sleep. */
    if (ret == ESP_OK) ret = reg_update(PM1_REG_I2C_CFG, 0x0F, 0);

    /* L3B on: set the level before the pin becomes an output. */
    if (ret == ESP_OK) ret = reg_update(PM1_REG_GPIO_FUNC0, PM1_PYG2_FUNC, 0);
    if (ret == ESP_OK) ret = reg_update(PM1_REG_GPIO_DRV, PM1_PYG2_L3B_EN, 0);
    if (ret == ESP_OK) ret = reg_update(PM1_REG_GPIO_OUT, 0, PM1_PYG2_L3B_EN);
    if (ret == ESP_OK) ret = reg_update(PM1_REG_GPIO_MODE, 0, PM1_PYG2_L3B_EN);

    /* Speaker amplifier off: audio is not used and infrared reception needs it off. */
    if (ret == ESP_OK) ret = reg_update(PM1_REG_GPIO_FUNC0, PM1_PYG3_FUNC, 0);
    if (ret == ESP_OK) ret = reg_update(PM1_REG_GPIO_DRV, PM1_PYG3_SPK_EN, 0);
    if (ret == ESP_OK) ret = reg_update(PM1_REG_GPIO_OUT, PM1_PYG3_SPK_EN, 0);
    if (ret == ESP_OK) ret = reg_update(PM1_REG_GPIO_MODE, 0, PM1_PYG3_SPK_EN);

    /* The infrared LED and receiver are powered from the 5 V rail. */
    if (ret == ESP_OK) ret = reg_update(PM1_REG_PWR_CFG, 0, PM1_PWR_BOOST_5V);

    if (ret == ESP_OK) vTaskDelay(pdMS_TO_TICKS(100));

    s_result = ret;
    if (ret == ESP_OK) ESP_LOGI(TAG, "board ready");
    else ESP_LOGE(TAG, "board bring-up failed: %s", esp_err_to_name(ret));
    return ret;
}

esp_err_t sticks3_read_power(uint16_t *battery_mv, bool *usb_present)
{
    if (s_result != ESP_OK) return s_result;

    uint8_t raw[4];
    esp_err_t ret = reg_read(PM1_REG_VBAT_L, raw, 2);
    if (ret == ESP_OK) ret = reg_read(PM1_REG_VIN_L, raw + 2, 2);
    if (ret != ESP_OK) return ret;

    *battery_mv = (uint16_t)(raw[0] | (raw[1] << 8));
    *usb_present = (uint16_t)(raw[2] | (raw[3] << 8)) >= USB_PRESENT_MV;
    return ESP_OK;
}

bool sticks3_key_pressed(int key)
{
    return gpio_get_level(key == 0 ? KEY1_GPIO : KEY2_GPIO) == 0; /* active low */
}
