#include "managers/camera_stream_manager.h"
#include "managers/ap_manager.h"
#include "managers/ghostcam_manager.h"
#include "managers/motion_detector_manager.h"
#include "managers/sd_card_manager.h"
#include "managers/settings_manager.h"
#include "managers/wifi_manager.h"
#include "scans/wifi/ap_scan.h"
#include "core/glog.h"
#include "core/serial_manager.h"
#include "core/utils.h"
#include "sdkconfig.h"
#include "esp_camera.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "driver/temperature_sensor.h"
#include "nvs.h"
#include "img_converters.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "netinet/tcp.h"
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <sys/time.h>
#include <unistd.h>

static const char *TAG = "camera_stream";

#define CAMERA_THERMAL_SHUTDOWN_C 65.0f
#define CAMERA_THERMAL_RESUME_C 55.0f
#define CAMERA_THERMAL_POLL_MS 1000
#define CAMERA_THERMAL_TEMP_INVALID INT_MIN

static volatile bool stream_running = false;
static volatile bool stream_active = false;
static SemaphoreHandle_t s_camera_mutex;

static temperature_sensor_handle_t s_thermal_sensor;
static TaskHandle_t s_thermal_task;
static volatile int s_temperature_decic = CAMERA_THERMAL_TEMP_INVALID;
static volatile bool s_thermal_shutdown = false;

static CameraStreamState stream_state = {
    .is_running = false,
    .quality = 80,
    .frame_size = FRAMESIZE_SVGA,
    .fps_target = 15,
    .using_psram = false,
    .client_count = 0,
    .frames_sent = 0,
    .vflip = false,
    .hmirror = false,
};

/* Values last programmed into the camera hardware. Commands only update
 * stream_state; the stream handler applies pending changes between frames so
 * the sensor/SCCB and camera driver are never reconfigured concurrently with
 * an active frame capture. */
static int s_applied_frame_size = -1;
static int s_applied_quality = -1;
static framesize_t s_sensor_max_frame_size = FRAMESIZE_UXGA;

typedef struct {
    const char *name;
    int size;
} framesize_entry_t;

static const framesize_entry_t framesize_table[] = {
    {"QQVGA", FRAMESIZE_QQVGA},
    {"QVGA",  FRAMESIZE_QVGA},
    {"VGA",   FRAMESIZE_VGA},
    {"SVGA",  FRAMESIZE_SVGA},
    {"XGA",   FRAMESIZE_XGA},
    {"SXGA",  FRAMESIZE_SXGA},
    {"UXGA",  FRAMESIZE_UXGA},
};
#define FRAMESIZE_TABLE_LEN (sizeof(framesize_table) / sizeof(framesize_table[0]))

static const char *framesize_to_name(int size) {
    for (int i = 0; i < (int)FRAMESIZE_TABLE_LEN; i++) {
        if (framesize_table[i].size == size) return framesize_table[i].name;
    }
    return "UNKNOWN";
}

#define CAMERA_NVS_NAMESPACE "camera_cfg"

static void camera_save_setting(const char *key, uint8_t value) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(CAMERA_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, key, value);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) glog("[CAM_STREAM] Cannot save %s: %s\n", key, esp_err_to_name(err));
}

static void camera_load_settings(void) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(CAMERA_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return;
    if (err != ESP_OK) {
        glog("[CAM_STREAM] Cannot load settings: %s\n", esp_err_to_name(err));
        return;
    }
    uint8_t value;
    if (nvs_get_u8(h, "resolution", &value) == ESP_OK) {
        for (size_t i = 0; i < FRAMESIZE_TABLE_LEN; ++i) {
            if (value == framesize_table[i].size) {
                stream_state.frame_size = value;
                break;
            }
        }
    }
    if (nvs_get_u8(h, "quality", &value) == ESP_OK && value >= 1 && value <= 100)
        stream_state.quality = value;
    if (nvs_get_u8(h, "fps", &value) == ESP_OK && value >= 1 && value <= 30)
        stream_state.fps_target = value;
    if (nvs_get_u8(h, "vflip", &value) == ESP_OK && value <= 1)
        stream_state.vflip = value != 0;
    if (nvs_get_u8(h, "hmirror", &value) == ESP_OK && value <= 1)
        stream_state.hmirror = value != 0;
    nvs_close(h);
}

static void camera_thermal_task(void *arg);
static bool camera_thermal_read(float *out_celsius);

bool camera_stream_get_temperature_c(float *out_celsius) {
    int decic = s_temperature_decic;
    if (decic == CAMERA_THERMAL_TEMP_INVALID) return false;
    if (out_celsius) *out_celsius = (float)decic / 10.0f;
    return true;
}

bool camera_stream_is_thermal_shutdown(void) {
    return s_thermal_shutdown;
}

static void camera_thermal_start(void) {
    if (s_thermal_sensor || s_thermal_task) return;

    const temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
    esp_err_t err = temperature_sensor_install(&config, &s_thermal_sensor);
    if (err != ESP_OK) {
        s_thermal_sensor = NULL;
        glog("[CAM_THERMAL] Temperature sensor unavailable: %s\n", esp_err_to_name(err));
        return;
    }
    float celsius = 0.0f;
    if (camera_thermal_read(&celsius)) {
        glog("[CAM_THERMAL] Chip temperature: %.1f C (shutdown %.1f C, resume %.1f C)\n",
             (double)celsius, (double)CAMERA_THERMAL_SHUTDOWN_C, (double)CAMERA_THERMAL_RESUME_C);
    }
    if (xTaskCreate(camera_thermal_task, "cam_thermal", 4096, NULL, 3, &s_thermal_task) != pdPASS) {
        s_thermal_task = NULL;
        temperature_sensor_uninstall(s_thermal_sensor);
        s_thermal_sensor = NULL;
        glog("[CAM_THERMAL] Failed to start temperature monitor\n");
    }
}

void camera_stream_init(void) {
    if (!s_camera_mutex) s_camera_mutex = xSemaphoreCreateMutex();
    if (!s_camera_mutex) glog("[CAM_STREAM] Cannot allocate camera mutex\n");
    stream_state.is_running = false;
    stream_state.frames_sent = 0;
    stream_state.client_count = 0;
    camera_load_settings();
    camera_thermal_start();
    glog("[CAM_STREAM] Initialized (%s, quality %d, %d fps)\n",
         framesize_to_name(stream_state.frame_size), stream_state.quality, stream_state.fps_target);
}

static void camera_log_psram(const char *phase) {
    multi_heap_info_t info = {0};
    heap_caps_get_info(&info, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "PSRAM[%s] free=%u largest=%u free_blocks=%u", phase,
             (unsigned)info.total_free_bytes, (unsigned)info.largest_free_block,
             (unsigned)info.free_blocks);
}

static bool init_camera_stream(void) {
    bool has_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;

    camera_config_t config = {
        .pin_pwdn = CONFIG_CAM_PIN_PWDN,
        .pin_reset = CONFIG_CAM_PIN_RESET,
        .pin_xclk = CONFIG_CAM_PIN_XCLK,
        .pin_sccb_sda = CONFIG_CAM_PIN_SIOD,
        .pin_sccb_scl = CONFIG_CAM_PIN_SIOC,
        .pin_d7 = CONFIG_CAM_PIN_D7,
        .pin_d6 = CONFIG_CAM_PIN_D6,
        .pin_d5 = CONFIG_CAM_PIN_D5,
        .pin_d4 = CONFIG_CAM_PIN_D4,
        .pin_d3 = CONFIG_CAM_PIN_D3,
        .pin_d2 = CONFIG_CAM_PIN_D2,
        .pin_d1 = CONFIG_CAM_PIN_D1,
        .pin_d0 = CONFIG_CAM_PIN_D0,
        .pin_vsync = CONFIG_CAM_PIN_VSYNC,
        .pin_href = CONFIG_CAM_PIN_HREF,
        .pin_pclk = CONFIG_CAM_PIN_PCLK,
        .xclk_freq_hz = 20000000,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_JPEG,
        .frame_size = stream_state.frame_size,
        .jpeg_quality = stream_state.quality,
        /* Prefer triple buffering, keeping resolution and JPEG quality fixed
         * even if only one or two contiguous buffers fit on reconnect. */
        .fb_count = has_psram ? 3 : 1,
        .fb_location = has_psram ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM,
        .grab_mode = CAMERA_GRAB_LATEST_ADAPTIVE,
    };

    camera_log_psram("before init");
    esp_err_t err = esp_camera_init(&config);
    camera_log_psram(err == ESP_OK ? "after init" : "init failed");
    if (err != ESP_OK) {
        glog("[CAM_STREAM] Camera init failed: %s\n", esp_err_to_name(err));
        return false;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        camera_sensor_info_t *info = esp_camera_sensor_get_info(&s->id);
        if (info) s_sensor_max_frame_size = info->max_size;
        s->set_brightness(s, 0);
        s->set_contrast(s, 1);
        // Keep the default colour matrix and use auto white balance at UXGA.
        if (s->id.PID == OV3660_PID && config.frame_size == FRAMESIZE_UXGA) {
            if (s->set_whitebal) s->set_whitebal(s, 1);
            if (s->set_wb_mode) s->set_wb_mode(s, 0);
        } else {
            s->set_saturation(s, 0);
        }
        s->set_sharpness(s, 1);
    }
    s_applied_frame_size = stream_state.frame_size;
    s_applied_quality = stream_state.quality;

    stream_state.using_psram = has_psram;

    glog("[CAM_STREAM] Camera: %s JPEG quality=%d (%s buffers)\n",
         framesize_to_name(stream_state.frame_size),
         stream_state.quality,
         has_psram ? "PSRAM" : "DRAM");
    return true;
}

/* stream_running arms the endpoint. The driver and CPU boost belong only
 * to a connected viewer or a plugin holding the capture mutex. */
static bool camera_lock(void) {
    return s_camera_mutex && xSemaphoreTake(s_camera_mutex, portMAX_DELAY) == pdTRUE;
}

static esp_err_t camera_deinit_locked(void) {
    if (s_applied_frame_size < 0) return ESP_OK;
    camera_log_psram("before deinit");
    esp_err_t err = esp_camera_deinit();
    camera_log_psram("after deinit");
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Camera deinit failed: %s", esp_err_to_name(err));
    }
    s_applied_frame_size = -1;
    s_applied_quality = -1;
    stream_state.using_psram = false;
    return err;
}

static void camera_idle_locked(void) {
    esp_err_t err = camera_deinit_locked();
    ghostcam_manager_power_set_active(false);
    if (err == ESP_OK) glog("[CAM_STREAM] Idle, camera driver stopped\n");
}

esp_err_t camera_stream_start(void) {
    if (!camera_lock()) return ESP_ERR_NO_MEM;
    esp_err_t result = ESP_OK;
    if (s_thermal_shutdown) {
        result = ESP_ERR_INVALID_STATE;
    } else if (!stream_running) {
        if (stream_active || !motion_detector_stop()) {
            result = ESP_ERR_INVALID_STATE;
        } else {
            stream_state.frames_sent = 0;
            stream_state.is_running = true;
            stream_running = true;
            glog("[CAM_STREAM] Ready, waiting for viewer\n");
        }
    }
    xSemaphoreGive(s_camera_mutex);
    return result;
}

void camera_stream_stop(void) {
    if (!camera_lock()) return;
    stream_running = false;
    stream_state.is_running = false;
    xSemaphoreGive(s_camera_mutex);

    /* Only the stream worker can return its outstanding frame and tear down
     * hardware. Never deinitialize underneath a blocked socket write. */
    for (int i = 0; stream_active && i < 60; ++i) vTaskDelay(pdMS_TO_TICKS(50));
    if (stream_active) glog("[CAM_STREAM] Waiting for viewer to release camera\n");
}

esp_err_t camera_stream_start_motion(void) {
    camera_stream_stop();
    if (!camera_lock()) return ESP_ERR_NO_MEM;
    esp_err_t result = (s_thermal_shutdown || stream_active || stream_running)
                       ? ESP_ERR_INVALID_STATE : motion_detector_start();
    xSemaphoreGive(s_camera_mutex);
    return result;
}

/* Leave the mutex held until the plugin returns its JPEG, or until a
 * viewer has claimed the camera. This also excludes resolution changes. */
static bool camera_begin_locked_capture(bool viewer) {
    if (!camera_lock()) return false;
    if (s_thermal_shutdown ||
        (viewer && (!stream_running || stream_active)) ||
        g_motion_detector.is_running || !motion_detector_stop()) {
        xSemaphoreGive(s_camera_mutex);
        return false;
    }
    if (s_applied_frame_size < 0) {
        ghostcam_manager_power_set_active(true);
        if (!init_camera_stream()) {
            ghostcam_manager_power_set_active(false);
            xSemaphoreGive(s_camera_mutex);
            return false;
        }
    }
    return true;
}

bool camera_stream_begin_capture(void) {
    return camera_begin_locked_capture(false);
}

void camera_stream_end_capture(void) {
    if (!stream_active) camera_idle_locked();
    xSemaphoreGive(s_camera_mutex);
}

static void camera_release_viewer(void) {
    if (!camera_lock()) return;
    camera_idle_locked();
    stream_active = false;
    xSemaphoreGive(s_camera_mutex);
}

static bool camera_thermal_read(float *out_celsius) {
    if (!s_thermal_sensor) return false;
    if (temperature_sensor_enable(s_thermal_sensor) != ESP_OK) return false;
    float celsius = 0.0f;
    esp_err_t err = temperature_sensor_get_celsius(s_thermal_sensor, &celsius);
    esp_err_t disable_err = temperature_sensor_disable(s_thermal_sensor);
    if (err != ESP_OK || disable_err != ESP_OK || !isfinite(celsius)) return false;
    s_temperature_decic = (int)lroundf(celsius * 10.0f);
    if (out_celsius) *out_celsius = celsius;
    return true;
}

static void camera_thermal_disable_camera(void) {
    camera_stream_stop();
    (void)motion_detector_stop();
    if (!camera_lock()) return;
    if (!stream_active) camera_idle_locked();
    xSemaphoreGive(s_camera_mutex);
}

static void camera_thermal_task(void *arg) {
    (void)arg;
    while (true) {
        float celsius = 0.0f;
        if (camera_thermal_read(&celsius)) {
            if (!s_thermal_shutdown && celsius >= CAMERA_THERMAL_SHUTDOWN_C) {
                s_thermal_shutdown = true;
                glog("[CAM_THERMAL] Chip temperature %.1f C reached %.1f C; disabling camera\n",
                     (double)celsius, (double)CAMERA_THERMAL_SHUTDOWN_C);
                camera_thermal_disable_camera();
            } else if (s_thermal_shutdown && celsius <= CAMERA_THERMAL_RESUME_C) {
                s_thermal_shutdown = false;
                glog("[CAM_THERMAL] Chip temperature %.1f C cooled below %.1f C; camera re-enabled\n",
                     (double)celsius, (double)CAMERA_THERMAL_RESUME_C);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(CAMERA_THERMAL_POLL_MS));
    }
}

void camera_stream_set_quality(int quality) {
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    if (stream_state.quality == quality) return;
    stream_state.quality = quality;
    camera_save_setting("quality", quality);
    glog("[CAM_STREAM] Quality set to %d\n", quality);
}

void camera_stream_set_framesize(const char *name) {
    if (!name) return;

    for (int i = 0; i < (int)FRAMESIZE_TABLE_LEN; i++) {
        if (strcasecmp(framesize_table[i].name, name) == 0) {
            int new_size = framesize_table[i].size;
            if (stream_state.frame_size == new_size) return;
            stream_state.frame_size = new_size;
            camera_save_setting("resolution", new_size);
            glog("[CAM_STREAM] Resolution set to %s\n", name);
            return;
        }
    }
    glog("[CAM_STREAM] Unknown resolution: %s\n", name);
    glog("[CAM_STREAM] Available: QQVGA QVGA VGA SVGA XGA SXGA UXGA\n");
}

void camera_stream_set_fps(int fps) {
    if (fps < 1) fps = 1;
    if (fps > 30) fps = 30;
    if (stream_state.fps_target == fps) return;
    stream_state.fps_target = fps;
    camera_save_setting("fps", fps);
    glog("[CAM_STREAM] Target FPS set to %d\n", fps);
}

/* CLI defaults for browsers without a local preference. The sensor and
 * raw MJPEG stream always keep their native orientation. */
void camera_stream_set_vflip(bool enabled) {
    if (stream_state.vflip == enabled) return;
    stream_state.vflip = enabled;
    camera_save_setting("vflip", enabled);
    glog("[CAM_STREAM] Browser default vertical flip %s\n", enabled ? "on" : "off");
}

void camera_stream_set_hmirror(bool enabled) {
    if (stream_state.hmirror == enabled) return;
    stream_state.hmirror = enabled;
    camera_save_setting("hmirror", enabled);
    glog("[CAM_STREAM] Browser default horizontal mirror %s\n", enabled ? "on" : "off");
}

CameraStreamState camera_stream_get_state(void) {
    stream_state.client_count = stream_active ? 1 : 0;
    return stream_state;
}

esp_err_t camera_stream_api_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;
    char content[256];
    int command_len = req->content_len;
    if (command_len <= 0 || command_len >= (int)sizeof(content)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "Bad request");
        return ESP_FAIL;
    }

    int ret = httpd_req_recv(req, content, command_len);
    if (ret <= 0) {
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
            httpd_resp_send_408(req);
        }
        return ESP_FAIL;
    }
    content[command_len] = '\0';

    cJSON *json = cJSON_Parse(content);
    if (!json) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON *cmd = cJSON_GetObjectItem(json, "command");
    if (!cmd || !cJSON_IsString(cmd)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_sendstr(req, "Missing command");
        cJSON_Delete(json);
        return ESP_FAIL;
    }

    const char *command = cmd->valuestring;

    if (strncmp(command, "camerastream ", 13) == 0 || strcmp(command, "camerastream") == 0) {
        simulateCommand(command);
        httpd_resp_sendstr(req, "OK");
    } else {
        httpd_resp_set_status(req, "403 Forbidden");
        httpd_resp_sendstr(req, "Only camerastream commands allowed");
    }

    cJSON_Delete(json);
    return ESP_OK;
}

/* 0 = unchanged, 1 = camera reinitialized, -1 = unrecoverable failure */
static int camera_stream_apply_pending_config(void) {
    if (!stream_running || s_thermal_shutdown) return -1;

    if ((int)stream_state.frame_size != s_applied_frame_size) {
        int previous_size = s_applied_frame_size;
        int target_size = (int)stream_state.frame_size;
        glog("[CAM_STREAM] Applying resolution %s\n", framesize_to_name(target_size));
        if (camera_deinit_locked() != ESP_OK) return -1;
        vTaskDelay(pdMS_TO_TICKS(10));
        if (!init_camera_stream()) {
            glog("[CAM_STREAM] Failed to apply resolution %s\n",
                 framesize_to_name(target_size));
            if (previous_size >= 0) {
                stream_state.frame_size = (framesize_t)previous_size;
                glog("[CAM_STREAM] Restoring resolution %s\n",
                     framesize_to_name(previous_size));
                if (init_camera_stream()) {
                    camera_save_setting("resolution", previous_size);
                    return 1;
                }
            }
            return -1;
        }
        glog("[CAM_STREAM] Applied resolution %s (%s frame buffers)\n",
             framesize_to_name(stream_state.frame_size),
             stream_state.using_psram ? "PSRAM" : "DRAM");
        return 1;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (!s) return 0;

    if (stream_state.quality != s_applied_quality) {
        if (s->set_quality(s, stream_state.quality) == 0) {
            s_applied_quality = stream_state.quality;
        }
    }
    return 0;
}

static const char *camera_stream_max_resolution_name(void) {
    const char *best = "QQVGA";
    for (int i = 0; i < (int)FRAMESIZE_TABLE_LEN; i++) {
        if (framesize_table[i].size <= (int)s_sensor_max_frame_size) {
            best = framesize_table[i].name;
        }
    }
    return best;
}

esp_err_t camera_stream_status_http_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;

    CameraStreamState st = camera_stream_get_state();
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"error\":\"Failed to allocate status\"}");
    }
    cJSON_AddBoolToObject(root, "running", st.is_running);
    cJSON_AddBoolToObject(root, "camera_active", s_applied_frame_size >= 0);
    cJSON_AddStringToObject(root, "resolution", framesize_to_name(st.frame_size));
    cJSON_AddStringToObject(root, "applied_resolution", framesize_to_name(s_applied_frame_size));
    cJSON_AddStringToObject(root, "max_resolution", camera_stream_max_resolution_name());
    cJSON_AddNumberToObject(root, "quality", st.quality);
    cJSON_AddNumberToObject(root, "fps", st.fps_target);
    cJSON_AddBoolToObject(root, "vflip", st.vflip);
    cJSON_AddBoolToObject(root, "browser_vflip", true);
    cJSON_AddBoolToObject(root, "hmirror", st.hmirror);
    cJSON_AddBoolToObject(root, "browser_hmirror", true);
    cJSON_AddBoolToObject(root, "psram", st.using_psram);
    cJSON_AddBoolToObject(root, "client", st.client_count > 0);
    float temperature_c = 0.0f;
    bool temperature_available = camera_stream_get_temperature_c(&temperature_c);
    cJSON_AddBoolToObject(root, "temperature_available", temperature_available);
    if (temperature_available) {
        cJSON_AddNumberToObject(root, "temperature_c", (double)temperature_c);
    } else {
        cJSON_AddNullToObject(root, "temperature_c");
    }
    cJSON_AddBoolToObject(root, "overheated", s_thermal_shutdown);
    cJSON_AddNumberToObject(root, "thermal_limit_c", CAMERA_THERMAL_SHUTDOWN_C);
    cJSON_AddNumberToObject(root, "thermal_resume_c", CAMERA_THERMAL_RESUME_C);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"error\":\"Failed to serialize status\"}");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, must-revalidate");
    esp_err_t res = httpd_resp_sendstr(req, out);
    free(out);
    return res;
}

static int camera_snapshot_open(char *path, size_t path_len) {
    const char *dir = "/mnt/ghostesp/camera";
    char base[48];
    time_t now = time(NULL);
    if (now > 1600000000) {
        struct tm tmv;
        if (localtime_r(&now, &tmv)) {
            snprintf(base, sizeof(base), "cam_%04d%02d%02d_%02d%02d%02d",
                     tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                     tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        } else {
            snprintf(base, sizeof(base), "cam_%llu",
                     (unsigned long long)(esp_timer_get_time() / 1000000ULL));
        }
    } else {
        snprintf(base, sizeof(base), "cam_%llu",
                 (unsigned long long)(esp_timer_get_time() / 1000000ULL));
    }

    for (int suffix = 0; suffix < 100; suffix++) {
        if (suffix == 0) {
            snprintf(path, path_len, "%s/%s.jpg", dir, base);
        } else {
            snprintf(path, path_len, "%s/%s_%d.jpg", dir, base, suffix);
        }
        // A failed FAT lookup can be an I/O error. Never truncate an existing
        // snapshot if the card stops responding or all suffixes are taken.
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}

static bool camera_snapshot_receive(httpd_req_t *req, uint8_t *dst, size_t len) {
    int timeouts = 0;
    while (len) {
        int n = httpd_req_recv(req, (char *)dst, len);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= 4) continue;
        if (n <= 0) return false;
        dst += n;
        len -= (size_t)n;
        timeouts = 0;
    }
    return true;
}

esp_err_t camera_stream_snapshot_http_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;

    if (req->content_len == 0 || req->content_len > (2 * 1024 * 1024)) {
        httpd_resp_set_status(req, req->content_len > (2 * 1024 * 1024) ? "413 Payload Too Large"
                                                                       : "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"error\":\"Invalid JPEG payload size.\"}");
    }

    // Stream the upload to SD one chunk at a time while capture continues.
    const size_t jpeg_len = (size_t)req->content_len;
    const size_t chunk_size = 4096;
    uint8_t *buf = heap_caps_malloc(chunk_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buf) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"error\":\"Out of memory.\"}");
    }
    char path[160];
    size_t written = 0;
    bool saved = false;
    bool display_was_suspended = false;
    bool mounted = sd_card_jit_begin(&display_was_suspended, true);
    if (mounted) {
        int fd = camera_snapshot_open(path, sizeof(path));
        if (fd >= 0) {
            while (written < jpeg_len) {
                size_t len = jpeg_len - written;
                if (len > chunk_size) len = chunk_size;
                if (!camera_snapshot_receive(req, buf, len)) break;
                if (write(fd, buf, len) != (ssize_t)len) break;
                written += len;
            }
            saved = close(fd) == 0 && written == jpeg_len;
            if (!saved) remove(path);
        }
        sd_card_jit_end(display_was_suspended);
    }
    free(buf);
    if (!mounted) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "{\"error\":\"SD card unavailable.\"}");
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"error\":\"Failed to allocate response.\"}");
    }
    if (!saved) {
        cJSON_AddBoolToObject(root, "saved", false);
        cJSON_AddStringToObject(root, "error", "Failed to write screenshot to SD card.");
        char *out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        if (out) {
            esp_err_t res = httpd_resp_sendstr(req, out);
            free(out);
            return res;
        }
        return httpd_resp_sendstr(req, "{\"error\":\"SD write failed.\"}");
    }

    glog("[CAM_STREAM] Snapshot saved: %s (%u bytes)\n", path, (unsigned)written);
    cJSON_AddBoolToObject(root, "saved", true);
    cJSON_AddStringToObject(root, "path", path);
    cJSON_AddNumberToObject(root, "bytes", (double)written);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"error\":\"Failed to serialize response.\"}");
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t res = httpd_resp_sendstr(req, out);
    free(out);
    return res;
}

/* ======================== Camera motion API ======================== */

static const char *motion_mode_name(int mode) {
    switch (mode) {
        case MOTION_CAPTURE_PHOTO: return "photo";
        case MOTION_CAPTURE_VIDEO: return "video";
        case MOTION_CAPTURE_OFF:
        default: return "off";
    }
}

static const char *motion_flash_name(int mode) {
    switch (mode) {
        case MOTION_FLASH_ON: return "on";
        case MOTION_FLASH_AUTO: return "auto";
        case MOTION_FLASH_OFF:
        default: return "off";
    }
}

static cJSON *camera_motion_status_json(void) {
    bool time_valid = false;
    bool night = motion_detector_get_night_time(&time_valid);
    MotionDetectorState st = motion_detector_get_state();
    st.time_valid = time_valid;
    st.night_time = night;

    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddBoolToObject(root, "running", st.is_running);
    cJSON_AddBoolToObject(root, "webhook_enabled", st.webhook_enabled);
    cJSON_AddBoolToObject(root, "webhook_busy", st.webhook_busy);
    cJSON_AddNumberToObject(root, "webhook_wait_seconds", st.webhook_wait_seconds);
    cJSON_AddStringToObject(root, "mode", motion_mode_name(st.capture_mode));
    cJSON_AddStringToObject(root, "flash", motion_flash_name(st.flash_mode));
    cJSON_AddNumberToObject(root, "clip_seconds", st.clip_seconds);
    cJSON_AddNumberToObject(root, "events", st.motion_count);
    cJSON_AddNumberToObject(root, "threshold", st.threshold);
    cJSON_AddBoolToObject(root, "low_light", st.low_light);
    cJSON_AddNumberToObject(root, "effective_threshold", st.effective_threshold);
    cJSON_AddNumberToObject(root, "interval_ms", st.interval_ms);
    cJSON_AddNumberToObject(root, "trigger_percent", st.trigger_percent);
    cJSON_AddBoolToObject(root, "time_valid", time_valid);
    cJSON_AddBoolToObject(root, "night", night);
    cJSON_AddBoolToObject(root, "led_supported", ghostcam_manager_is_supported());
    cJSON_AddBoolToObject(root, "last_capture_ok", st.last_capture_ok);
    cJSON_AddStringToObject(root, "last_capture", st.last_capture);
    return root;
}

static esp_err_t camera_send_json(httpd_req_t *req, cJSON *root, const char *status) {
    if (!root) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Out of memory\"}");
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"Failed to serialize response\"}");
    }
    if (status) httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, must-revalidate");
    esp_err_t res = httpd_resp_sendstr(req, out);
    free(out);
    return res;
}

#define CAMERA_PEER_LIMIT 16
#define CAMERA_NAME_PREFIX "GhostCam-"

void camera_stream_instance_name(char *name, size_t size) {
    uint8_t mac[6];
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        snprintf(name, size, CAMERA_NAME_PREFIX "%02X%02X%02X", mac[3], mac[4], mac[5]);
    } else {
        strlcpy(name, "GhostCam", size);
    }
}

static bool camera_peer_name_valid(const char *name) {
    const size_t prefix_len = sizeof(CAMERA_NAME_PREFIX) - 1;
    if (!name || strncmp(name, CAMERA_NAME_PREFIX, prefix_len) != 0) return false;
    const char *suffix = name + prefix_len;
    return strlen(suffix) == 6 && strspn(suffix, "0123456789ABCDEF") == 6;
}

/* Only browse an explicitly advertised camera service when the picker opens.
 * Use station A records, never the AP's shared 192.168.4.1 TXT address. */
esp_err_t camera_stream_peers_http_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;
    cJSON *root = cJSON_CreateObject();
    cJSON *peers = root ? cJSON_AddArrayToObject(root, "peers") : NULL;
    if (!peers) {
        cJSON_Delete(root);
        return camera_send_json(req, NULL, NULL);
    }
    char name[24], ip[16];
    camera_stream_instance_name(name, sizeof(name));
    cJSON_AddStringToObject(root, "name", name);
    bool restricted = settings_get_webui_restrict_to_ap(&G_Settings);
    cJSON_AddBoolToObject(root, "ap_only", restricted);
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t info = {0};
    if (!sta || !is_wifi_sta_connected() || esp_netif_get_ip_info(sta, &info) != ESP_OK ||
        !info.ip.addr || !info.netmask.addr) {
        return camera_send_json(req, root, NULL);
    }
    snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
    cJSON_AddStringToObject(root, "ip", ip);
    if (restricted) return camera_send_json(req, root, NULL);

    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ap_info = {0};
    if (ap) esp_netif_get_ip_info(ap, &ap_info);
    mdns_result_t *results = NULL;
    esp_err_t err = mdns_query_ptr(CAMERA_MDNS_SERVICE, "_tcp", 1200, CAMERA_PEER_LIMIT, &results);
    if (err != ESP_OK) cJSON_AddBoolToObject(root, "unavailable", true);
    uint32_t seen[CAMERA_PEER_LIMIT];
    size_t count = 0;
    for (mdns_result_t *r = results; r && count < CAMERA_PEER_LIMIT; r = r->next) {
        if (r->esp_netif != sta || r->port != 80 || !camera_peer_name_valid(r->instance_name)) continue;
        for (mdns_ip_addr_t *a = r->addr; a && count < CAMERA_PEER_LIMIT; a = a->next) {
            if (a->addr.type != ESP_IPADDR_TYPE_V4) continue;
            uint32_t addr = a->addr.u_addr.ip4.addr;
            uint32_t mask = info.netmask.addr;
            if (!addr || addr == info.ip.addr || addr == ap_info.ip.addr || ((addr ^ info.ip.addr) & mask) ||
                !(addr & ~mask) || (addr & ~mask) == ~mask) continue;
            size_t i = 0;
            while (i < count && seen[i] != addr) ++i;
            if (i < count) continue;
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&a->addr.u_addr.ip4));
            cJSON *item = cJSON_CreateObject();
            if (!item) break;
            if (!cJSON_AddStringToObject(item, "name", r->instance_name) ||
                !cJSON_AddStringToObject(item, "ip", ip)) {
                cJSON_Delete(item);
                break;
            }
            cJSON_AddItemToArray(peers, item);
            seen[count++] = addr;
            break;
        }
    }
    if (results) mdns_query_results_free(results);
    return camera_send_json(req, root, NULL);
}

static esp_err_t camera_send_json_error(httpd_req_t *req, const char *status,
                                        const char *message) {
    cJSON *root = cJSON_CreateObject();
    if (root) cJSON_AddStringToObject(root, "error", message);
    return camera_send_json(req, root, status);
}

static int camera_read_json_body(httpd_req_t *req, char *buf, size_t buf_len) {
    if (req->content_len == 0 || req->content_len >= buf_len) return -1;
    size_t got = 0;
    while (got < req->content_len) {
        int ret = httpd_req_recv(req, buf + got, req->content_len - got);
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (ret <= 0) return -1;
        got += (size_t)ret;
    }
    buf[got] = '\0';
    return (int)got;
}

esp_err_t camera_stream_motion_get_http_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;
    return camera_send_json(req, camera_motion_status_json(), NULL);
}

static bool camera_valid_discord_webhook(const char *url) {
    static const char prefix[] = "https://discord.com/api/webhooks/";
    static const char legacy[] = "https://discordapp.com/api/webhooks/";
    if (!url || strlen(url) >= sizeof(g_motion_detector.webhook_url)) return false;
    if (!strncmp(url, prefix, sizeof(prefix) - 1)) url += sizeof(prefix) - 1;
    else if (!strncmp(url, legacy, sizeof(legacy) - 1)) url += sizeof(legacy) - 1;
    else return false;
    size_t digits = strspn(url, "0123456789");
    if (!digits || url[digits] != '/') return false;
    const char *token = url + digits + 1;
    const char *valid = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.";
    return *token && strspn(token, valid) == strlen(token);
}

esp_err_t camera_stream_motion_post_http_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;

    char body[512];
    if (camera_read_json_body(req, body, sizeof(body)) <= 0) {
        return camera_send_json_error(req, "400 Bad Request", "Invalid JSON payload.");
    }
    cJSON *json = cJSON_Parse(body);
    if (!json) {
        return camera_send_json_error(req, "400 Bad Request", "Invalid JSON payload.");
    }

    bool has_enabled = false;
    bool enabled = false;
    int new_mode = -1;
    int new_flash = -1;
    int new_clip = -1;

    cJSON *item = cJSON_GetObjectItemCaseSensitive(json, "enabled");
    if (item) {
        if (!cJSON_IsBool(item)) {
            cJSON_Delete(json);
            return camera_send_json_error(req, "400 Bad Request", "enabled must be boolean.");
        }
        has_enabled = true;
        enabled = cJSON_IsTrue(item);
    }
    item = cJSON_GetObjectItemCaseSensitive(json, "mode");
    if (item) {
        if (!cJSON_IsString(item) || !item->valuestring) {
            cJSON_Delete(json);
            return camera_send_json_error(req, "400 Bad Request", "Invalid motion mode.");
        }
        if (strcmp(item->valuestring, "off") == 0) new_mode = MOTION_CAPTURE_OFF;
        else if (strcmp(item->valuestring, "photo") == 0) new_mode = MOTION_CAPTURE_PHOTO;
        else if (strcmp(item->valuestring, "video") == 0) new_mode = MOTION_CAPTURE_VIDEO;
        else {
            cJSON_Delete(json);
            return camera_send_json_error(req, "400 Bad Request", "Invalid motion mode.");
        }
    }
    item = cJSON_GetObjectItemCaseSensitive(json, "flash");
    if (item) {
        if (!cJSON_IsString(item) || !item->valuestring) {
            cJSON_Delete(json);
            return camera_send_json_error(req, "400 Bad Request", "Invalid flash mode.");
        }
        if (strcmp(item->valuestring, "off") == 0) new_flash = MOTION_FLASH_OFF;
        else if (strcmp(item->valuestring, "on") == 0) new_flash = MOTION_FLASH_ON;
        else if (strcmp(item->valuestring, "auto") == 0) new_flash = MOTION_FLASH_AUTO;
        else {
            cJSON_Delete(json);
            return camera_send_json_error(req, "400 Bad Request", "Invalid flash mode.");
        }
    }
    item = cJSON_GetObjectItemCaseSensitive(json, "clip_seconds");
    if (item) {
        if (!cJSON_IsNumber(item) || item->valuedouble < 1 || item->valuedouble > 10 ||
            floor(item->valuedouble) != item->valuedouble) {
            cJSON_Delete(json);
            return camera_send_json_error(req, "400 Bad Request", "clip_seconds must be 1-10.");
        }
        new_clip = (int)item->valuedouble;
    }
    // The URL contains a secret. Accept it only on POST and return status only.
    cJSON *orientation = cJSON_GetObjectItemCaseSensitive(json, "webhook_orientation");
    if (orientation && (!cJSON_IsNumber(orientation) || orientation->valuedouble != orientation->valueint ||
                        orientation->valueint < 1 || orientation->valueint > 8)) {
        cJSON_Delete(json);
        return camera_send_json_error(req, "400 Bad Request", "Invalid webhook orientation.");
    }
    item = cJSON_GetObjectItemCaseSensitive(json, "webhook_url");
    if (item) {
        if (!cJSON_IsNull(item) &&
            (!cJSON_IsString(item) || !camera_valid_discord_webhook(item->valuestring))) {
            cJSON_Delete(json);
            return camera_send_json_error(req, "400 Bad Request", "Enter a valid Discord webhook URL.");
        }
        esp_err_t err = cJSON_IsNull(item) ? motion_detector_clear_webhook()
                                          : motion_detector_set_webhook(item->valuestring);
        if (err != ESP_OK) {
            cJSON_Delete(json);
            return camera_send_json_error(req, "500 Internal Server Error", "Could not save the webhook.");
        }
    }
    if (orientation && motion_detector_set_webhook_orientation((uint8_t)orientation->valueint) != ESP_OK) {
        cJSON_Delete(json);
        return camera_send_json_error(req, "500 Internal Server Error", "Could not save the webhook orientation.");
    }
    cJSON_Delete(json);

    if (new_mode >= 0) motion_detector_set_capture_mode(new_mode);
    if (new_flash >= 0) motion_detector_set_flash_mode(new_flash);
    if (new_clip >= 0) motion_detector_set_clip_seconds(new_clip);

    bool start_failed = false;
    if (has_enabled) {
        if (enabled && !g_motion_detector.is_running) {
            if (camera_stream_start_motion() != ESP_OK) start_failed = true;
        } else if (!enabled && g_motion_detector.is_running) {
            motion_detector_stop();
        }
    }

    if (start_failed) {
        if (camera_stream_is_thermal_shutdown()) {
            return camera_send_json_error(req, "503 Service Unavailable",
                                          "Camera is too hot. Wait for it to cool down.");
        }
        return camera_send_json_error(req, "500 Internal Server Error",
                                      "Failed to start motion detection.");
    }
    return camera_send_json(req, camera_motion_status_json(), NULL);
}

/* ======================== Camera WiFi API ======================== */

#define CAM_WIFI_MAX_RESULTS 100
#define CAM_WIFI_RETURN_MAX 40
#define CAM_WIFI_SCAN_DONE_BIT BIT0
#define CAM_WIFI_SCAN_TIMEOUT_MS 12000
/* Use ESP-IDF's default active scan timings. Very short active windows miss
 * probe responses on busy channels and report zero networks on some cards. */
#define CAM_WIFI_SCAN_ACTIVE_MIN_MS 0
#define CAM_WIFI_SCAN_ACTIVE_MAX_MS 120
#define CAM_WIFI_SCAN_PASSIVE_MS 360
#define CAM_WIFI_SCAN_HOME_DWELL_MS 30

static SemaphoreHandle_t s_cam_wifi_mutex;
static wifi_ap_record_t *s_cam_wifi_results;
static uint16_t s_cam_wifi_result_count;
static volatile bool s_cam_wifi_scan_running;
static volatile bool s_cam_wifi_scan_exited = true;
static char s_cam_wifi_scan_error[64];
static EventGroupHandle_t s_cam_wifi_scan_events;
static esp_event_handler_instance_t s_cam_wifi_scan_handler;
static bool s_cam_wifi_scan_handler_registered;
static volatile uint32_t s_cam_wifi_scan_done_status;
static volatile uint16_t s_cam_wifi_scan_done_count;

static volatile bool s_cam_wifi_connect_running;
static volatile bool s_cam_wifi_connect_exited = true;
static bool s_cam_wifi_connect_ok;
static char s_cam_wifi_connect_target[65];
static char s_cam_wifi_connect_error[64];

static SemaphoreHandle_t camera_wifi_lock(void) {
    if (!s_cam_wifi_mutex) s_cam_wifi_mutex = xSemaphoreCreateMutex();
    return s_cam_wifi_mutex;
}

static void camera_wifi_lock_take(void) {
    SemaphoreHandle_t m = camera_wifi_lock();
    if (m) xSemaphoreTake(m, portMAX_DELAY);
}

static void camera_wifi_lock_give(void) {
    if (s_cam_wifi_mutex) xSemaphoreGive(s_cam_wifi_mutex);
}

static int camera_wifi_rssi_cmp(const void *a, const void *b) {
    const wifi_ap_record_t *ra = (const wifi_ap_record_t *)a;
    const wifi_ap_record_t *rb = (const wifi_ap_record_t *)b;
    if (ra->rssi < rb->rssi) return 1;
    if (ra->rssi > rb->rssi) return -1;
    return 0;
}

static void camera_wifi_scan_event_handler(void *arg, esp_event_base_t event_base,
                                           int32_t event_id, void *event_data) {
    (void)arg;
    if (event_base != WIFI_EVENT || event_id != WIFI_EVENT_SCAN_DONE) return;
    if (!s_cam_wifi_scan_events || !s_cam_wifi_scan_running) return;
    const wifi_event_sta_scan_done_t *done =
        (const wifi_event_sta_scan_done_t *)event_data;
    s_cam_wifi_scan_done_status = done ? done->status : 1u;
    s_cam_wifi_scan_done_count = done ? (uint16_t)done->number : 0u;
    /* Do not log or take any other lock from the event-loop callback. A slow
     * WebUI log client can block glog; setting the event bit must stay
     * wait-free so the scan worker always wakes. */
    xEventGroupSetBits(s_cam_wifi_scan_events, CAM_WIFI_SCAN_DONE_BIT);
}

static bool camera_wifi_prepare_scan_event(void) {
    if (!s_cam_wifi_scan_events) s_cam_wifi_scan_events = xEventGroupCreate();
    if (!s_cam_wifi_scan_events) return false;
    if (!s_cam_wifi_scan_handler_registered) {
        esp_err_t err = esp_event_handler_instance_register(
            WIFI_EVENT, WIFI_EVENT_SCAN_DONE, camera_wifi_scan_event_handler,
            NULL, &s_cam_wifi_scan_handler);
        if (err != ESP_OK) {
            glog("[CAM_WIFI] Scan event handler registration failed: %s\n",
                 esp_err_to_name(err));
            return false;
        }
        s_cam_wifi_scan_handler_registered = true;
    }
    return true;
}

static void camera_wifi_scan_task(void *arg) {
    (void)arg;
    int64_t started_us = esp_timer_get_time();
    wifi_ap_record_t *records = heap_caps_calloc(CAM_WIFI_MAX_RESULTS,
                                                 sizeof(wifi_ap_record_t),
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!records) records = calloc(CAM_WIFI_MAX_RESULTS, sizeof(wifi_ap_record_t));

    char error[64] = {0};
    uint16_t result_count = 0;
    bool restore_mode = false;
    bool reconnect_hold = false;
    bool restore_ps = false;
    bool sta_was_connected = is_wifi_sta_connected();
    wifi_mode_t original_mode = WIFI_MODE_NULL;
    wifi_ps_type_t original_ps = WIFI_PS_MIN_MODEM;

    glog("[CAM_WIFI] Scan task started\n");

    if (!records) {
        strlcpy(error, "Out of memory", sizeof(error));
        goto done;
    }
    if (!s_cam_wifi_scan_events) {
        strlcpy(error, "Scan event unavailable", sizeof(error));
        goto done;
    }
    xEventGroupClearBits(s_cam_wifi_scan_events, CAM_WIFI_SCAN_DONE_BIT);

    esp_err_t err = esp_wifi_get_mode(&original_mode);
    if (err != ESP_OK) {
        snprintf(error, sizeof(error), "WiFi unavailable (%s)", esp_err_to_name(err));
        goto done;
    }
    if (original_mode == WIFI_MODE_AP) {
        err = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (err != ESP_OK) {
            snprintf(error, sizeof(error), "Scan setup failed (%s)", esp_err_to_name(err));
            goto done;
        }
        restore_mode = true;
    }

    err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_WIFI_STATE && err != ESP_ERR_WIFI_CONN) {
        snprintf(error, sizeof(error), "WiFi start failed (%s)", esp_err_to_name(err));
        goto done;
    }

    /* Keep the background reconnect worker from reconfiguring the STA while
     * the driver is hopping channels. Power save can also make an active scan
     * miss probe responses, so disable it for the duration of the sweep. */
    wifi_manager_set_reconnect_hold(true);
    reconnect_hold = true;
    if (esp_wifi_get_ps(&original_ps) == ESP_OK) {
        restore_ps = true;
        (void)esp_wifi_set_ps(WIFI_PS_NONE);
    } else {
        (void)esp_wifi_set_ps(WIFI_PS_NONE);
    }

    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time = {
            .active = {
                .min = CAM_WIFI_SCAN_ACTIVE_MIN_MS,
                .max = CAM_WIFI_SCAN_ACTIVE_MAX_MS,
            },
            .passive = CAM_WIFI_SCAN_PASSIVE_MS,
        },
        .home_chan_dwell_time = CAM_WIFI_SCAN_HOME_DWELL_MS,
        .coex_background_scan = sta_was_connected,
    };

    glog("[CAM_WIFI] Starting scan (mode=%d, active=%d-%dms, passive=%dms, home=%dms, sta_conn=%d)\n",
         (int)original_mode, CAM_WIFI_SCAN_ACTIVE_MIN_MS, CAM_WIFI_SCAN_ACTIVE_MAX_MS,
         CAM_WIFI_SCAN_PASSIVE_MS, CAM_WIFI_SCAN_HOME_DWELL_MS,
         (int)sta_was_connected);

    for (int attempt = 1; attempt <= 2; ++attempt) {
        s_cam_wifi_scan_done_status = 1;
        s_cam_wifi_scan_done_count = 0;
        xEventGroupClearBits(s_cam_wifi_scan_events, CAM_WIFI_SCAN_DONE_BIT);
        err = esp_wifi_scan_start(&scan_config, false);
        if (err == ESP_ERR_WIFI_STATE) {
            /* The STA keeps retrying a saved network and blocks scans while it
             * is connecting. Abort that attempt so this scan can run. */
            glog("[CAM_WIFI] Scan start returned WIFI_STATE; disconnecting STA and retrying\n");
            (void)esp_wifi_disconnect();
            vTaskDelay(pdMS_TO_TICKS(300));
            xEventGroupClearBits(s_cam_wifi_scan_events, CAM_WIFI_SCAN_DONE_BIT);
            err = esp_wifi_scan_start(&scan_config, false);
        }
        if (err != ESP_OK) {
            glog("[CAM_WIFI] Scan start attempt %d failed: %s (0x%x)\n",
                 attempt, esp_err_to_name(err), (unsigned)err);
            if (attempt == 2) {
                snprintf(error, sizeof(error), "Scan failed (%s)", esp_err_to_name(err));
                goto done;
            }
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }

        EventBits_t bits = xEventGroupWaitBits(s_cam_wifi_scan_events,
                                               CAM_WIFI_SCAN_DONE_BIT, pdTRUE, pdFALSE,
                                               pdMS_TO_TICKS(CAM_WIFI_SCAN_TIMEOUT_MS));
        if (!(bits & CAM_WIFI_SCAN_DONE_BIT)) {
            glog("[CAM_WIFI] Scan timed out after %d ms\n", CAM_WIFI_SCAN_TIMEOUT_MS);
            (void)esp_wifi_scan_stop();
            strlcpy(error, "Scan timed out", sizeof(error));
            goto done;
        }
        glog("[CAM_WIFI] SCAN_DONE attempt %d: status=%u event_count=%u\n",
             attempt, (unsigned)s_cam_wifi_scan_done_status,
             (unsigned)s_cam_wifi_scan_done_count);
        if (s_cam_wifi_scan_done_status != 0 && s_cam_wifi_scan_done_count == 0) {
            snprintf(error, sizeof(error), "Scan failed (driver status %u)",
                     (unsigned)s_cam_wifi_scan_done_status);
            glog("[CAM_WIFI] %s\n", error);
            goto done;
        }

        uint16_t num = 0;
        err = esp_wifi_scan_get_ap_num(&num);
        glog("[CAM_WIFI] get_ap_num: err=%s num=%u\n", esp_err_to_name(err), (unsigned)num);

        /* Fetch with our own maximum capacity regardless of the count above:
         * number is in/out and the driver updates it to the actual result
         * count. This also guarantees the driver's scan buffer is released. */
        uint16_t got = CAM_WIFI_MAX_RESULTS;
        err = esp_wifi_scan_get_ap_records(&got, records);
        if (err != ESP_OK) {
            glog("[CAM_WIFI] Scan get records failed: %s\n", esp_err_to_name(err));
            snprintf(error, sizeof(error), "Failed to read scan results (%s)",
                     esp_err_to_name(err));
            goto done;
        }
        if (got > CAM_WIFI_MAX_RESULTS) got = CAM_WIFI_MAX_RESULTS;
        result_count = got;
        if (result_count > 0) {
            qsort(records, result_count, sizeof(wifi_ap_record_t), camera_wifi_rssi_cmp);
            break;
        }
        if (attempt == 1) {
            glog("[CAM_WIFI] Scan returned 0 networks; retrying once\n");
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
    if (error[0] == '\0') {
        glog("[CAM_WIFI] Scan complete: %u networks in %lld ms\n",
             (unsigned)result_count, (long long)((esp_timer_get_time() - started_us) / 1000));
    } else {
        glog("[CAM_WIFI] Scan failed: %s\n", error);
    }

done:
    if (restore_ps) (void)esp_wifi_set_ps(original_ps);
    if (reconnect_hold) wifi_manager_set_reconnect_hold(false);
    if (restore_mode) (void)esp_wifi_set_mode(original_mode);
    if (sta_was_connected && !is_wifi_sta_connected()) {
        glog("[CAM_WIFI] STA dropped during scan; reconnecting\n");
        wifi_manager_configure_sta_from_settings();
    }

    camera_wifi_lock_take();
    if (error[0] == '\0') {
        free(s_cam_wifi_results);
        s_cam_wifi_results = result_count > 0 ? records : NULL;
        s_cam_wifi_result_count = result_count;
        records = NULL;
        s_cam_wifi_scan_error[0] = '\0';
    } else {
        strlcpy(s_cam_wifi_scan_error, error, sizeof(s_cam_wifi_scan_error));
    }
    free(records);
    s_cam_wifi_scan_running = false;
    s_cam_wifi_scan_exited = true;
    camera_wifi_lock_give();
    vTaskDelete(NULL);
}

typedef struct {
    char ssid[65];
    char password[65];
} camera_wifi_connect_job_t;

static void camera_wifi_connect_task(void *arg) {
    camera_wifi_connect_job_t *job = (camera_wifi_connect_job_t *)arg;
    glog("[CAM_WIFI] Connecting to %s\n", job->ssid);
    wifi_manager_set_manual_disconnect(false);
    wifi_manager_connect_wifi(job->ssid, job->password);
    bool ok = is_wifi_sta_connected();
    if (ok) {
        wifi_manager_start_sntp();
        glog("[CAM_WIFI] Connected to %s\n", job->ssid);
    } else {
        glog("[CAM_WIFI] Connection to %s failed\n", job->ssid);
    }
    camera_wifi_lock_take();
    s_cam_wifi_connect_ok = ok;
    if (!ok) strlcpy(s_cam_wifi_connect_error, "Connection failed",
                     sizeof(s_cam_wifi_connect_error));
    s_cam_wifi_connect_running = false;
    s_cam_wifi_connect_exited = true;
    camera_wifi_lock_give();
    free(job);
    vTaskDelete(NULL);
}

static void camera_wifi_add_connected_info(cJSON *root) {
    bool connected = is_wifi_sta_connected();
    cJSON_AddBoolToObject(root, "connected", connected);
    cJSON_AddStringToObject(root, "saved_ssid", settings_get_sta_ssid(&G_Settings));
    char ssid[65] = {0};
    int rssi = 0;
    int channel = 0;
    if (connected) {
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            memcpy(ssid, ap.ssid, 32);
            ssid[32] = '\0';
            rssi = ap.rssi;
            channel = ap.primary;
        }
    }
    cJSON_AddStringToObject(root, "ssid", ssid);
    cJSON_AddNumberToObject(root, "rssi", rssi);
    cJSON_AddNumberToObject(root, "channel", channel);

    char ip[16] = {0};
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info = {0};
    if (connected && netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK &&
        ip_info.ip.addr != 0) {
        esp_ip4addr_ntoa(&ip_info.ip, ip, sizeof(ip));
    }
    cJSON_AddStringToObject(root, "ip", ip);
}

esp_err_t camera_stream_wifi_status_http_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;

    cJSON *root = cJSON_CreateObject();
    if (!root) return camera_send_json_error(req, "500 Internal Server Error", "Out of memory");
    camera_wifi_add_connected_info(root);

    camera_wifi_lock_take();
    cJSON_AddBoolToObject(root, "scanning", s_cam_wifi_scan_running);
    cJSON_AddStringToObject(root, "scan_error", s_cam_wifi_scan_error);
    cJSON_AddBoolToObject(root, "connecting", s_cam_wifi_connect_running);
    cJSON_AddBoolToObject(root, "connect_ok", s_cam_wifi_connect_ok);
    cJSON_AddStringToObject(root, "connect_target", s_cam_wifi_connect_target);
    cJSON_AddStringToObject(root, "connect_error", s_cam_wifi_connect_error);

    cJSON *networks = cJSON_CreateArray();
    if (networks) {
        uint16_t limit = s_cam_wifi_result_count;
        if (limit > CAM_WIFI_RETURN_MAX) limit = CAM_WIFI_RETURN_MAX;
        for (uint16_t i = 0; i < limit && s_cam_wifi_results; i++) {
            wifi_ap_record_t *rec = &s_cam_wifi_results[i];
            cJSON *net = cJSON_CreateObject();
            if (!net) break;
            char ssid[33] = {0};
            memcpy(ssid, rec->ssid, 32);
            ssid[32] = '\0';
            char bssid[18];
            snprintf(bssid, sizeof(bssid), "%02X:%02X:%02X:%02X:%02X:%02X",
                     rec->bssid[0], rec->bssid[1], rec->bssid[2],
                     rec->bssid[3], rec->bssid[4], rec->bssid[5]);
            cJSON_AddStringToObject(net, "ssid", ssid);
            cJSON_AddStringToObject(net, "bssid", bssid);
            cJSON_AddNumberToObject(net, "rssi", rec->rssi);
            cJSON_AddNumberToObject(net, "channel", rec->primary);
            cJSON_AddBoolToObject(net, "secure", rec->authmode != WIFI_AUTH_OPEN);
            cJSON_AddItemToArray(networks, net);
        }
        cJSON_AddItemToObject(root, "networks", networks);
    }
    camera_wifi_lock_give();

    return camera_send_json(req, root, NULL);
}

esp_err_t camera_stream_wifi_scan_http_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;

    if (ap_scan_is_running()) {
        return camera_send_json_error(req, "409 Conflict", "Another scan is already running.");
    }
    camera_wifi_lock_take();
    bool busy = s_cam_wifi_scan_running || !s_cam_wifi_scan_exited ||
                s_cam_wifi_connect_running;
    if (!busy) {
        s_cam_wifi_scan_running = true;
        s_cam_wifi_scan_exited = false;
        s_cam_wifi_scan_error[0] = '\0';
    }
    camera_wifi_lock_give();
    if (busy) {
        return camera_send_json_error(req, "409 Conflict", "WiFi is busy.");
    }

    if (!camera_wifi_prepare_scan_event()) {
        camera_wifi_lock_take();
        s_cam_wifi_scan_running = false;
        s_cam_wifi_scan_exited = true;
        strlcpy(s_cam_wifi_scan_error, "Scan setup failed", sizeof(s_cam_wifi_scan_error));
        camera_wifi_lock_give();
        return camera_send_json_error(req, "500 Internal Server Error", "Failed to prepare WiFi scan.");
    }

    if (xTaskCreate(camera_wifi_scan_task, "cam_wifi_scan", 4096, NULL, 4, NULL) != pdPASS) {
        camera_wifi_lock_take();
        s_cam_wifi_scan_running = false;
        s_cam_wifi_scan_exited = true;
        strlcpy(s_cam_wifi_scan_error, "Failed to start scan", sizeof(s_cam_wifi_scan_error));
        camera_wifi_lock_give();
        return camera_send_json_error(req, "500 Internal Server Error", "Failed to start scan.");
    }

    glog("[CAM_WIFI] Scan requested\n");

    cJSON *root = cJSON_CreateObject();
    if (root) cJSON_AddBoolToObject(root, "started", true);
    return camera_send_json(req, root, "202 Accepted");
}

esp_err_t camera_stream_wifi_connect_http_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;

    char body[512];
    if (camera_read_json_body(req, body, sizeof(body)) <= 0) {
        return camera_send_json_error(req, "400 Bad Request", "Invalid JSON payload.");
    }
    cJSON *json = cJSON_Parse(body);
    if (!json) {
        return camera_send_json_error(req, "400 Bad Request", "Invalid JSON payload.");
    }
    cJSON *ssid_item = cJSON_GetObjectItemCaseSensitive(json, "ssid");
    cJSON *pass_item = cJSON_GetObjectItemCaseSensitive(json, "password");
    if (!ssid_item || !cJSON_IsString(ssid_item) || !ssid_item->valuestring ||
        ssid_item->valuestring[0] == '\0') {
        cJSON_Delete(json);
        return camera_send_json_error(req, "400 Bad Request", "SSID is required.");
    }
    const char *ssid = ssid_item->valuestring;
    const char *password = (pass_item && cJSON_IsString(pass_item) && pass_item->valuestring)
                               ? pass_item->valuestring
                               : "";
    if (strlen(ssid) > 32 || strlen(password) > 64) {
        cJSON_Delete(json);
        return camera_send_json_error(req, "400 Bad Request", "Invalid SSID or password.");
    }

    camera_wifi_lock_take();
    bool busy = s_cam_wifi_connect_running || !s_cam_wifi_connect_exited ||
                s_cam_wifi_scan_running;
    if (!busy) {
        s_cam_wifi_connect_running = true;
        s_cam_wifi_connect_exited = false;
        s_cam_wifi_connect_ok = false;
        strlcpy(s_cam_wifi_connect_target, ssid, sizeof(s_cam_wifi_connect_target));
        s_cam_wifi_connect_error[0] = '\0';
    }
    camera_wifi_lock_give();
    if (busy) {
        cJSON_Delete(json);
        return camera_send_json_error(req, "409 Conflict", "WiFi is busy.");
    }

    settings_set_sta_ssid(&G_Settings, ssid);
    settings_set_sta_password(&G_Settings, password);
    settings_save_sta_credentials(&G_Settings);

    camera_wifi_connect_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        camera_wifi_lock_take();
        s_cam_wifi_connect_running = false;
        s_cam_wifi_connect_exited = true;
        s_cam_wifi_connect_error[0] = '\0';
        camera_wifi_lock_give();
        cJSON_Delete(json);
        return camera_send_json_error(req, "500 Internal Server Error", "Out of memory.");
    }
    strlcpy(job->ssid, ssid, sizeof(job->ssid));
    strlcpy(job->password, password, sizeof(job->password));
    cJSON_Delete(json);

    if (xTaskCreate(camera_wifi_connect_task, "cam_wifi_conn", 6144, job, 4, NULL) != pdPASS) {
        free(job);
        camera_wifi_lock_take();
        s_cam_wifi_connect_running = false;
        s_cam_wifi_connect_exited = true;
        strlcpy(s_cam_wifi_connect_error, "Failed to start connection",
                sizeof(s_cam_wifi_connect_error));
        camera_wifi_lock_give();
        return camera_send_json_error(req, "500 Internal Server Error",
                                      "Failed to start connection.");
    }

    cJSON *root = cJSON_CreateObject();
    if (root) {
        cJSON_AddBoolToObject(root, "started", true);
        cJSON_AddStringToObject(root, "ssid", s_cam_wifi_connect_target);
    }
    return camera_send_json(req, root, "202 Accepted");
}

esp_err_t camera_stream_page_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;
    const char *html =
        "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1,viewport-fit=cover\"><meta name=\"theme-color\" content=\"#000\"><title>GhostESP Camera</title><style>\n"
        ":root{color-scheme:dark;--text:#fff;--muted:rgba(255,255,255,.68);--glass:rgba(28,28,30,.78);--line:rgba(255,255,255,.16);--good:#30d158;--warn:#ffd60a;--bad:#ff453a;--mono:ui-monospace,SFMono-Regular,Menlo,Monaco,Consolas,'Liberation Mono',monospace;--body:Inter,ui-sans-serif,system-ui,-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif}\n"
        "*{box-sizing:border-box}[hidden]{display:none!important}html,body{height:100%;margin:0;background:#000;color:var(--text);font-family:var(--body);overflow:hidden;-webkit-font-smoothing:antialiased;-webkit-user-select:none;user-select:none}\n"
        "button,input,select{font:inherit}button{color:inherit;background:none;border:0;cursor:pointer}\n"
        ".camera-app{position:fixed;inset:0;background:#000;overflow:hidden}\n"
        ".viewfinder{position:absolute;inset:0;display:flex;align-items:center;justify-content:center;background:#000}\n"
        ".viewfinder img{display:block;flex:none;width:100%;height:100%;object-fit:contain;background:#000}\n"
        ".loading{position:absolute;inset:0;display:flex;align-items:center;justify-content:center;gap:10px;background:rgba(0,0,0,.25);color:var(--muted);font-size:.72rem;letter-spacing:.12em;text-transform:uppercase;pointer-events:none}\n"
        ".spinner{width:14px;height:14px;border:2px solid var(--line);border-top-color:#fff;border-radius:50%;animation:spin .8s linear infinite}\n"
        "@keyframes spin{to{transform:rotate(360deg)}}\n"
        ".top-bar{position:absolute;top:0;left:0;right:0;z-index:3;display:grid;grid-template-columns:1fr auto 1fr;align-items:center;gap:12px;padding:max(14px,env(safe-area-inset-top)) 16px 28px;background:linear-gradient(180deg,rgba(0,0,0,.64),rgba(0,0,0,0));pointer-events:none}\n"
        ".top-bar>*{pointer-events:auto}.top-left{justify-self:start}.top-right{justify-self:end}\n"
        ".icon-btn{width:44px;height:44px;border-radius:50%;display:inline-flex;align-items:center;justify-content:center;background:var(--glass);border:1px solid var(--line);color:#fff;font-size:1.15rem;line-height:0;transition:background .15s,color .15s,transform .1s}\n"
        ".icon-btn:active{transform:scale(.92)}.icon-btn:disabled{opacity:.35}.icon-btn.active,.icon-btn[aria-pressed='true']{background:#fff;color:#000;border-color:#fff}\n"
        ".icon-btn svg{width:21px;height:21px;display:block;fill:currentColor}\n"
        ".status{display:inline-flex;align-items:center;padding:4px 12px;background:var(--glass);color:#fff;font-weight:600;white-space:nowrap;flex-direction:column;justify-content:center;gap:2px;min-height:44px;min-width:112px;max-width:calc(100vw - 148px);border:1px solid var(--line);border-radius:22px;font-size:.83rem}\n"
        ".status-state{display:flex;align-items:center;gap:5px;max-width:100%;font-size:.7rem;color:var(--muted);letter-spacing:0}\n"
        "#statusText{overflow:hidden;text-overflow:ellipsis}\n"
        "#cameraPicker{width:min(392px,calc(100vw - 28px));max-height:88%;padding:0;background:#1c1c1e;color:#fff;border:1px solid var(--line);border-radius:20px;overscroll-behavior:contain}\n"
        "#cameraPicker::backdrop{background:rgba(0,0,0,.64)}\n"
        "#cameraPicker .sheet-header{padding:6px 16px}\n"
        ".camera-list-body{display:grid;gap:12px;padding:16px;grid-template-columns:minmax(0,1fr)}\n"
        "#currentCamera{font-weight:600;font-size:.92rem;line-height:1.6;padding:0 4px}\n"
        "#cameraPeers:empty{display:none}\n"
        "#cameraPeers a{text-decoration:none;flex-wrap:wrap;gap:4px}\n"
        "#cameraPeers a:hover,#cameraPeers a:focus-visible{background:rgba(10,132,255,.25)}\n"
        "#cameraAddress{display:flex;gap:8px}\n"
        "#cameraAddress input{min-width:0}\n"
        ".status .dot{width:7px;height:7px;border-radius:50%;background:#8e8e93;flex:0 0 auto}.status[data-state='good'] .dot{background:var(--good)}.status[data-state='warn'] .dot{background:var(--warn)}.status[data-state='bad'] .dot{background:var(--bad)}\n"
        ".bottom-bar{position:absolute;left:0;right:0;bottom:0;z-index:3;display:flex;flex-direction:column;align-items:center;gap:18px;padding:38px 18px max(20px,env(safe-area-inset-bottom));background:linear-gradient(0deg,rgba(0,0,0,.78),rgba(0,0,0,0));pointer-events:none}\n"
        ".bottom-bar>*{pointer-events:auto}\n"
        ".modes{display:inline-flex;align-items:center;gap:20px;padding:8px 18px;border-radius:999px;background:var(--glass);}\n"
        ".mode{padding:3px 2px;color:rgba(255,255,255,.5);font-size:.72rem;font-weight:700;letter-spacing:.12em;transition:color .15s,transform .1s}.mode.active{color:var(--warn)}.mode:active{transform:scale(.95)}\n"
        ".shutter-row{width:min(360px,100%);display:grid;grid-template-columns:1fr auto 1fr;align-items:center;gap:24px}\n"
        ".side-btn{width:52px;height:52px;border-radius:50%;display:inline-flex;align-items:center;justify-content:center;justify-self:center;background:var(--glass);border:1px solid var(--line);color:#fff;font-size:1.3rem;line-height:0;transition:background .15s,color .15s,transform .1s,opacity .15s}\n"
        ".side-btn:active{transform:scale(.92)}.side-btn:disabled{opacity:.35}.side-btn.active,.side-btn[aria-pressed='true']{background:#fff;color:#000;border-color:#fff}.side-btn svg{width:22px;height:22px;fill:currentColor;display:block}\n"
        ".shutter{width:78px;height:78px;border-radius:50%;border:4px solid #fff;padding:4px;display:flex;align-items:center;justify-content:center;justify-self:center;background:transparent;transition:transform .1s}.shutter:active{transform:scale(.94)}.shutter:disabled{opacity:.4}\n"
        ".shutter-inner{width:100%;height:100%;border-radius:50%;background:#fff;transition:border-radius .18s,transform .18s,background .18s}.mode-video .shutter-inner{background:var(--bad)}.recording .shutter-inner{background:var(--bad);border-radius:14px;transform:scale(.55)}\n"
        ".bottom-bar>.notice{max-width:100%;text-align:center;overflow-wrap:anywhere;padding:8px 14px;border-radius:999px;background:rgba(28,28,30,.84);color:#fff;font-size:.78rem;pointer-events:none;transition:opacity .2s}\n"
        ".notice.bad{color:#ffb4ae}.notice.good{color:#b7f7c8}\n"
        ".sheet-backdrop{position:absolute;inset:0;z-index:5;background:rgba(0,0,0,.55)}\n"
        "@keyframes sheetIn{from{transform:translateY(16px);opacity:.5}to{transform:translateY(0);opacity:1}}\n"
        ".settings-sheet{position:absolute;right:0;top:0;bottom:0;z-index:6;width:min(390px,100vw);height:100%;height:100dvh;display:flex;flex-direction:column;background:#1c1c1e;border-left:1px solid rgba(255,255,255,.1);color:#fff;box-shadow:-18px 0 48px rgba(0,0,0,.35);animation:sheetIn .2s cubic-bezier(.2,.8,.2,1)}\n"
        ".sheet-header{display:flex;align-items:center;justify-content:space-between;padding:max(14px,env(safe-area-inset-top)) 16px 10px;min-height:52px;border-bottom:1px solid rgba(84,84,88,.5)}\n"
        ".sheet-header h2{font-size:17px;margin:0;font-weight:600;letter-spacing:-.01em}.done-btn{color:#0a84ff;font-weight:600;font-size:16px;padding:8px 4px;min-height:44px}\n"
        ".sheet-tabs{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:2px;margin:10px 16px 4px;padding:2px;background:rgba(118,118,128,.24);border-radius:10px;flex:0 0 auto}\n"
        ".sheet-tab{min-width:0;min-height:34px;padding:0 4px;border-radius:8px;border:0;background:transparent;color:#fff;font-size:.76rem;font-weight:600;letter-spacing:0;white-space:nowrap}\n"
        ".sheet-tab.active{background:#636366;color:#fff}\n"
        ".sheet-body{padding:10px 16px calc(24px + env(safe-area-inset-bottom));overflow-y:auto;overscroll-behavior:contain;-webkit-overflow-scrolling:touch;flex:1 1 auto;min-height:0}\n"
        ".tab-panel{display:grid;gap:10px;align-content:start;padding:2px 0 8px}.tab-panel[hidden]{display:none!important}\n"
        ".setting{display:grid;gap:7px;min-height:56px;padding:10px 14px;background:rgba(255,255,255,.07);border:1px solid rgba(255,255,255,.05);border-radius:14px}\n"
        ".setting-head{display:flex;align-items:center;justify-content:space-between;font-size:.86rem;font-weight:600;color:#fff}.setting output{color:var(--muted);font-family:var(--mono);font-size:.78rem}\n"
        "select{width:100%;min-width:0;height:44px;border-radius:10px;border:1px solid rgba(255,255,255,.08);background:rgba(118,118,128,.24);color:#fff;padding:0 12px;font-size:16px;outline:none;color-scheme:dark}\n"
        "select:focus,.text-input:focus{border-color:#0a84ff}\n"
        "input[type=range]{width:100%;accent-color:#0a84ff;margin:0;height:32px}\n"
        ".toggle-row{width:100%;min-height:52px;display:flex;align-items:center;justify-content:space-between;gap:12px;padding:12px 14px;border-radius:14px;border:1px solid rgba(255,255,255,.05);background:rgba(255,255,255,.07);color:#fff;font-size:.92rem;font-weight:500;text-align:left}\n"
        ".toggle-row:active{background:rgba(255,255,255,.13)}.toggle-row.active{border-color:rgba(48,209,88,.45);background:rgba(48,209,88,.16)}.toggle-row strong{font-size:.84rem;color:var(--muted);font-weight:600;white-space:nowrap}\n"
        ".pill-btn{min-height:44px;padding:0 16px;border-radius:12px;border:1px solid rgba(255,255,255,.08);background:rgba(118,118,128,.24);color:#fff;font-size:.9rem;font-weight:600}\n"
        ".pill-btn:active{background:rgba(118,118,128,.38)}.pill-btn.primary{background:#0a84ff;border-color:#0a84ff;color:#fff}.pill-btn.danger{background:rgba(255,69,58,.16);border-color:rgba(255,69,58,.4);color:#ff6961}.pill-btn:disabled{opacity:.4}\n"
        ".section-title{font-size:.72rem;font-weight:600;letter-spacing:.06em;text-transform:uppercase;color:var(--muted);margin:8px 4px 0}\n"
        ".hint{font-size:.8rem;line-height:1.45;color:var(--muted);padding:0 4px}.hint.bad{color:#ff8a80}\n"
        ".row{display:flex;align-items:center;gap:10px}.row>*{flex:1 1 0;min-width:0}\n"
        ".text-input{width:100%;height:44px;border-radius:10px;border:1px solid rgba(255,255,255,.08);background:rgba(118,118,128,.24);color:#fff;padding:0 12px;font-size:16px;outline:none;font-family:var(--body)}\n"
        ".net-list{display:grid;gap:8px;max-height:42vh;overflow-y:auto;overscroll-behavior:contain;-webkit-overflow-scrolling:touch;border-radius:12px;padding:2px}\n"
        ".net-row{width:100%;min-height:52px;display:flex;align-items:center;justify-content:space-between;gap:10px;padding:12px 14px;border-radius:12px;border:1px solid rgba(255,255,255,.05);background:rgba(255,255,255,.07);color:#fff;text-align:left;font-size:.9rem}\n"
        ".net-row:active{background:rgba(255,255,255,.14)}.net-row .meta{font-size:.74rem;color:var(--muted);white-space:nowrap}\n"
        ".net-row .ssid{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}\n"
        "button,select,.net-row,.toggle-row{-webkit-tap-highlight-color:transparent;touch-action:manipulation}\n"
        "@media(max-width:640px){.bottom-bar{padding-bottom:max(18px,env(safe-area-inset-bottom))}.shutter-row{gap:18px}.settings-sheet{left:0;right:0;width:100%;max-width:100%;border-left:0;box-shadow:none}}\n"
        "@media(max-height:520px){.top-bar{padding-top:8px;padding-bottom:16px}.bottom-bar{gap:10px;padding-top:24px;padding-bottom:12px}.modes{padding:5px 14px}.shutter{width:64px;height:64px}.side-btn{width:44px;height:44px}.sheet-header{padding-top:10px;padding-bottom:6px}.sheet-tabs{margin-top:6px}.sheet-body{padding-top:8px}}\n"
        "@media(prefers-reduced-motion:reduce){.spinner{animation:none}}\n"
        ".thermal-overlay{position:fixed;inset:0;z-index:20;display:flex;align-items:center;justify-content:center;padding:24px;background:rgba(0,0,0,.74);-webkit-backdrop-filter:blur(18px);backdrop-filter:blur(18px);animation:thermalIn .22s ease-out}\n"
        "@keyframes thermalIn{from{opacity:0}to{opacity:1}}\n"
        ".thermal-card{width:min(370px,100%);max-height:96%;overflow-y:auto;padding:30px 24px 24px;border-radius:28px;background:rgba(44,44,46,.97);border:1px solid rgba(255,255,255,.12);box-shadow:0 24px 64px rgba(0,0,0,.55);text-align:center;color:#fff}\n"
        ".thermal-icon{width:78px;height:78px;margin:0 auto 18px;border-radius:50%;display:flex;align-items:center;justify-content:center;background:rgba(255,69,58,.16);color:#ff6961;transition:background .2s,color .2s}\n"
        ".thermal-icon svg{width:40px;height:40px;display:block;fill:none;stroke:currentColor;stroke-width:2;stroke-linecap:round;stroke-linejoin:round}\n"
        ".thermal-card h2{margin:0 0 10px;font-size:1.34rem;line-height:1.2;font-weight:700;letter-spacing:-.02em}\n"
        ".thermal-card p{margin:0;color:var(--muted);font-size:.94rem;line-height:1.45}\n"
        ".thermal-temp{display:inline-flex;align-items:center;justify-content:center;margin-top:18px;padding:8px 14px;border-radius:999px;background:rgba(255,255,255,.08);font-family:var(--mono);font-size:.84rem;color:#fff}\n"
        ".thermal-wait{display:flex;align-items:center;justify-content:center;gap:9px;margin-top:18px;color:var(--muted);font-size:.82rem}\n"
        ".thermal-resume{margin-top:20px;width:100%;min-height:48px;border-radius:14px;background:#0a84ff;color:#fff;font-size:.95rem;font-weight:700;transition:transform .1s}\n"
        ".thermal-resume:active{transform:scale(.98)}\n"
        ".thermal-card.cooled .thermal-icon{background:rgba(48,209,88,.16);color:var(--good)}\n"
        ".thermal-card.cooled .thermal-wait{display:none}\n"
        "</style></head><body><div class=\"camera-app\" id=\"cameraApp\">\n"
        "<div class=\"viewfinder\"><img id=\"stream\" alt=\"Camera stream\" hidden><div class=\"loading\" id=\"loading\" aria-hidden=\"true\"><span class=\"spinner\"></span><span>Connecting</span></div></div>\n"
        "<header class=\"top-bar\"><div class=\"top-left\"><button class=\"icon-btn\" id=\"light\" type=\"button\" title=\"Toggle GhostCam LED\" aria-label=\"Toggle light\" hidden><svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><path d=\"M13 2 4 14h6l-1 8 9-12h-6l1-8z\"/></svg></button></div><button class=\"status\" id=\"status\" type=\"button\" aria-haspopup=\"dialog\" aria-controls=\"cameraPicker\"><span>Cameras <span aria-hidden=\"true\">&#9662;</span></span><span class=\"status-state\"><span class=\"dot\" aria-hidden=\"true\"></span><span id=\"statusText\" aria-live=\"polite\">Starting</span></span></button><div class=\"top-right\"><button class=\"icon-btn\" id=\"settings-btn\" type=\"button\" title=\"Camera settings\" aria-label=\"Open camera settings\">&#9881;</button></div></header>\n"
        "<footer class=\"bottom-bar\"><div class=\"notice\" id=\"notice\" role=\"status\" hidden></div><div class=\"modes\" role=\"tablist\" aria-label=\"Camera mode\"><button class=\"mode active\" id=\"mode-photo\" type=\"button\" role=\"tab\" aria-selected=\"true\">PHOTO</button><button class=\"mode\" id=\"mode-video\" type=\"button\" role=\"tab\" aria-selected=\"false\">VIDEO</button></div>\n"
        "<div class=\"shutter-row\"><button class=\"side-btn\" id=\"snap\" type=\"button\" title=\"Download photo\" aria-label=\"Download photo\" disabled><svg viewBox=\"0 0 24 24\" aria-hidden=\"true\"><path d=\"M11 4h2v9.2l3.6-3.6 1.4 1.4-6 6-6-6 1.4-1.4L11 13.2V4zM5 19h14v-2H5v2z\"/></svg></button><button class=\"shutter\" id=\"shutter\" type=\"button\" title=\"Take photo and save to SD\" aria-label=\"Take photo and save to SD\" disabled><span class=\"shutter-inner\"></span></button><button class=\"side-btn\" id=\"vflip\" type=\"button\" title=\"Flip vertically (V-Flip)\" aria-label=\"Toggle vertical flip (V-Flip)\" aria-pressed=\"false\">&#8645;</button></div></footer>\n"
        "<div class=\"sheet-backdrop\" id=\"sheet-backdrop\" hidden></div>\n"
        "<aside class=\"settings-sheet\" id=\"settings-sheet\" aria-label=\"Camera settings\" hidden><div class=\"sheet-header\"><h2>Camera Settings</h2><button class=\"done-btn\" id=\"settings-close\" type=\"button\">Done</button></div>\n"
        "<div class=\"sheet-tabs\" id=\"sheet-tabs\" role=\"tablist\" aria-label=\"Camera settings sections\">\n"
        "<button class=\"sheet-tab active\" type=\"button\" role=\"tab\" aria-selected=\"true\" data-settings-tab=\"camera\">Camera</button>\n"
        "<button class=\"sheet-tab\" type=\"button\" role=\"tab\" aria-selected=\"false\" data-settings-tab=\"motion\">Motion</button>\n"
        "<button class=\"sheet-tab\" type=\"button\" role=\"tab\" aria-selected=\"false\" data-settings-tab=\"wifi\">WiFi</button>\n"
        "<button class=\"sheet-tab\" type=\"button\" role=\"tab\" aria-selected=\"false\" data-settings-tab=\"device\">Device</button>\n"
        "</div>\n"
        "<div class=\"sheet-body\">\n"
        "<div class=\"tab-panel\" data-settings-panel=\"camera\">\n"
        "<label class=\"setting\"><span class=\"setting-head\">Resolution</span><select id=\"resolution\"><option value=\"QQVGA\">160 &times; 120</option><option value=\"QVGA\">320 &times; 240</option><option value=\"VGA\">640 &times; 480</option><option value=\"SVGA\" selected>800 &times; 600</option><option value=\"XGA\">1024 &times; 768</option><option value=\"SXGA\">1280 &times; 1024</option><option value=\"UXGA\">1600 &times; 1200</option></select></label>\n"
        "<label class=\"setting\"><span class=\"setting-head\">Frame rate</span><select id=\"fps\"><option value=\"5\">5 fps</option><option value=\"10\">10 fps</option><option value=\"15\" selected>15 fps</option><option value=\"20\">20 fps</option><option value=\"25\">25 fps</option><option value=\"30\">30 fps</option></select></label>\n"
        "<label class=\"setting\"><span class=\"setting-head\">JPEG quality <output id=\"qualityValue\" for=\"quality\">80%</output></span><input id=\"quality\" type=\"range\" min=\"10\" max=\"100\" step=\"1\" value=\"80\"></label>\n"
        "<label class=\"setting\"><span class=\"setting-head\">Rotation</span><select id=\"previewRotation\"><option value=\"0\">0&deg; &middot; Original</option><option value=\"90\">90&deg; clockwise</option><option value=\"180\">180&deg;</option><option value=\"270\">90&deg; counterclockwise</option></select></label>\n"
        "<div class=\"hint\">Rotation and flips apply to the preview, photos and videos. Changes also set the orientation for Discord photos.</div>\n"
        "<button class=\"toggle-row\" id=\"hmirror\" type=\"button\" aria-pressed=\"false\"><span>Horizontal Mirror</span><strong id=\"hmirrorState\">Off</strong></button>\n"
        "</div>\n"
        "<div class=\"tab-panel\" data-settings-panel=\"motion\" hidden>\n"
        "<button class=\"toggle-row\" id=\"motion-enable\" type=\"button\" aria-pressed=\"false\"><span>Motion detection</span><strong id=\"motionState\">Off</strong></button>\n"
        "<div class=\"setting\"><div class=\"setting-head\">Auto sensitivity<output id=\"motionSensitivity\">Idle</output></div><div class=\"hint\">Adjusts to scene brightness and sensor noise. A lower threshold detects smaller changes.</div></div>\n"
        "<label class=\"setting\"><span class=\"setting-head\">On motion</span><select id=\"motionMode\"><option value=\"photo\">Save photo to SD</option><option value=\"video\">Save short video to SD</option><option value=\"off\">Alerts only</option></select></label>\n"
        "<label class=\"setting\" id=\"motionClipRow\"><span class=\"setting-head\">Video length</span><select id=\"motionClip\"><option value=\"3\">3 seconds</option><option value=\"5\" selected>5 seconds</option><option value=\"10\">10 seconds</option></select></label>\n"
        "<label class=\"setting\" id=\"motionFlashRow\"><span class=\"setting-head\">Capture flash</span><select id=\"motionFlash\"><option value=\"off\">Off</option><option value=\"on\">On</option><option value=\"auto\">Auto (night)</option></select></label>\n"
        "<div class=\"section-title\">Discord alerts</div>\n"
        "<div class=\"setting\"><label for=\"webhookUrl\" class=\"setting-head\">Webhook URL <output id=\"webhookState\">Checking...</output></label>\n"
        "<input class=\"text-input\" id=\"webhookUrl\" type=\"password\" inputmode=\"url\" placeholder=\"Paste Discord webhook URL\" autocomplete=\"off\" autocapitalize=\"none\" spellcheck=\"false\" aria-describedby=\"webhookHint\">\n"
        "<div class=\"row\"><button class=\"pill-btn primary\" type=\"button\" id=\"webhookSave\" disabled>Save</button><button class=\"pill-btn danger\" type=\"button\" id=\"webhookClear\" hidden>Remove</button></div>\n"
        "<div class=\"hint\" id=\"webhookHint\" role=\"status\">Motion alerts can include camera images. Use a trusted network to set the URL.</div></div>\n"
        "<div class=\"hint\" id=\"motionInfo\">Motion monitoring is off.</div>\n"
        "</div>\n"
        "<div class=\"tab-panel\" data-settings-panel=\"wifi\" hidden>\n"
        "<div class=\"hint\" id=\"wifiStatus\">Checking connection...</div>\n"
        "<div class=\"hint bad\" id=\"wifiError\" hidden></div>\n"
        "<div class=\"row\"><button class=\"pill-btn primary\" id=\"wifiScanBtn\" type=\"button\">Scan Networks</button><button class=\"pill-btn\" id=\"wifiOtherBtn\" type=\"button\">Other...</button></div>\n"
        "<div class=\"net-list\" id=\"wifiList\"></div>\n"
        "<div id=\"wifiJoin\" hidden>\n"
        "<label class=\"setting\"><span class=\"setting-head\">Network name</span><input class=\"text-input\" id=\"wifiSsid\" maxlength=\"32\" autocomplete=\"off\" autocapitalize=\"none\" spellcheck=\"false\"></label>\n"
        "<label class=\"setting\"><span class=\"setting-head\">Password</span><input class=\"text-input\" id=\"wifiPass\" type=\"password\" maxlength=\"64\" autocomplete=\"off\"></label>\n"
        "<div class=\"row\"><button class=\"pill-btn primary\" id=\"wifiConnectBtn\" type=\"button\">Connect</button><button class=\"pill-btn\" id=\"wifiCancelBtn\" type=\"button\">Cancel</button></div>\n"
        "</div>\n"
        "</div>\n"
        "<div class=\"tab-panel\" data-settings-panel=\"device\" hidden>\n"
        "<div class=\"section-title\">Light</div>\n"
        "<button class=\"toggle-row\" id=\"light-setting\" type=\"button\" aria-pressed=\"false\"><span>LED / Flash</span><strong id=\"lightState\">Off</strong></button>\n"
        "<div class=\"hint\" id=\"lightInfo\">Stays on until toggled; SD access briefly uses GPIO7.</div>\n"
        "<div class=\"section-title\">Stream</div>\n"
        "<div class=\"toggle-row\"><span>Stream</span><button class=\"pill-btn danger\" id=\"toggle\" type=\"button\" aria-label=\"Stop stream\">Stop Stream</button></div>\n"
        "</div>\n"
        "</div></aside></div>\n"
        "<dialog id=\"cameraPicker\" aria-labelledby=\"cameraTitle\">\n"
        "<div class=\"sheet-header\"><h2 id=\"cameraTitle\">Cameras</h2><button type=\"button\" class=\"done-btn\" id=\"cameraDone\">Done</button></div>\n"
        "<div class=\"camera-list-body\">\n"
        "<div><div class=\"hint\">This camera</div><div id=\"currentCamera\"></div></div>\n"
        "<div class=\"hint\" id=\"cameraHint\" role=\"status\"></div>\n"
        "<div class=\"net-list\" id=\"cameraPeers\"></div>\n"
        "<button type=\"button\" class=\"pill-btn\" id=\"cameraRefresh\">Refresh</button>\n"
        "<form id=\"cameraAddress\"><input class=\"text-input\" id=\"cameraIP\" aria-label=\"Camera IP address\" placeholder=\"Camera IP address\" type=\"text\" required maxlength=\"15\" inputmode=\"decimal\" autocomplete=\"off\"><button class=\"pill-btn primary\" type=\"submit\">Open</button></form>\n"
        "</div></dialog>\n"
        "<div class=\"thermal-overlay\" id=\"thermalOverlay\" role=\"alertdialog\" aria-modal=\"true\" aria-labelledby=\"thermalTitle\" aria-describedby=\"thermalDesc\" hidden>\n"
        "<div class=\"thermal-card\" id=\"thermalCard\">\n"
        "<div class=\"thermal-icon\" aria-hidden=\"true\"><svg viewBox=\"0 0 24 24\"><path d=\"M14 14.76V5a2 2 0 0 0-4 0v9.76a4 4 0 1 0 4 0z\"/><path d=\"M12 9v7\"/></svg></div>\n"
        "<h2 id=\"thermalTitle\">Camera Needs to Cool Down</h2>\n"
        "<p id=\"thermalDesc\">The device is too hot. The camera has been turned off to protect it. Wait for it to cool down before using the camera again.</p>\n"
        "<div class=\"thermal-temp\" id=\"thermalTemp\">Device temperature unavailable</div>\n"
        "<div class=\"thermal-wait\"><span class=\"spinner\"></span><span>Waiting for it to cool down...</span></div>\n"
        "<button class=\"thermal-resume\" id=\"thermalResume\" type=\"button\" hidden>Resume Camera</button>\n"
        "</div>\n"
        "</div>\n"
        "<script>\n"
        "(function(){\n"
        "var stream=document.getElementById('stream'),loading=document.getElementById('loading'),statusEl=document.getElementById('status'),statusText=document.getElementById('statusText'),cameraApp=document.getElementById('cameraApp'),toggle=document.getElementById('toggle'),quality=document.getElementById('quality'),qualityValue=document.getElementById('qualityValue'),resolution=document.getElementById('resolution'),fps=document.getElementById('fps'),snapBtn=document.getElementById('snap'),shutterBtn=document.getElementById('shutter'),lightBtn=document.getElementById('light'),vflipBtn=document.getElementById('vflip'),hmirrorBtn=document.getElementById('hmirror'),hmirrorState=document.getElementById('hmirrorState'),modePhotoBtn=document.getElementById('mode-photo'),modeVideoBtn=document.getElementById('mode-video'),settingsBtn=document.getElementById('settings-btn'),settingsSheet=document.getElementById('settings-sheet'),settingsBackdrop=document.getElementById('sheet-backdrop'),settingsClose=document.getElementById('settings-close'),noticeEl=document.getElementById('notice'),desired=false,mode='photo',lightOn=false,lightSeq=0,startTimer=null,retryTimer=null,reloadTimer=null,noticeTimer=null,reconfiguring=false;\n"
        "var motionEnable=document.getElementById('motion-enable'),motionState=document.getElementById('motionState'),motionMode=document.getElementById('motionMode'),motionClip=document.getElementById('motionClip'),motionFlash=document.getElementById('motionFlash'),motionInfo=document.getElementById('motionInfo'),motionClipRow=document.getElementById('motionClipRow'),motionFlashRow=document.getElementById('motionFlashRow'),wifiStatus=document.getElementById('wifiStatus'),wifiError=document.getElementById('wifiError'),wifiScanBtn=document.getElementById('wifiScanBtn'),wifiOtherBtn=document.getElementById('wifiOtherBtn'),wifiList=document.getElementById('wifiList'),wifiJoin=document.getElementById('wifiJoin'),wifiSsid=document.getElementById('wifiSsid'),wifiPass=document.getElementById('wifiPass'),wifiConnectBtn=document.getElementById('wifiConnectBtn'),wifiCancelBtn=document.getElementById('wifiCancelBtn'),motionRunning=false,wifiScanning=false,wifiConnecting=false,wifiTimer=null,motionPollTimer=null,wifiPollFails=0;\n"
        "var lightSetting=document.getElementById('light-setting'),lightState=document.getElementById('lightState'),lightInfo=document.getElementById('lightInfo'),settingsTabButtons=document.querySelectorAll('[data-settings-tab]'),settingsPanels=document.querySelectorAll('[data-settings-panel]'),settingsTabName='camera';\n"
        "var rotation=document.getElementById('previewRotation'),view,localFlip={},defaultFlip={vflip:false,hmirror:false};\n"
        "var webhookUrl=document.getElementById('webhookUrl'),webhookSave=document.getElementById('webhookSave'),webhookClear=document.getElementById('webhookClear'),webhookState=document.getElementById('webhookState'),webhookHint=document.getElementById('webhookHint'),webhookBusy=false;\n"
        "var thermalOverlay=document.getElementById('thermalOverlay'),thermalCard=document.getElementById('thermalCard'),thermalTitle=document.getElementById('thermalTitle'),thermalDesc=document.getElementById('thermalDesc'),thermalTemp=document.getElementById('thermalTemp'),thermalResume=document.getElementById('thermalResume'),thermalOverheated=false,thermalTempC=null,thermalTimer=null;\n"
        "var START_DELAY=1500,RETRY_DELAY=2500;\n"
        "var REC_SUPPORTED=!!(window.MediaRecorder&&HTMLCanvasElement.prototype.captureStream);\n"
        "var rec=null,recChunks=[],recStream=null,recCanvas=null,recCtx=null,recRaf=null,recTimer=null,recStart=0,recInterval=66,recLastDraw=0;\n"
        "function cmd(command){return new Promise(function(resolve,reject){var xhr=new XMLHttpRequest();xhr.open('POST','/camera/api');xhr.setRequestHeader('Content-Type','application/json');xhr.timeout=5000;xhr.onload=function(){if(xhr.status>=200&&xhr.status<300){resolve();}else{reject(new Error('Request failed'));}};xhr.onerror=function(){reject(new Error('Network error'));};xhr.ontimeout=function(){reject(new Error('Request timeout'));};xhr.send(JSON.stringify({command:command}));});}\n"
        "function clearTimers(){if(startTimer){clearTimeout(startTimer);startTimer=null;}if(retryTimer){clearTimeout(retryTimer);retryTimer=null;}if(reloadTimer){clearTimeout(reloadTimer);reloadTimer=null;}}\n"
        "var picker=document.getElementById('cameraPicker'),peerList=document.getElementById('cameraPeers'),peerHint=document.getElementById('cameraHint'),refreshPeers=document.getElementById('cameraRefresh'),currentCamera=document.getElementById('currentCamera'),cameraIP=document.getElementById('cameraIP');\n"
        "function cameraUrl(ip,manual){\n"
        "  if(typeof ip!=='string'||!/^\\d{1,3}(\\.\\d{1,3}){3}$/.test(ip))return '';\n"
        "  var octets=ip.split('.').map(Number),a=octets[0],b=octets[1];\n"
        "  if(octets.join('.')!==ip||octets.some(function(n){return n>255;})||!a||a===127||a>=224)return '';\n"
        "  if(manual&&!(a===10||(a===172&&b>=16&&b<=31)||(a===192&&b===168)))return '';\n"
        "  return 'http://'+ip+'/camera';\n"
        "}\n"
        "function renderCameras(data){\n"
        "  currentCamera.textContent=data.name+(data.ip?' | '+data.ip:'');\n"
        "  if(data.ap_only){peerHint.textContent='This camera is in AP-only mode. Run webuiap status on each board to check LAN access.';return;}\n"
        "  if(!data.ip){peerHint.textContent='Connect this board to the same Wi-Fi as the other cameras.';return;}\n"
        "  data.peers.forEach(function(peer){\n"
        "    var url=cameraUrl(peer.ip,false);\n"
        "    if(!url||peer.ip===data.ip)return;\n"
        "    var row=document.createElement('a'),meta=document.createElement('span');\n"
        "    row.className='net-row';row.href=url;row.rel='noreferrer';row.textContent=peer.name;\n"
        "    meta.className='meta';meta.textContent=peer.ip+' >';row.appendChild(meta);peerList.appendChild(row);\n"
        "  });\n"
        "  peerHint.textContent=peerList.childElementCount?'Other cameras on this Wi-Fi':data.unavailable?'Discovery unavailable. Enter a camera IP below.':'No other cameras found. Check Wi-Fi and LAN access, or enter a camera IP.';\n"
        "}\n"
        "function findCameras(){\n"
        "  if(refreshPeers.disabled)return;\n"
        "  refreshPeers.disabled=true;peerList.textContent='';peerHint.textContent='Looking for cameras on this Wi-Fi...';\n"
        "  currentCamera.textContent=location.hostname;\n"
        "  var req=new XMLHttpRequest();\n"
        "  req.open('GET','/camera/peers');req.responseType='json';req.timeout=5000;\n"
        "  req.onloadend=function(){\n"
        "    refreshPeers.disabled=false;\n"
        "    if(req.status===200&&req.response&&Array.isArray(req.response.peers))renderCameras(req.response);\n"
        "    else peerHint.textContent='Could not load cameras. Refresh or enter an IP address.';\n"
        "  };\n"
        "  req.send();\n"
        "}\n"
        "statusEl.addEventListener('click',function(){\n"
        "  if(rec){showNotice('Stop recording before switching cameras',false);return;}\n"
        "  picker.showModal();findCameras();\n"
        "});\n"
        "document.getElementById('cameraDone').addEventListener('click',function(){picker.close();});\n"
        "refreshPeers.addEventListener('click',findCameras);\n"
        "cameraIP.addEventListener('input',function(){cameraIP.setCustomValidity('');});\n"
        "document.getElementById('cameraAddress').addEventListener('submit',function(e){\n"
        "  e.preventDefault();\n"
        "  var url=cameraUrl(cameraIP.value.trim(),true);\n"
        "  if(!url){cameraIP.setCustomValidity('Enter a private IPv4 address, for example 192.168.1.25');cameraIP.reportValidity();return;}\n"
        "  location.assign(url);\n"
        "});\n"
        "function setStatus(text,state){statusText.textContent=text;statusEl.dataset.state=state||'';}\n"
        "function showNotice(text,good){if(!noticeEl)return;noticeEl.textContent=text;noticeEl.className='notice '+(good===true?'good':good===false?'bad':'');noticeEl.hidden=false;if(noticeTimer)clearTimeout(noticeTimer);noticeTimer=setTimeout(function(){noticeEl.hidden=true;noticeTimer=null;},1700);}\n"
        "function showLoading(on){loading.hidden=!on;}\n"
        "function setThermalTempText(){if(!thermalTemp)return;thermalTemp.textContent=(thermalTempC===null||!isFinite(thermalTempC))?'Device temperature unavailable':'Device temperature: '+thermalTempC.toFixed(1)+'\\u00b0C';}\n"
        "function renderThermalOverlay(cooled){if(!thermalOverlay)return;thermalCard.classList.toggle('cooled',!!cooled);thermalTitle.textContent=cooled?'Camera Has Cooled Down':'Camera Needs to Cool Down';thermalDesc.textContent=cooled?'The device is back to a safe temperature. You can use the camera again.':'The device is too hot. The camera has been turned off to protect it. Wait for it to cool down before using the camera again.';thermalResume.hidden=!cooled;thermalOverlay.hidden=false;}\n"
        "function applyThermalState(overheated,temp){thermalTempC=(temp===null||typeof temp==='undefined'||!isFinite(Number(temp)))?null:Number(temp);if(thermalOverheated&&!overheated){thermalOverheated=false;renderThermalOverlay(true);setThermalTempText();try{thermalResume.focus({preventScroll:true});}catch(e){}return;}if(!thermalOverheated&&overheated){thermalOverheated=true;if(rec)stopRecording();if(picker.open)picker.close();desired=false;reconfiguring=false;clearTimers();stream.hidden=true;stream.removeAttribute('src');showLoading(false);setToggle(false);setStatus('Too hot','bad');updateButtons();cameraApp.inert=true;renderThermalOverlay(false);setThermalTempText();return;}setThermalTempText();}\n"
        "function refreshThermalStatus(){return fetch('/camera/status',{cache:'no-store'}).then(function(r){return r.ok?r.json():null;}).then(function(d){if(!d)return null;applyThermalState(!!d.overheated,d.temperature_c);return d;}).catch(function(){return null;});}\n"
        "function streamReady(){return desired&&!thermalOverheated&&!stream.hidden&&stream.complete&&stream.naturalWidth>0;}\n"
        "function setActive(btn,on){if(!btn)return;btn.classList.toggle('active',on);btn.setAttribute('aria-pressed',on?'true':'false');}\n"
        "var webhookEnabled=null,orientationPending=false,orientationSaving=false;\n"
        "function syncOrientation(){\n"
        "  if(!orientationPending||orientationSaving||webhookEnabled===null)return;\n"
        "  orientationPending=false;if(!webhookEnabled)return;\n"
        "  orientationSaving=true;\n"
        "  saveMotion({webhook_orientation:view.exif}).catch(function(){showNotice('Discord orientation not saved',false);}).then(function(){orientationSaving=false;syncOrientation();});\n"
        "}\n"
        "function orientationChanged(){applyPreview();orientationPending=true;syncOrientation();}\n"
        "function flipEnabled(key){return key in localFlip?localFlip[key]:defaultFlip[key];}\n"
        "function applyPreview(){\n"
        "  var angle=Number(rotation.value),swap=angle===90||angle===270,box=stream.parentElement;\n"
        "  var horizontal=flipEnabled('hmirror'),vertical=flipEnabled('vflip');\n"
        "  // Rotate first, then reflect in screen coordinates. CSS and canvas share this matrix.\n"
        "  var x=horizontal?-1:1,y=vertical?-1:1;\n"
        "  var cos=[1,0,-1,0][angle/90],sin=[0,1,0,-1][angle/90];\n"
        "  view={a:x*cos,b:y*sin,c:-x*sin,d:y*cos,swap:swap};\n"
        "  // EXIF rows are clockwise quarter turns. Columns are none, horizontal, vertical, both.\n"
        "  view.exif=[[1,2,4,3],[6,5,7,8],[3,4,2,1],[8,7,5,6]][angle/90][(horizontal?1:0)+(vertical?2:0)];\n"
        "  stream.style.width=swap?box.clientHeight+'px':'100%';stream.style.height=swap?box.clientWidth+'px':'100%';\n"
        "  stream.style.transform='matrix('+[view.a,view.b,view.c,view.d,0,0].join(',')+')';\n"
        "  setActive(vflipBtn,vertical);setActive(hmirrorBtn,horizontal);\n"
        "  hmirrorState.textContent=horizontal?'On':'Off';\n"
        "}\n"
        "function toggleFlip(key){\n"
        "  localFlip[key]=!flipEnabled(key);\n"
        "  orientationChanged();\n"
        "  try{localStorage.setItem('ghostcam.'+key,localFlip[key]?'1':'0');}catch(e){}\n"
        "}\n"
        "try{\n"
        "  var savedAngle=localStorage.getItem('ghostcam.previewRotation');\n"
        "  if(['0','90','180','270'].indexOf(savedAngle)>=0)rotation.value=savedAngle;\n"
        "  ['hmirror','vflip'].forEach(function(key){\n"
        "    var saved=localStorage.getItem('ghostcam.'+key);\n"
        "    if(saved==='1'||saved==='0')localFlip[key]=saved==='1';\n"
        "  });\n"
        "}catch(e){}\n"
        "rotation.addEventListener('change',function(){orientationChanged();try{localStorage.setItem('ghostcam.previewRotation',rotation.value);}catch(e){}});\n"
        "window.addEventListener('resize',applyPreview);applyPreview();\n"
        "function drawCamera(ctx){\n"
        "  var w=ctx.canvas.width,h=ctx.canvas.height,sw=view.swap?h:w,sh=view.swap?w:h;\n"
        "  ctx.save();\n"
        "  try{\n"
        "    ctx.setTransform(view.a,view.b,view.c,view.d,w/2,h/2);\n"
        "    ctx.drawImage(stream,-sw/2,-sh/2,sw,sh);\n"
        "  }finally{ctx.restore();}\n"
        "}\n"
        "function updateLightButton(){if(lightBtn)setActive(lightBtn,lightOn);if(lightSetting)setActive(lightSetting,lightOn);if(lightState)lightState.textContent=lightOn?'On':'Off';}\n"
        "function setLightBusy(b){if(lightBtn)lightBtn.disabled=b;if(lightSetting)lightSetting.disabled=b;}\n"
        "function updateLightInfo(d){if(!lightInfo)return;if(!d||!d.supported){lightInfo.textContent='LED control is not available on this device.';return;}if(d.sd_active){lightInfo.textContent='SD is using GPIO7; the light will restore after SD access.';return;}lightInfo.textContent='Stays on until toggled; SD access briefly uses GPIO7.';}\n"
        "function updateButtons(){rotation.disabled=!!rec;var ready=streamReady();snapBtn.disabled=!ready;if(mode==='video'){shutterBtn.disabled=rec?false:(!ready||!REC_SUPPORTED);}else{shutterBtn.disabled=!ready;}cameraApp.classList.toggle('recording',!!rec);}\n"
        "function setMode(next){if(rec)return;mode=next;cameraApp.classList.toggle('mode-video',mode==='video');modePhotoBtn.classList.toggle('active',mode==='photo');modeVideoBtn.classList.toggle('active',mode==='video');modePhotoBtn.setAttribute('aria-selected',mode==='photo'?'true':'false');modeVideoBtn.setAttribute('aria-selected',mode==='video'?'true':'false');shutterBtn.title=mode==='video'?(rec?'Stop recording':'Start recording'):'Take photo and save to SD';shutterBtn.setAttribute('aria-label',shutterBtn.title);updateButtons();}\n"
        "function stamp(){var d=new Date(),p=function(n){return String(n).padStart(2,'0');};return d.getFullYear()+p(d.getMonth()+1)+p(d.getDate())+'_'+p(d.getHours())+p(d.getMinutes())+p(d.getSeconds());}\n"
        "function downloadBlob(blob,name){var url=URL.createObjectURL(blob),a=document.createElement('a');a.href=url;a.download=name;document.body.appendChild(a);a.click();a.remove();setTimeout(function(){URL.revokeObjectURL(url);},10000);}\n"
        "function makeCanvas(maxSide){\n"
        "  var w=stream.naturalWidth||640,h=stream.naturalHeight||480;\n"
        "  var scale=maxSide?Math.min(1,maxSide/w,maxSide/h):1,c=document.createElement('canvas');\n"
        "  c.width=Math.max(2,Math.round((view.swap?h:w)*scale));\n"
        "  c.height=Math.max(2,Math.round((view.swap?w:h)*scale));\n"
        "  return c;\n"
        "}\n"
        "function captureBlob(cb){if(!streamReady())return;var c=makeCanvas(),ctx=c.getContext('2d');drawCamera(ctx);var q=Math.min(1,Math.max(0.1,Number(quality.value)/100));c.toBlob(cb,'image/jpeg',q);}\n"
        "function capturePhoto(){captureBlob(function(blob){if(!blob){showNotice('Capture failed',false);return;}downloadBlob(blob,'ghostesp_'+stamp()+'.jpg');showNotice('Photo downloaded',true);});}\n"
        "function saveSnapshot(){if(!streamReady()||rec)return;shutterBtn.disabled=true;captureBlob(function(blob){if(!blob){shutterBtn.disabled=false;showNotice('Capture failed',false);return;}fetch('/camera/snapshot',{method:'POST',headers:{'Content-Type':'image/jpeg'},body:blob}).then(function(r){return r.json().then(function(d){return {ok:r.ok,data:d};});}).then(function(res){if(!res.ok||!res.data||!res.data.saved)throw new Error((res.data&&res.data.error)||'SD save failed');showNotice('Saved to SD',true);updateButtons();}).catch(function(err){showNotice((err&&err.message)||'SD save failed',false);updateButtons();});});}\n"
        "var RES_ORDER=['QQVGA','QVGA','VGA','SVGA','XGA','SXGA','UXGA'],FPS_VALUES=[5,10,15,20,25,30];\n"
        "function maxFpsForResolution(name){return (name==='XGA'||name==='SXGA'||name==='UXGA')?15:30;}\n"
        "function rebuildFpsOptions(selected){var maxFps=maxFpsForResolution(resolution.value),allowed=FPS_VALUES.filter(function(v){return v<=maxFps;}),want=parseInt(selected,10);if(!want||want>maxFps)want=maxFps;if(FPS_VALUES.indexOf(want)<0)want=allowed[allowed.length-1];fps.innerHTML=allowed.map(function(v){return '<option value=\"'+v+'\"'+(v===want?' selected':'')+'>'+v+' fps</option>';}).join('');return want;}\n"
        "function applyMaxResolution(maxName){var maxIdx=RES_ORDER.indexOf(maxName);if(maxIdx<0)return;Array.prototype.slice.call(resolution.options).forEach(function(o){if(RES_ORDER.indexOf(o.value)>maxIdx)o.remove();});}\n"
        "function loadHardwareState(){var seq=lightSeq;fetch('/api/led',{cache:'no-store'}).then(function(r){return r.ok?r.json():null;}).then(function(d){if(seq!==lightSeq||(lightBtn&&lightBtn.disabled)||(lightSetting&&lightSetting.disabled))return;if(!d||!d.supported){if(lightBtn)lightBtn.hidden=true;if(lightSetting)lightSetting.hidden=true;return;}lightOn=!!d.enabled;if(lightBtn){lightBtn.hidden=false;lightBtn.disabled=false;}if(lightSetting){lightSetting.hidden=false;lightSetting.disabled=false;}updateLightButton();updateLightInfo(d);}).catch(function(){});fetch('/camera/status',{cache:'no-store'}).then(function(r){return r.ok?r.json():null;}).then(function(d){if(!d)return;if(d.max_resolution)applyMaxResolution(d.max_resolution);if(d.resolution){var opt=Array.prototype.slice.call(resolution.options).find(function(o){return o.value===d.resolution;});if(opt)resolution.value=d.resolution;}var selectedFps=rebuildFpsOptions(d.fps);if(d.fps&&selectedFps!==d.fps){cmd('camerastream fps '+selectedFps).catch(function(){});}if(d.quality){var q=Math.min(100,Math.max(1,parseInt(d.quality,10)||80));quality.value=String(q);qualityValue.textContent=q+'%';}defaultFlip.vflip=!!d.vflip;defaultFlip.hmirror=!!d.hmirror;applyPreview();}).catch(function(){});}\n"
        "function pauseStreamForMotion(){if(rec)stopRecording();desired=false;reconfiguring=false;clearTimers();stream.hidden=true;stream.removeAttribute('src');showLoading(false);setToggle(false);updateButtons();}\n"
        "function setMotionInfo(text){if(motionInfo)motionInfo.textContent=text;}\n"
        "function updateMotionUI(m){if(!m)return;updateWebhook(!!m.webhook_enabled,m.webhook_busy,m.webhook_wait_seconds);var was=motionRunning;motionRunning=!!m.running;if(motionEnable)setActive(motionEnable,motionRunning);document.getElementById('motionSensitivity').textContent=!motionRunning?'Idle':!m.effective_threshold?'Measuring...':(m.low_light?'Night':'Day')+' / Threshold '+m.effective_threshold;if(motionState)motionState.textContent=motionRunning?('On  -  '+(m.events||0)+(m.events===1?' event':' events')):'Off';if(motionMode&&m.mode)motionMode.value=m.mode;if(motionFlash){if(m.flash)motionFlash.value=m.flash;if(motionFlashRow)motionFlashRow.hidden=!m.led_supported;}if(motionClip&&m.clip_seconds)motionClip.value=String(m.clip_seconds);if(motionClipRow)motionClipRow.hidden=(!motionMode||motionMode.value!=='video');if(motionRunning){var info='Monitoring  -  '+(m.last_capture_ok&&m.last_capture?('Saved '+String(m.last_capture).split('/').pop()):m.mode==='off'?'Alerts only':'No capture yet');if(m.flash==='auto'){info+='  -  '+(!m.time_valid?'waiting for WiFi time sync':(m.night?'night (flash on)':'day (flash off)'));}setMotionInfo(info);if(desired){pauseStreamForMotion();setStatus('Motion active','warn');}}else{setMotionInfo('Motion monitoring is off.');}if(was!==motionRunning){updateButtons();}}\n"
        "function loadMotionState(){return fetch('/camera/motion',{cache:'no-store'}).then(function(r){return r.ok?r.json():null;}).then(function(d){if(d)updateMotionUI(d);return d;}).catch(function(){return null;});}\n"
        "function saveMotion(patch){if(patch.enabled||patch.webhook_url)patch.webhook_orientation=view.exif;return fetch('/camera/motion',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(patch)}).then(function(r){return r.json().then(function(d){return {ok:r.ok,data:d};});}).then(function(res){if(!res.ok)throw new Error((res.data&&res.data.error)||'Motion update failed');if(!patch.webhook_orientation||patch.enabled||patch.webhook_url)updateMotionUI(res.data);return res.data;});}\n"
        "function updateWebhook(on,busy,wait){webhookEnabled=on;syncOrientation();webhookState.textContent=!on?'Off':busy?'Sending...':wait>0?'Cooldown '+wait+'s':'Configured';webhookClear.hidden=!on;webhookSave.textContent=on?'Replace':'Save';webhookUrl.placeholder=on?'Paste replacement URL':'Paste Discord webhook URL';}\n"
        "function webhookControls(){webhookSave.disabled=webhookBusy||!webhookUrl.value.trim();webhookClear.disabled=webhookBusy;webhookUrl.disabled=webhookBusy;}\n"
        "function submitWebhook(clear){\n"
        "  if(webhookBusy||(!clear&&!webhookUrl.value.trim()))return;\n"
        "  if(clear&&!window.confirm('Remove the Discord webhook and stop Discord alerts?'))return;\n"
        "  webhookBusy=true;webhookControls();webhookHint.className='hint';webhookHint.textContent='Saving...';\n"
        "  saveMotion({webhook_url:clear?null:webhookUrl.value.trim()}).then(function(){\n"
        "    webhookUrl.value='';webhookHint.textContent=clear?'Discord alerts disabled.':'Webhook saved. Motion alerts can include camera images.';\n"
        "  }).catch(function(err){webhookHint.className='hint bad';webhookHint.textContent=err.message||'Unable to save webhook.';}).then(function(){webhookBusy=false;webhookControls();});\n"
        "}\n"
        "webhookUrl.addEventListener('input',webhookControls);webhookUrl.addEventListener('keydown',function(e){if(e.key==='Enter'){e.preventDefault();submitWebhook(false);}});\n"
        "webhookSave.addEventListener('click',function(){submitWebhook(false);});webhookClear.addEventListener('click',function(){submitWebhook(true);});\n"
        "function escHtml(s){return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/\\x22/g,'&quot;').replace(/\\x27/g,'&#39;');}\n"
        "function renderWifiList(nets,scanning){if(!wifiList)return;if(!nets||!nets.length){wifiList.innerHTML='<div class=\"hint\">'+(scanning?'Scanning for networks...':'No networks found yet. Tap Scan Networks.')+'</div>';return;}var seen={},rows=[];nets.forEach(function(n){var key=n.ssid||n.bssid;if(!n.ssid||seen[key])return;seen[key]=1;rows.push('<button type=\"button\" class=\"net-row\" data-ssid=\"'+escHtml(n.ssid)+'\" data-secure=\"'+(n.secure?'1':'0')+'\"><span class=\"ssid\">'+escHtml(n.ssid)+'</span><span class=\"meta\">'+(n.secure?'&#128274; Secured':'Open')+'  -  '+n.rssi+' dBm</span></button>');});wifiList.innerHTML=rows.length?rows.join(''):'<div class=\"hint\">'+ (scanning?'Scanning for networks...':'No visible networks found.') +'</div>';Array.prototype.forEach.call(wifiList.querySelectorAll('.net-row'),function(btn){btn.addEventListener('click',function(){openWifiJoin(btn.dataset.ssid,btn.dataset.secure==='1');});});}\n"
        "function openWifiJoin(ssid,secure){if(!wifiJoin)return;wifiJoin.hidden=false;wifiSsid.value=ssid||'';wifiPass.value='';wifiPass.placeholder=secure?'Password':'Open network (leave blank)';if(ssid&&secure){wifiPass.focus();}else if(ssid){wifiConnectBtn.focus();}else{wifiSsid.focus();}}\n"
        "function stopWifiPoll(){if(wifiTimer){clearTimeout(wifiTimer);wifiTimer=null;}}\n"
        "function scheduleWifiPoll(ms){stopWifiPoll();wifiTimer=setTimeout(function(){wifiTimer=null;refreshWifi(true);},ms||700);}\n"
        "function renderWifiStatus(d){if(!d)return;var wasConnecting=wifiConnecting,wasScanning=wifiScanning;wifiScanning=!!d.scanning;wifiConnecting=!!d.connecting;if(wifiScanBtn){wifiScanBtn.disabled=wifiScanning||wifiConnecting;wifiScanBtn.textContent=wifiScanning?'Scanning...':'Scan Networks';}if(wifiConnectBtn){wifiConnectBtn.disabled=wifiConnecting;wifiConnectBtn.textContent=wifiConnecting?'Connecting...':'Connect';}if(wifiStatus){var text='';if(wifiScanning){text='Scanning for networks...';}else if(wifiConnecting){text='Connecting to '+(d.connect_target||'network')+'...';}else if(d.connected){text='Connected to '+(d.ssid||d.saved_ssid||'WiFi')+(d.ip?'  -  '+d.ip:'');}else if(d.saved_ssid){text='Not connected  -  Saved: '+d.saved_ssid;}else{text='Not connected';}if(d.connect_error&&!wifiConnecting&&!d.connected&&d.connect_target){text+='  -  '+d.connect_error;}wifiStatus.textContent=text;}if(wifiError){if(d.scan_error&&!wifiScanning){wifiError.textContent='Scan: '+d.scan_error;wifiError.hidden=false;}else{wifiError.textContent='';wifiError.hidden=true;}}if(d.networks)renderWifiList(d.networks,wifiScanning);if(wasConnecting&&!wifiConnecting){if(d.connected){showNotice('Connected to '+(d.ssid||d.saved_ssid||'WiFi'),true);}else{showNotice(d.connect_error||'Connection failed',false);}}if(wasScanning&&!wifiScanning){if(d.scan_error){showNotice(d.scan_error,false);}else if(d.networks&&d.networks.length){showNotice('Found '+d.networks.length+' networks',true);}else{showNotice('No networks found',false);}}}\n"
        "function refreshWifi(poll){return fetch('/camera/wifi/status',{cache:'no-store'}).then(function(r){if(!r.ok)throw new Error('status failed');return r.json();}).then(function(d){wifiPollFails=0;renderWifiStatus(d);if(d.scanning||d.connecting)scheduleWifiPoll(700);return d;}).catch(function(){if(poll){wifiPollFails++;if(wifiPollFails<=20){scheduleWifiPoll(900);}else{showNotice('WiFi status unavailable',false);if(wifiScanBtn){wifiScanBtn.disabled=false;wifiScanBtn.textContent='Scan Networks';}wifiScanning=false;wifiConnecting=false;}}return null;});}\n"
        "function pickMime(){if(!window.MediaRecorder)return '';var types=['video/mp4','video/webm;codecs=vp8','video/webm','video/webm;codecs=vp9'];for(var i=0;i<types.length;i++){if(MediaRecorder.isTypeSupported(types[i]))return types[i];}return '';}\n"
        "function clearRecTimers(){if(recRaf){cancelAnimationFrame(recRaf);recRaf=null;}if(recTimer){clearInterval(recTimer);recTimer=null;}}\n"
        "function stopRecording(){if(!rec)return;clearRecTimers();var active=rec;rec=null;cameraApp.classList.remove('recording');try{if(active.state!=='inactive')active.stop();}catch(e){}updateButtons();}\n"
        "function startRecording(){if(!REC_SUPPORTED||!streamReady()||rec)return;recCanvas=makeCanvas(640);recCtx=recCanvas.getContext('2d');drawCamera(recCtx);var targetFps=Math.min(15,Math.max(5,Number(fps.value)||15));recInterval=1000/targetFps;recLastDraw=0;try{recStream=recCanvas.captureStream(targetFps);}catch(e){recCanvas=null;recCtx=null;return;}recChunks=[];var mime=pickMime(),actualMime=mime||'video/webm';try{rec=new MediaRecorder(recStream,mime?{mimeType:mime}:undefined);actualMime=rec.mimeType||actualMime;}catch(e){recStream.getTracks().forEach(function(t){try{t.stop();}catch(_e){}});recStream=null;recCanvas=null;recCtx=null;return;}rec.ondataavailable=function(e){if(e.data&&e.data.size)recChunks.push(e.data);};rec.onerror=function(){showNotice('Recording failed',false);};rec.onstop=function(){clearRecTimers();if(recStream){recStream.getTracks().forEach(function(t){try{t.stop();}catch(_e){}});recStream=null;}var blob=new Blob(recChunks,{type:actualMime});var ext=actualMime.indexOf('mp4')>=0?'mp4':'webm';recChunks=[];rec=null;cameraApp.classList.remove('recording');recCanvas=null;recCtx=null;if(blob.size>0){var fname='ghostesp_'+stamp()+'.'+ext;showNotice('Saving video...',true);setTimeout(function(){try{downloadBlob(blob,fname);}catch(_e){showNotice('Video download failed',false);}},120);}else{showNotice('Recording empty',false);}if(desired)setStatus('Streaming','good');updateButtons();};try{rec.start();}catch(e){rec=null;if(recStream){recStream.getTracks().forEach(function(t){try{t.stop();}catch(_e){}});recStream=null;}recCanvas=null;recCtx=null;updateButtons();return;}recStart=Date.now();cameraApp.classList.add('recording');setStatus('REC 00:00','bad');updateButtons();function draw(ts){if(!rec)return;if(!ts||ts-recLastDraw>=recInterval-1){if(!stream.hidden&&stream.naturalWidth>0){try{drawCamera(recCtx);}catch(_e){}}recLastDraw=ts||Date.now();}recRaf=requestAnimationFrame(draw);}recRaf=requestAnimationFrame(draw);recTimer=setInterval(function(){if(!rec)return;var s=Math.floor((Date.now()-recStart)/1000),mm=String(Math.floor(s/60)).padStart(2,'0'),ss=String(s%60).padStart(2,'0');setStatus('REC '+mm+':'+ss,'bad');},250);}\n"
        "function setToggle(running){toggle.textContent=running?'Stop Stream':'Start Stream';toggle.className=running?'pill-btn danger':'pill-btn primary';toggle.setAttribute('aria-label',running?'Stop stream':'Start stream');}\n"
        "function loadStream(){if(!desired||thermalOverheated||(document.hidden&&!rec))return;if(retryTimer){clearTimeout(retryTimer);retryTimer=null;}if(reloadTimer){clearTimeout(reloadTimer);reloadTimer=null;}stream.hidden=true;updateButtons();showLoading(true);stream.src='/camera/stream?t='+Date.now();}\n"
        "function reloadStreamSoon(delay){if(!desired)return;if(reloadTimer){clearTimeout(reloadTimer);reloadTimer=null;}setStatus('Applying','warn');showLoading(true);stream.hidden=true;updateButtons();reloadTimer=setTimeout(function(){reloadTimer=null;if(desired)loadStream();},delay);}\n"
        "function waitResolutionApplied(name,tries){if(!desired||(document.hidden&&!rec)){reconfiguring=false;return;}fetch('/camera/status',{cache:'no-store'}).then(function(r){return r.ok?r.json():null;}).then(function(d){if(!desired||(document.hidden&&!rec)){reconfiguring=false;return;}if(d&&d.applied_resolution===name){reconfiguring=false;reloadStreamSoon(80);return;}if(d&&d.running&&!d.client&&d.resolution===name){reconfiguring=false;loadStream();return;}if(tries>0){setTimeout(function(){waitResolutionApplied(name,tries-1);},150);}else{reconfiguring=false;showNotice('Resolution failed',false);loadHardwareState();reloadStreamSoon(200);}}).catch(function(){if(tries>0){setTimeout(function(){waitResolutionApplied(name,tries-1);},150);}else{reconfiguring=false;showNotice('Resolution failed',false);reloadStreamSoon(300);}});}\n"
        "function scheduleStart(){if(!desired)return;if(startTimer)clearTimeout(startTimer);startTimer=setTimeout(function(){startTimer=null;if(desired)loadStream();},START_DELAY);}\n"
        "function start(){if(desired||thermalOverheated)return;if(motionRunning){motionRunning=false;if(motionEnable)setActive(motionEnable,false);if(motionState)motionState.textContent='Off';setMotionInfo('Motion monitoring is off.');}desired=true;clearTimers();setToggle(true);setStatus('Starting','warn');showLoading(true);stream.hidden=true;updateButtons();cmd('camerastream start').then(scheduleStart,function(){if(desired)setStatus('Unavailable','bad');scheduleStart();});}\n"
        "function stop(){if(!desired)return;if(rec)stopRecording();desired=false;reconfiguring=false;clearTimers();stream.hidden=true;stream.removeAttribute('src');showLoading(false);setStatus('Stopped','');setToggle(false);updateButtons();cmd('camerastream stop').catch(function(){});}\n"
        "function applySetting(command){return cmd(command).catch(function(){showNotice('Setting failed',false);});}\n"
        "stream.addEventListener('load',function(){if(!desired||(document.hidden&&!rec))return;retryTimer=null;reloadTimer=null;reconfiguring=false;stream.hidden=false;showLoading(false);if(!rec)setStatus('Streaming','good');updateButtons();loadHardwareState();});\n"
        "stream.addEventListener('error',function(){if(!desired||(document.hidden&&!rec))return;if(reconfiguring){stream.hidden=true;updateButtons();showLoading(true);return;}if(reloadTimer)return;stream.hidden=true;updateButtons();showLoading(true);setStatus('Reconnecting','warn');if(retryTimer)return;retryTimer=setTimeout(function(){retryTimer=null;if(desired)loadStream();},RETRY_DELAY);});\n"
        "toggle.addEventListener('click',function(){if(desired)stop();else start();});\n"
        "snapBtn.addEventListener('click',capturePhoto);\n"
        "shutterBtn.addEventListener('click',function(){if(rec){stopRecording();return;}if(mode==='video'){startRecording();}else{saveSnapshot();}});\n"
        "vflipBtn.addEventListener('click',function(){toggleFlip('vflip');});\n"
        "hmirrorBtn.addEventListener('click',function(){toggleFlip('hmirror');});\n"
        "modePhotoBtn.addEventListener('click',function(){setMode('photo');});\n"
        "modeVideoBtn.addEventListener('click',function(){setMode('video');});\n"
        "function toggleLight(){if((lightBtn&&lightBtn.disabled)||(lightSetting&&lightSetting.disabled))return;var target=!lightOn;lightSeq++;setLightBusy(true);fetch('/api/led',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({enabled:target})}).then(function(r){if(!r.ok)throw new Error('LED update failed');return r.json();}).then(function(d){lightSeq++;lightOn=!!d.enabled;updateLightButton();updateLightInfo(d);setLightBusy(false);}).catch(function(){lightSeq++;setLightBusy(false);showNotice('Light unavailable',false);});}\n"
        "lightBtn.addEventListener('click',toggleLight);\n"
        "lightSetting.addEventListener('click',toggleLight);\n"
        "function setSettingsTab(name){settingsTabName=name;Array.prototype.forEach.call(settingsTabButtons,function(b){var on=b.dataset.settingsTab===name;b.classList.toggle('active',on);b.setAttribute('aria-selected',on?'true':'false');});Array.prototype.forEach.call(settingsPanels,function(p){p.hidden=p.dataset.settingsPanel!==name;});if(name==='wifi'){wifiPollFails=0;refreshWifi(false);}else if(name==='motion'){loadMotionState();}}\n"
        "Array.prototype.forEach.call(settingsTabButtons,function(b){b.addEventListener('click',function(){setSettingsTab(b.dataset.settingsTab);});});\n"
        "function openSettings(){settingsSheet.hidden=false;settingsBackdrop.hidden=false;setSettingsTab(settingsTabName);loadMotionState();if(motionPollTimer)clearInterval(motionPollTimer);motionPollTimer=setInterval(function(){if(!settingsSheet.hidden)loadMotionState();},3000);}\n"
        "function closeSettings(){settingsSheet.hidden=true;settingsBackdrop.hidden=true;stopWifiPoll();if(motionPollTimer){clearInterval(motionPollTimer);motionPollTimer=null;}}\n"
        "motionEnable.addEventListener('click',function(){if(motionEnable.disabled)return;var target=!motionRunning;motionEnable.disabled=true;if(target){var payload={enabled:true,mode:motionMode.value,flash:motionFlash.value,clip_seconds:parseInt(motionClip.value,10)||5};if(desired)pauseStreamForMotion();saveMotion(payload).then(function(d){motionEnable.disabled=false;if(d&&d.running){setStatus('Motion active','warn');}else{showNotice('Motion did not start',false);}},function(err){motionEnable.disabled=false;showNotice((err&&err.message)||'Motion failed',false);loadMotionState();});}else{saveMotion({enabled:false}).then(function(){motionEnable.disabled=false;if(!desired)start();},function(err){motionEnable.disabled=false;showNotice((err&&err.message)||'Motion failed',false);loadMotionState();});}});\n"
        "motionMode.addEventListener('change',function(){if(motionClipRow)motionClipRow.hidden=motionMode.value!=='video';saveMotion({mode:motionMode.value}).catch(function(){showNotice('Motion setting failed',false);loadMotionState();});});\n"
        "motionFlash.addEventListener('change',function(){saveMotion({flash:motionFlash.value}).catch(function(){showNotice('Motion setting failed',false);loadMotionState();});});\n"
        "motionClip.addEventListener('change',function(){saveMotion({clip_seconds:parseInt(motionClip.value,10)||5}).catch(function(){showNotice('Motion setting failed',false);loadMotionState();});});\n"
        "wifiScanBtn.addEventListener('click',function(){if(wifiScanning||wifiConnecting)return;wifiPollFails=0;if(wifiError){wifiError.hidden=true;wifiError.textContent='';}wifiScanBtn.disabled=true;wifiScanBtn.textContent='Starting...';fetch('/camera/wifi/scan',{method:'POST'}).then(function(r){return r.json().then(function(d){return {ok:r.ok,data:d};});}).then(function(res){if(!res.ok)throw new Error((res.data&&res.data.error)||'Scan failed');refreshWifi(true);},function(err){showNotice((err&&err.message)||'Scan failed',false);if(wifiScanBtn){wifiScanBtn.disabled=false;wifiScanBtn.textContent='Scan Networks';}refreshWifi(false);});});\n"
        "wifiOtherBtn.addEventListener('click',function(){openWifiJoin('',false);});\n"
        "wifiCancelBtn.addEventListener('click',function(){wifiJoin.hidden=true;});\n"
        "wifiConnectBtn.addEventListener('click',function(){if(wifiConnecting)return;var ssid=wifiSsid.value||'';if(!ssid){showNotice('Enter a network name',false);return;}var pass=wifiPass.value||'';wifiConnectBtn.disabled=true;wifiConnectBtn.textContent='Connecting...';fetch('/camera/wifi/connect',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:ssid,password:pass})}).then(function(r){return r.json().then(function(d){return {ok:r.ok,data:d};});}).then(function(res){if(!res.ok)throw new Error((res.data&&res.data.error)||'Connection failed');wifiJoin.hidden=true;showNotice('Connecting to '+ssid,true);refreshWifi(true);},function(err){showNotice((err&&err.message)||'Connection failed',false);refreshWifi(false);});});\n"
        "wifiPass.addEventListener('keydown',function(e){if(e.key==='Enter')wifiConnectBtn.click();});\n"
        "wifiSsid.addEventListener('keydown',function(e){if(e.key==='Enter'){e.preventDefault();wifiPass.focus();}});\n"
        "settingsBtn.addEventListener('click',openSettings);\n"
        "settingsClose.addEventListener('click',closeSettings);\n"
        "settingsBackdrop.addEventListener('click',closeSettings);\n"
        "document.addEventListener('keydown',function(e){if(e.key==='Escape')closeSettings();});\n"
        "quality.addEventListener('input',function(){qualityValue.textContent=quality.value+'%';});\n"
        "quality.addEventListener('change',function(){applySetting('camerastream quality '+quality.value);});\n"
        "resolution.addEventListener('change',function(){var selected=resolution.value,selectedFps=rebuildFpsOptions(fps.value);if(desired){reconfiguring=true;setStatus('Applying','warn');showLoading(true);stream.hidden=true;updateButtons();}cmd('camerastream resolution '+selected).then(function(){return cmd('camerastream fps '+selectedFps);}).then(function(){if(desired)waitResolutionApplied(selected,40);else reconfiguring=false;},function(){reconfiguring=false;showNotice('Resolution failed',false);if(desired)loadStream();});});\n"
        "fps.addEventListener('change',function(){applySetting('camerastream fps '+fps.value);});\n"
        "function pauseHiddenPreview(){if(!desired||rec)return;clearTimers();reconfiguring=false;stream.hidden=true;stream.removeAttribute('src');updateButtons();}\n"
        "document.addEventListener('visibilitychange',function(){if(document.hidden)pauseHiddenPreview();else if(desired&&stream.hidden)loadStream();});\n"
        "window.addEventListener('pagehide',pauseHiddenPreview);\n"
        "thermalResume.addEventListener('click',function(){if(thermalOverheated)return;thermalOverlay.hidden=true;cameraApp.inert=false;start();});\n"
        "if(!REC_SUPPORTED){modeVideoBtn.hidden=true;}\n"
        "setMode('photo');\n"
        "refreshThermalStatus().then(function(){\n"
        "  loadHardwareState();\n"
        "  loadMotionState().then(function(m){\n"
        "    if(thermalOverheated)return;\n"
        "    if(m&&m.running){setStatus('Motion active','warn');setToggle(false);showLoading(false);updateButtons();}\n"
        "    else{start();}\n"
        "  });\n"
        "});\n"
        "if(thermalTimer)clearInterval(thermalTimer);\n"
        "thermalTimer=setInterval(refreshThermalStatus,1000);\n"
        "})();\n"
        "</script></body></html>";
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, must-revalidate");
    return httpd_resp_sendstr(req, html);
}

/* The ESP-IDF HTTP server runs URI handlers on its single server task. A
 * long-lived MJPEG handler would block every other endpoint (settings, LED,
 * snapshots, status), causing mobile UI requests to time out while the feed
 * is open. Detach the response into a dedicated async task so the server
 * task can keep serving concurrent requests. */
static void camera_stream_task(void *arg) {
    httpd_req_t *req = arg;
    int sock = httpd_req_to_sockfd(req);
    struct timeval old_timeout = {0};
    bool restore_timeout = false;
    if (sock >= 0) {
        int one = 1;
        (void)setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        /* A vanished viewer must not hold a frame for the server's full
         * send timeout. Limit this socket only, for the duration of MJPEG. */
        socklen_t len = sizeof(old_timeout);
        const struct timeval timeout = {.tv_sec = 2};
        if (getsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &old_timeout, &len) == 0) {
            restore_timeout = setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0;
        }
    }

    int frames = 0;
    esp_err_t send_err = ESP_OK;
    while (stream_running && !s_thermal_shutdown) {
        if (!camera_lock()) break;
        int cfg = camera_stream_apply_pending_config();
        xSemaphoreGive(s_camera_mutex);
        if (cfg < 0) {
            glog("[CAM_STREAM] Camera reconfiguration failed; ending stream\n");
            break;
        }
        if (cfg > 0 && frames > 0) {
            glog("[CAM_STREAM] Camera reconfigured; restarting stream connection\n");
            break;
        }
        int fps = stream_state.fps_target;
        if (fps < 1) fps = 1;
        if (fps > 30) fps = 30;
        TickType_t frame_period = pdMS_TO_TICKS(1000 / fps);
        TickType_t frame_start = xTaskGetTickCount();

        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) {
            glog("[CAM_STREAM] Frame capture failed\n");
            break;
        }

        char part_hdr[96];
        int hl = snprintf(part_hdr, sizeof(part_hdr),
                          "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                          (unsigned)fb->len);

        send_err = httpd_resp_send_chunk(req, part_hdr, hl);
        if (send_err == ESP_OK) {
            send_err = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);
        }
        esp_camera_fb_return(fb);
        if (send_err == ESP_OK) {
            send_err = httpd_resp_send_chunk(req, "\r\n", 2);
        }
        if (send_err != ESP_OK) break;

        frames++;
        stream_state.frames_sent = frames;
        /* Pace against the start of this frame rather than adding the full
         * period on top of capture/send time; otherwise high target FPS gets
         * silently throttled below the requested rate. */
        TickType_t elapsed = xTaskGetTickCount() - frame_start;
        if (elapsed < frame_period) {
            vTaskDelay(frame_period - elapsed);
        }
    }

    camera_release_viewer();
    /* Never send another chunk after a failed write. Shut down a broken
     * connection while the async request still owns it. HTTPD closes the fd. */
    if (send_err == ESP_OK) send_err = httpd_resp_send_chunk(req, NULL, 0);
    if (send_err != ESP_OK && sock >= 0) {
        (void)shutdown(sock, SHUT_RDWR);
    } else if (restore_timeout) {
        (void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &old_timeout, sizeof(old_timeout));
    }
    httpd_req_async_handler_complete(req);
    glog("[CAM_STREAM] Client disconnected after %d frames\n", frames);
    vTaskDelete(NULL);
}

esp_err_t camera_stream_http_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;
    if (s_thermal_shutdown) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "Camera disabled: device temperature too high. Wait for it to cool down.");
        return ESP_OK;
    }
    if (!stream_running) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "Camera stream not active. Start with: camerastream start");
        return ESP_OK;
    }

    if (stream_active) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "Stream busy - another client is connected");
        return ESP_OK;
    }

    esp_err_t res = httpd_resp_set_type(req, "multipart/x-mixed-replace; boundary=frame");
    if (res != ESP_OK) {
        return res;
    }
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "X-Framerate", "15");

    if (!camera_begin_locked_capture(true)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "Camera unavailable");
        return ESP_OK;
    }
    stream_active = true;
    xSemaphoreGive(s_camera_mutex);
    httpd_req_t *async_req = NULL;
    if (httpd_req_async_handler_begin(req, &async_req) != ESP_OK) {
        camera_release_viewer();
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_sendstr(req, "Camera stream unavailable");
        return ESP_OK;
    }

    if (xTaskCreate(camera_stream_task, "cam_stream", 4096, async_req, 5, NULL) != pdPASS) {
        camera_release_viewer();
        httpd_req_async_handler_complete(async_req);
        return ESP_FAIL;
    }
    return ESP_OK;
}
