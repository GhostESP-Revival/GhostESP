#include "managers/motion_detector_manager.h"
#include "core/glog.h"
#include "core/utils.h"
#include "managers/ghostcam_manager.h"
#include "managers/sd_card_manager.h"
#include "esp_camera.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "psa/crypto.h"
#include "managers/wifi_manager.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <sys/stat.h>

#define MOTION_NVS_NAMESPACE "motion_cfg"
#define MOTION_NVS_WEBHOOK_KEY "webhook_url"
#define MOTION_NVS_ORIENTATION_KEY "webhook_orient"
#define MOTION_NVS_CAPTURE_MODE_KEY "cap_mode"
#define MOTION_NVS_FLASH_MODE_KEY "flash_mode"
#define MOTION_NVS_CLIP_SECONDS_KEY "clip_sec"

static void load_webhook_from_nvs(void);
static portMUX_TYPE webhook_lock = portMUX_INITIALIZER_UNLOCKED;
static void load_motion_settings_from_nvs(void);
static esp_err_t save_motion_setting_u8(const char *key, uint8_t value);

static TaskHandle_t motion_task_handle = NULL;
static uint8_t *prev_frame_buf = NULL;
static int frame_width = 0;
static int frame_height = 0;
static int prev_frame_len = 0;
static volatile bool s_motion_task_exited = true;

#define MOTION_DISCORD_BOUNDARY "----GhostESPMotion"
#define JPEG_QUALITY 60
#define MOTION_DISCORD_ATTEMPTS 3
#ifdef CONFIG_GHOSTCAM
/* Send each new event once the previous upload and any Discord backoff end.
 * The "motion cooldown" command can still opt into a local delay. */
#define MOTION_INITIAL_COOLDOWN_MS 0
#else
#define MOTION_INITIAL_COOLDOWN_MS CONFIG_MOTION_WEBHOOK_COOLDOWN_MS
#endif
#define MOTION_PHOTO_QUALITY 12   /* OV3660 register is 0-63; lower is better */
#define MOTION_VIDEO_QUALITY 23
#define MOTION_VIDEO_FPS 8
#define MOTION_VIDEO_FRAMESIZE FRAMESIZE_VGA
#define MOTION_VIDEO_MAX_SECONDS 10
#define MOTION_VIDEO_MAX_FRAMES (MOTION_VIDEO_MAX_SECONDS * MOTION_VIDEO_FPS)
#define MOTION_VIDEO_BUDGET_BYTES (4 * 1024 * 1024)
#define MOTION_WARMUP_FRAMES 4
#define MOTION_CONFIRM_MS 80
#define MOTION_CLEAR_FRAMES 2
#define MOTION_HYSTERESIS_PERCENT 3
#define MOTION_CAPTURES_DIR "/mnt/ghostesp/captures"
#define MOTION_TIME_VALID_EPOCH 1700000000LL
#define OUTBOX_ROOT SD_GHOSTESP_ROOT "/outbox"
#define OUTBOX_LIMIT 32
#define OUTBOX_MAX_JPEG (256U * 1024U)
#define OUTBOX_MAGIC 0x31514347U  /* GCQ1 */

/* Fixed-width disk format. No URL, tokens, pointers or variable-length strings. */
typedef struct {
    uint32_t magic;
    uint32_t event;
    uint32_t epoch;
    uint32_t length;
    uint32_t crc;
    uint16_t changed_tenths;
    uint8_t orientation;
    uint8_t reserved;
} OutboxRecord;
_Static_assert(sizeof(OutboxRecord) == 24, "Unexpected outbox record layout");

typedef struct {
    uint8_t *data;
    size_t len;
    uint16_t width;
    uint16_t height;
} MotionVideoFrame;

typedef struct {
    char url[256];
    int event;
    time_t detected_at;
    float changed_pct;
    bool include_image;
    uint8_t orientation;
    uint8_t *jpeg;
    size_t jpeg_len;
    char path[80];
    OutboxRecord record;
} WebhookJob;

MotionDetectorState g_motion_detector = {
    .is_running = false,
    .is_initialized = false,
    .threshold = CONFIG_MOTION_DETECT_THRESHOLD,
    .interval_ms = CONFIG_MOTION_DETECT_INTERVAL_MS,
    .trigger_percent = CONFIG_MOTION_DETECT_PERCENT,
    .sample_step = CONFIG_MOTION_DETECT_SAMPLE_STEP,
    .save_snapshots = false,
    .send_discord_image = true,
    .webhook_enabled = false,
    .webhook_cooldown_ms = MOTION_INITIAL_COOLDOWN_MS,
    .using_psram = false,
    .motion_count = 0,
    .webhook_url = {0},
    .capture_mode = MOTION_CAPTURE_OFF,
    .flash_mode = MOTION_FLASH_OFF,
    .clip_seconds = 5,
    .time_valid = false,
    .night_time = false,
    .last_capture_ok = false,
    .last_capture = {0},
};

/* One TLS worker at a time. Only confirmed posts consume the alert cooldown. */
static bool webhook_busy;
static uint8_t webhook_orientation = 1;
static int64_t last_webhook_us;
static int64_t rate_limited_until_us;
/* The timer only starts a short-lived worker when images might be pending. */
static esp_timer_handle_t outbox_timer;
static bool outbox_pending;
static int64_t outbox_retry_us;
static unsigned outbox_backoff_s;

static camera_config_t motion_make_camera_config(pixformat_t format,
                                                 framesize_t frame_size,
                                                 int jpeg_quality,
                                                 int fb_count)
{
    bool has_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 0;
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
        .pixel_format = format,
        .frame_size = frame_size,
        .jpeg_quality = jpeg_quality,
        .fb_count = has_psram ? (size_t)fb_count : 1,
        .fb_location = has_psram ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM,
        .grab_mode = format == PIXFORMAT_GRAYSCALE ? CAMERA_GRAB_WHEN_EMPTY : CAMERA_GRAB_LATEST,
    };
    return config;
}

static bool init_camera(void)
{
    bool has_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 0;
    camera_config_t config = motion_make_camera_config(PIXFORMAT_GRAYSCALE,
                                                       FRAMESIZE_QQVGA,
                                                       JPEG_QUALITY,
                                                       1);

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        glog("[MOTION] Camera init failed: %s\n", esp_err_to_name(err));
        return false;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        s->set_brightness(s, 0);
        s->set_contrast(s, 0);
        s->set_saturation(s, 0);
    }

    frame_width = 160;
    frame_height = 120;
    prev_frame_len = frame_width * frame_height;
    g_motion_detector.using_psram = has_psram;
    glog("[MOTION] Camera: QQVGA grayscale (single %s buffer)\n", has_psram ? "PSRAM" : "DRAM");
    return true;
}

static bool init_jpeg_capture_camera(framesize_t frame_size, int quality)
{
    camera_config_t config = motion_make_camera_config(PIXFORMAT_JPEG,
                                                       frame_size,
                                                       quality,
                                                       2);
    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        glog("[MOTION] Capture camera init failed: %s\n", esp_err_to_name(err));
        return false;
    }
    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        s->set_brightness(s, 0);
        s->set_contrast(s, 0);
        s->set_saturation(s, 0);
        s->set_sharpness(s, 1);
    }
    return true;
}

static void deinit_camera(void)
{
    esp_camera_deinit();
}

static bool motion_sd_begin(bool *display_was_suspended)
{
    if (!sd_card_jit_begin(display_was_suspended, true)) {
        glog("[MOTION] SD unavailable\n");
        return false;
    }
    struct stat st;
    if (stat(MOTION_CAPTURES_DIR, &st) != 0) {
        if (mkdir(MOTION_CAPTURES_DIR, 0777) != 0) {
            glog("[MOTION] Failed to create captures directory\n");
            sd_card_jit_end(*display_was_suspended);
            return false;
        }
    }
    return true;
}

static void motion_build_capture_path(const char *prefix, const char *ext,
                                      char *path, size_t path_len)
{
    char base[40];
    time_t now = time(NULL);
    if ((int64_t)now >= MOTION_TIME_VALID_EPOCH) {
        struct tm tmv;
        if (localtime_r(&now, &tmv)) {
            snprintf(base, sizeof(base), "%04d%02d%02d_%02d%02d%02d",
                     tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                     tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
        } else {
            snprintf(base, sizeof(base), "%llu",
                     (unsigned long long)(esp_timer_get_time() / 1000000ULL));
        }
    } else {
        snprintf(base, sizeof(base), "%llu_%d",
                 (unsigned long long)(esp_timer_get_time() / 1000000ULL),
                 g_motion_detector.motion_count);
    }

    for (int suffix = 0; suffix < 100; suffix++) {
        if (suffix == 0) {
            snprintf(path, path_len, "%s/%s_%s%s", MOTION_CAPTURES_DIR,
                     prefix, base, ext);
        } else {
            snprintf(path, path_len, "%s/%s_%s_%d%s", MOTION_CAPTURES_DIR,
                     prefix, base, suffix, ext);
        }
        struct stat st;
        if (stat(path, &st) != 0) break;
    }
}

/* Keep each FatFs write within a single SD sector. A failed multi-block
 * transfer on GhostCam can leave the card unresponsive even to CMD0.
 * Pack AVI headers and frame data together so only the last write is short. */
typedef struct {
    int fd;
    size_t used;
    size_t written;
    uint8_t sector[512];
} MotionFile;

static bool motion_file_flush(MotionFile *file)
{
    if (!file->used) return true;
    if (write(file->fd, file->sector, file->used) != (ssize_t)file->used) {
        glog("[MOTION] SD write failed at byte %u (%u B requested)\n",
             (unsigned)file->written, (unsigned)file->used);
        return false;
    }
    file->written += file->used;
    file->used = 0;
    return true;
}

static bool motion_file_write(MotionFile *file, const void *data, size_t len)
{
    const uint8_t *src = data;
    while (len) {
        size_t n = sizeof(file->sector) - file->used;
        if (n > len) n = len;
        memcpy(file->sector + file->used, src, n);
        file->used += n;
        src += n;
        len -= n;
        if (file->used == sizeof(file->sector) && !motion_file_flush(file)) return false;
    }
    return true;
}

static bool motion_file_finish(MotionFile *file, const char *path, bool ok)
{
    if (ok) ok = motion_file_flush(file);
    if (close(file->fd) != 0) ok = false;
    if (!ok) remove(path);
    return ok;
}

static bool motion_save_buffer_to_sd(const uint8_t *data, size_t len,
                                     const char *prefix, const char *ext,
                                     char *out_path, size_t out_path_len)
{
    if (!data || len == 0) return false;
    bool display_was_suspended = false;
    if (!motion_sd_begin(&display_was_suspended)) return false;

    char path[128] = {0};
    motion_build_capture_path(prefix, ext, path, sizeof(path));
    bool ok = false;
    MotionFile file = { .fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666) };
    if (file.fd >= 0) {
        ok = motion_file_write(&file, data, len);
        ok = motion_file_finish(&file, path, ok);
    }
    sd_card_jit_end(display_was_suspended);

    if (!ok) {
        glog("[MOTION] SD write failed: %s\n", path);
        return false;
    }
    if (out_path && out_path_len > 0) strlcpy(out_path, path, out_path_len);
    glog("[MOTION] Saved: %s (%u B)\n", path, (unsigned)len);
    return true;
}

static void motion_flash_set(bool on)
{
    if (!ghostcam_manager_is_supported()) return;
    esp_err_t err = ghostcam_manager_set_flash_override(true, on);
    if (err != ESP_OK) {
        glog("[MOTION] LED override failed: %s\n", esp_err_to_name(err));
    }
}

static void motion_flash_clear(void)
{
    if (!ghostcam_manager_is_supported()) return;
    (void)ghostcam_manager_set_flash_override(false, false);
}

bool motion_detector_get_night_time(bool *time_valid)
{
    time_t now = time(NULL);
    bool valid = ((int64_t)now >= MOTION_TIME_VALID_EPOCH);
    bool night = false;
    if (valid) {
        struct tm tmv;
        if (localtime_r(&now, &tmv)) {
            night = (tmv.tm_hour >= 20 || tmv.tm_hour < 6);
        }
    }
    g_motion_detector.time_valid = valid;
    g_motion_detector.night_time = night;
    if (time_valid) *time_valid = valid;
    return night;
}

static bool motion_should_use_flash(void)
{
    if (!ghostcam_manager_is_supported()) return false;
    switch (g_motion_detector.flash_mode) {
        case MOTION_FLASH_ON:
            return true;
        case MOTION_FLASH_AUTO:
            return motion_detector_get_night_time(NULL);
        case MOTION_FLASH_OFF:
        default:
            return false;
    }
}

static bool avi_write_u32(MotionFile *f, uint32_t value)
{
    uint8_t b[4] = {
        (uint8_t)(value & 0xff),
        (uint8_t)((value >> 8) & 0xff),
        (uint8_t)((value >> 16) & 0xff),
        (uint8_t)((value >> 24) & 0xff),
    };
    return motion_file_write(f, b, sizeof(b));
}

static bool avi_write_u16(MotionFile *f, uint16_t value)
{
    uint8_t b[2] = {
        (uint8_t)(value & 0xff),
        (uint8_t)((value >> 8) & 0xff),
    };
    return motion_file_write(f, b, sizeof(b));
}

static bool motion_write_avi_to_sd(MotionVideoFrame *frames, int count,
                                   uint16_t width, uint16_t height, int fps,
                                   char *out_path, size_t out_path_len)
{
    if (!frames || count <= 0 || width == 0 || height == 0) return false;
    if (fps < 1) fps = 1;

    bool display_was_suspended = false;
    if (!motion_sd_begin(&display_was_suspended)) return false;

    char path[128] = {0};
    motion_build_capture_path("motion", ".avi", path, sizeof(path));
    MotionFile file = { .fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0666) };
    if (file.fd < 0) {
        sd_card_jit_end(display_was_suspended);
        glog("[MOTION] Failed to open video file: %s\n", path);
        return false;
    }

    uint64_t movi_chunks_total = 0;
    uint32_t max_frame = 0;
    for (int i = 0; i < count; i++) {
        size_t len = frames[i].len;
        movi_chunks_total += 8 + len + (len & 1u);
        if (len > max_frame) max_frame = (uint32_t)len;
    }
    uint32_t movi_payload = (uint32_t)(4 + movi_chunks_total);
    uint32_t idx_payload = (uint32_t)(16 * count);
    const uint32_t hdrl_payload = 192;
    uint32_t riff_size = 4 + (8 + hdrl_payload) + (8 + movi_payload) + (8 + idx_payload);
    uint32_t avg_bytes_per_sec = (uint32_t)(movi_chunks_total * fps / (uint64_t)count);

    bool ok = true;
#define AW(data, len) do { if (ok && !motion_file_write(&file, (data), (len))) ok = false; } while (0)
#define AW_U32(value) do { if (ok && !avi_write_u32(&file, (uint32_t)(value))) ok = false; } while (0)
#define AW_U16(value) do { if (ok && !avi_write_u16(&file, (uint16_t)(value))) ok = false; } while (0)

    AW("RIFF", 4); AW_U32(riff_size); AW("AVI ", 4);
    AW("LIST", 4); AW_U32(hdrl_payload); AW("hdrl", 4);
    AW("avih", 4); AW_U32(56);
    AW_U32(1000000 / fps);
    AW_U32(avg_bytes_per_sec);
    AW_U32(0);
    AW_U32(0x10 | 0x100);
    AW_U32(count);
    AW_U32(0);
    AW_U32(1);
    AW_U32(max_frame);
    AW_U32(width);
    AW_U32(height);
    for (int i = 0; i < 4; i++) AW_U32(0);

    AW("LIST", 4); AW_U32(116); AW("strl", 4);
    AW("strh", 4); AW_U32(56);
    AW("vids", 4); AW("MJPG", 4);
    AW_U32(0);
    AW_U16(0); AW_U16(0);
    AW_U32(0);
    AW_U32(1);
    AW_U32(fps);
    AW_U32(0);
    AW_U32(count);
    AW_U32(max_frame);
    AW_U32(0xFFFFFFFFu);
    AW_U32(0);
    AW_U16(0); AW_U16(0); AW_U16(width); AW_U16(height);

    AW("strf", 4); AW_U32(40);
    AW_U32(40);
    AW_U32(width);
    AW_U32(height);
    AW_U16(1); AW_U16(24);
    AW("MJPG", 4);
    AW_U32((uint32_t)width * (uint32_t)height * 3u);
    AW_U32(0); AW_U32(0); AW_U32(0); AW_U32(0);

    AW("LIST", 4); AW_U32(movi_payload); AW("movi", 4);
    for (int i = 0; ok && i < count; i++) {
        AW("00dc", 4);
        AW_U32(frames[i].len);
        AW(frames[i].data, frames[i].len);
        if (frames[i].len & 1u) {
            uint8_t pad = 0;
            AW(&pad, 1);
        }
    }

    if (ok) {
        AW("idx1", 4);
        AW_U32(idx_payload);
        uint32_t rel = 4;
        for (int i = 0; ok && i < count; i++) {
            AW("00dc", 4);
            AW_U32(0x10);
            AW_U32(rel);
            AW_U32(frames[i].len);
            rel += 8 + (uint32_t)frames[i].len + ((uint32_t)frames[i].len & 1u);
        }
    }
#undef AW
#undef AW_U32
#undef AW_U16

    ok = motion_file_finish(&file, path, ok);
    sd_card_jit_end(display_was_suspended);

    if (!ok) {
        glog("[MOTION] Video write failed: %s\n", path);
        return false;
    }
    if (out_path && out_path_len > 0) strlcpy(out_path, path, out_path_len);
    glog("[MOTION] Saved video: %s (%d frames)\n", path, count);
    return true;
}

static bool motion_capture_photo(bool flash_on, bool save_photo, WebhookJob *job)
{
    bool ok = false;
    bool camera_ready = false;
    bool flash_active = false;
    uint8_t *jpg_copy = NULL;
    size_t jpg_len = 0;

    ghostcam_manager_power_set_active(true);

    if (flash_on) {
        motion_flash_set(true);
        flash_active = ghostcam_manager_is_supported();
        if (flash_active) vTaskDelay(pdMS_TO_TICKS(200));
    }

    if (!init_jpeg_capture_camera(FRAMESIZE_SVGA, MOTION_PHOTO_QUALITY)) goto cleanup;
    camera_ready = true;

    int warmup = flash_active ? 4 : 3;
    for (int i = 0; i < warmup && g_motion_detector.is_running; i++) {
        camera_fb_t *w = esp_camera_fb_get();
        if (w) esp_camera_fb_return(w);
        vTaskDelay(pdMS_TO_TICKS(flash_active ? 100 : 60));
    }
    if (!g_motion_detector.is_running) goto cleanup;

    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
        glog("[MOTION] Photo capture failed\n");
        goto cleanup;
    }
    if (fb->format != PIXFORMAT_JPEG || fb->len == 0) {
        esp_camera_fb_return(fb);
        glog("[MOTION] Photo capture returned non-JPEG\n");
        goto cleanup;
    }

    jpg_copy = heap_caps_malloc(fb->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!jpg_copy) jpg_copy = malloc(fb->len);
    if (!jpg_copy) {
        esp_camera_fb_return(fb);
        glog("[MOTION] Photo buffer alloc failed\n");
        goto cleanup;
    }
    memcpy(jpg_copy, fb->buf, fb->len);
    jpg_len = fb->len;
    esp_camera_fb_return(fb);

    deinit_camera();
    camera_ready = false;
    if (flash_active) {
        motion_flash_clear();
        flash_active = false;
    }

    ok = !save_photo || motion_save_buffer_to_sd(jpg_copy, jpg_len, "motion", ".jpg",
                                                g_motion_detector.last_capture,
                                                sizeof(g_motion_detector.last_capture));
    /* Transfer ownership even if the card is unavailable. */
    if (job && job->include_image) {
        job->jpeg = jpg_copy;
        job->jpeg_len = jpg_len;
        jpg_copy = NULL;
    }

cleanup:
    if (camera_ready) deinit_camera();
    if (flash_active) motion_flash_clear();
    if (jpg_copy) free(jpg_copy);
    ghostcam_manager_power_set_active(false);
    return ok;
}

static void motion_free_video_frames(MotionVideoFrame *frames, int count)
{
    if (!frames) return;
    for (int i = 0; i < count; i++) free(frames[i].data);
    free(frames);
}

static bool motion_capture_video(bool flash_on, bool save_photo, WebhookJob *job)
{
    bool ok = false;
    bool camera_ready = false;
    bool flash_active = false;
    MotionVideoFrame *frames = NULL;
    int count = 0;
    size_t total_bytes = 0;
    int fps = MOTION_VIDEO_FPS;
    int clip_seconds = g_motion_detector.clip_seconds;
    if (clip_seconds < 1) clip_seconds = 1;
    if (clip_seconds > MOTION_VIDEO_MAX_SECONDS) clip_seconds = MOTION_VIDEO_MAX_SECONDS;
    int target_frames = clip_seconds * fps;
    if (target_frames < 1) target_frames = 1;
    if (target_frames > MOTION_VIDEO_MAX_FRAMES) target_frames = MOTION_VIDEO_MAX_FRAMES;

    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < 512 * 1024) {
        glog("[MOTION] Video capture requires PSRAM\n");
        return false;
    }

    ghostcam_manager_power_set_active(true);

    frames = heap_caps_calloc(target_frames, sizeof(MotionVideoFrame),
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!frames) frames = calloc(target_frames, sizeof(MotionVideoFrame));
    if (!frames) {
        glog("[MOTION] Video frame list alloc failed\n");
        goto cleanup;
    }

    if (flash_on) {
        motion_flash_set(true);
        flash_active = ghostcam_manager_is_supported();
        if (flash_active) vTaskDelay(pdMS_TO_TICKS(250));
    }

    if (!init_jpeg_capture_camera(MOTION_VIDEO_FRAMESIZE, MOTION_VIDEO_QUALITY)) goto cleanup;
    camera_ready = true;

    int warmup = flash_active ? 4 : 2;
    for (int i = 0; i < warmup && g_motion_detector.is_running; i++) {
        camera_fb_t *w = esp_camera_fb_get();
        if (w) esp_camera_fb_return(w);
        if (flash_active) vTaskDelay(pdMS_TO_TICKS(80));
    }
    if (!g_motion_detector.is_running) goto cleanup;

    TickType_t period = pdMS_TO_TICKS(1000 / fps);
    if (period == 0) period = 1;
    for (int i = 0; i < target_frames && g_motion_detector.is_running; i++) {
        TickType_t frame_start = xTaskGetTickCount();
        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (fb->format != PIXFORMAT_JPEG || fb->len == 0) {
            esp_camera_fb_return(fb);
            continue;
        }
        if (total_bytes + fb->len > MOTION_VIDEO_BUDGET_BYTES) {
            glog("[MOTION] Video buffer budget reached (%d frames)\n", count);
            esp_camera_fb_return(fb);
            break;
        }
        uint8_t *copy = heap_caps_malloc(fb->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!copy) copy = malloc(fb->len);
        if (!copy) {
            glog("[MOTION] Video frame alloc failed\n");
            esp_camera_fb_return(fb);
            break;
        }
        memcpy(copy, fb->buf, fb->len);
        frames[count].data = copy;
        frames[count].len = fb->len;
        frames[count].width = fb->width;
        frames[count].height = fb->height;
        count++;
        total_bytes += fb->len;
        esp_camera_fb_return(fb);

        TickType_t elapsed = xTaskGetTickCount() - frame_start;
        if (elapsed < period) vTaskDelay(period - elapsed);
    }

    deinit_camera();
    camera_ready = false;
    if (flash_active) {
        motion_flash_clear();
        flash_active = false;
    }

    if (g_motion_detector.is_running && count > 0) {
        char path[96] = {0};
        if (motion_write_avi_to_sd(frames, count,
                                   frames[0].width, frames[0].height, fps,
                                   path, sizeof(path))) {
            strlcpy(g_motion_detector.last_capture, path,
                    sizeof(g_motion_detector.last_capture));
            ok = true;
        }
        /* The clip already contains color JPEGs. Keep the first valid frame
         * for the alert, and only save a separate still for explicit snapshots. */
        if (save_photo) {
            motion_save_buffer_to_sd(frames[0].data, frames[0].len, "motion", ".jpg", NULL, 0);
        }
        if (job && job->include_image) {
            job->jpeg = frames[0].data;
            job->jpeg_len = frames[0].len;
            frames[0].data = NULL;
        }
    }

cleanup:
    if (camera_ready) deinit_camera();
    if (flash_active) motion_flash_clear();
    motion_free_video_frames(frames, count);
    ghostcam_manager_power_set_active(false);
    return ok;
}

static void motion_run_trigger_capture(int mode, bool save_photo, WebhookJob *job)
{
    bool flash_on = motion_should_use_flash();
    glog("[MOTION] Trigger capture: %s, flash=%s\n",
         mode == MOTION_CAPTURE_VIDEO ? "video" : "photo",
         flash_on ? "on" : "off");

    g_motion_detector.last_capture_ok = false;
    g_motion_detector.last_capture[0] = '\0';

    bool ok = mode == MOTION_CAPTURE_VIDEO
              ? motion_capture_video(flash_on, save_photo, job)
              : motion_capture_photo(flash_on, save_photo, job);
    g_motion_detector.last_capture_ok = ok && (mode == MOTION_CAPTURE_VIDEO || save_photo);
    if (!ok) glog("[MOTION] Trigger capture failed\n");

    if (g_motion_detector.is_running) {
        if (!init_camera()) {
            glog("[MOTION] Failed to restore detection camera\n");
            g_motion_detector.is_running = false;
        }
    }
}

typedef struct {
    float scene_pct;
    float region_pct;
    uint8_t noise;
    uint8_t cutoff;
} MotionScore;

typedef struct {
    bool pending;
    bool active;
    uint8_t quiet_frames;
    uint8_t noise_floor;
    bool low_light;
    uint8_t light_frames;
} MotionTracker;

/* The median signed change estimates a common exposure shift without letting
 * a moving subject in one part of the image bias the rest of the scene. */
static MotionScore motion_score(MotionTracker *tracker, const uint8_t *curr, const uint8_t *ref,
                                int width, int height, int threshold, int step)
{
    uint16_t histogram[511] = {0};
    int samples = 0;
    unsigned brightness = 0;
    if (step < 1) step = 1;
    if (step > 32) step = 32;
    for (int y = 0; y < height; ++y) {
        /* Stagger sampled columns on successive rows. */
        for (int x = y % step; x < width; x += step) {
            int i = y * width + x;
            histogram[255 + curr[i] - ref[i]]++;
            brightness += curr[i];
            samples++;
        }
    }
    int middle = samples / 2;
    int shift = -255;
    while (shift < 255 && middle >= histogram[shift + 255]) {
        middle -= histogram[shift + 255];
        shift++;
    }

    /* Use the same histogram to find the median absolute deviation around
     * the exposure shift. No pixel history or second histogram is needed. */
    int center = 255 + shift;
    int covered = histogram[center];
    int mad = 0;
    while (covered <= samples / 2 && mad < 85) {
        ++mad;
        if (center >= mad) covered += histogram[center - mad];
        if (center + mad < 511) covered += histogram[center + mad];
    }
    int noise = 3 * mad;
    if (noise > threshold + 24) noise = threshold + 24;

    /* Switch on sustained brightness only. In dark, quiet scenes accept
     * lower contrast, but never lower the cutoff below the noise estimate. */
    int luma = brightness / samples;
    bool transition = tracker->low_light ? luma >= 65 : luma <= 45;
    tracker->light_frames = transition ? tracker->light_frames + 1 : 0;
    if (tracker->light_frames >= 3) {
        tracker->low_light = !tracker->low_light;
        tracker->light_frames = 0;
    }
    int cutoff = tracker->low_light ? threshold - threshold / 5 : threshold;
    if (cutoff < tracker->noise_floor) cutoff = tracker->noise_floor;
    if (cutoff < noise) cutoff = noise;
    if (cutoff > threshold + 24) cutoff = threshold + 24;

    /* Combine a 4x4 grid into nine overlapping half-width, half-height
     * windows. A small subject can cross a grid line without disappearing. */
    uint16_t counts[16] = {0};
    uint16_t changes[16] = {0};
    int changed = 0;
    for (int y = 0; y < height; ++y) {
        int row = (4 * y / height) * 4;
        for (int x = y % step; x < width; x += step) {
            int i = y * width + x;
            int cell = row + 4 * x / width;
            counts[cell]++;
            if (abs(curr[i] - ref[i] - shift) > cutoff) {
                changes[cell]++;
                changed++;
            }
        }
    }
    MotionScore score = { .scene_pct = 100.0f * changed / samples,
                          .noise = noise, .cutoff = cutoff };
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            int i = y * 4 + x;
            int total = counts[i] + counts[i+1] + counts[i+4] + counts[i+5];
            int hits = changes[i] + changes[i+1] + changes[i+4] + changes[i+5];
            float pct = total ? 100.0f * hits / total : 0;
            if (pct > score.region_pct) score.region_pct = pct;
        }
    }
    return score;
}

static bool motion_update(MotionTracker *tracker, MotionScore score, int trigger,
                          const uint8_t *curr, uint8_t *ref, int len)
{
    float peak = score.scene_pct > score.region_pct ? score.scene_pct : score.region_pct;
    bool triggered = false;
    if (tracker->active) {
        int release = trigger - MOTION_HYSTERESIS_PERCENT;
        if (release < 1) release = 1;
        tracker->quiet_frames = peak < release ? tracker->quiet_frames + 1 : 0;
        if (tracker->quiet_frames >= MOTION_CLEAR_FRAMES) {
            tracker->active = false;
            tracker->quiet_frames = 0;
        }
    } else if (peak >= trigger) {
        if (!tracker->pending) {
            /* Keep the pre-motion reference for the confirmation frame.
             * A subject that enters and then stands still must still count. */
            tracker->pending = true;
            return false;
        }
        tracker->pending = false;
        tracker->active = true;
        triggered = true;
    } else {
        /* Learn only on quiet frames. Rise immediately and decay a quarter
         * of the gap per check to avoid toggling sensitivity on noisy edges. */
        if (!tracker->pending) {
            if (score.noise >= tracker->noise_floor) tracker->noise_floor = score.noise;
            else tracker->noise_floor -= (tracker->noise_floor - score.noise + 3) / 4;
        }
        tracker->pending = false;
        /* Let small movements accumulate across checks instead of replacing
         * the entire background on every quiet frame. */
        for (int i = 0; i < len; ++i) ref[i] += (curr[i] - ref[i]) / 4;
        return false;
    }
    memcpy(ref, curr, len);
    return triggered;
}

/* Caller holds webhook_lock. Use the same deadline for dispatch and status. */
static int webhook_wait_seconds_locked(int64_t now)
{
    int64_t until = rate_limited_until_us;
    if (last_webhook_us) {
        int64_t cooldown = last_webhook_us + (int64_t)g_motion_detector.webhook_cooldown_ms * 1000;
        if (cooldown > until) until = cooldown;
    }
    return until > now ? (int)((until - now + 999999) / 1000000) : 0;
}

static WebhookJob *prepare_motion_webhook(float pct)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&webhook_lock);
    bool enabled = g_motion_detector.webhook_enabled;
    bool defer = webhook_busy || webhook_wait_seconds_locked(now);
    bool can_queue = outbox_timer && g_motion_detector.send_discord_image;
    portEXIT_CRITICAL(&webhook_lock);
    if (!enabled || (defer && !can_queue)) return NULL;

    WebhookJob *job = heap_caps_calloc(1, sizeof(*job), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!job) job = calloc(1, sizeof(*job));
    if (!job) {
        glog("[MOTION] No memory for Discord alert\n");
        return NULL;
    }

    /* Only the detector task produces jobs. Snapshot the destination before
     * capture so a settings change cannot redirect an existing photo. */
    portENTER_CRITICAL(&webhook_lock);
    strlcpy(job->url, g_motion_detector.webhook_url, sizeof(job->url));
    job->include_image = g_motion_detector.send_discord_image;
    job->orientation = webhook_orientation;
    portEXIT_CRITICAL(&webhook_lock);
    if (!job->url[0]) {
        free(job);
        return NULL;
    }
    job->event = g_motion_detector.motion_count;
    job->detected_at = time(NULL);
    job->changed_pct = pct;
    return job;
}

static bool webhook_current(const WebhookJob *job)
{
    portENTER_CRITICAL(&webhook_lock);
    bool current = strcmp(job->url, g_motion_detector.webhook_url) == 0 &&
                   (!job->jpeg_len || g_motion_detector.send_discord_image);
    portEXIT_CRITICAL(&webhook_lock);
    return current;
}

/* Only the detector writes new records. The uploader only reads final names
 * and removes a record after acknowledgement. Both hold a JIT mount reference
 * during file I/O, never while waiting for Wi-Fi, TLS setup or retry delays. */
static bool outbox_mount(bool *suspended)
{
    if (sd_card_usb_msc_active() ||
        (!sd_card_needs_jit_mount() && !sd_card_manager.is_initialized)) return false;
    return sd_card_jit_begin(suspended, false);
}

static bool outbox_directory(const char *url, char *dir, size_t capacity)
{
    /* Bind a backlog to its original destination without storing the URL. */
    uint8_t digest[32];
    size_t used = 0;
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)url, strlen(url),
                         digest, sizeof(digest), &used) != PSA_SUCCESS || used != sizeof(digest)) {
        return false;
    }
    static const char hex[] = "0123456789abcdef";
    size_t pos = strlcpy(dir, OUTBOX_ROOT "/", capacity);
    if (pos + 32 >= capacity) return false;
    for (unsigned i = 0; i < 16; i++) {
        dir[pos++] = hex[digest[i] >> 4];
        dir[pos++] = hex[digest[i] & 15];
    }
    dir[pos] = '\0';
    return true;
}

typedef struct {
    unsigned count;
    unsigned rejected;
    uint32_t oldest;
    uint32_t newest;
} OutboxIndex;

static bool outbox_scan(const char *dir, OutboxIndex *index)
{
    *index = (OutboxIndex){0};
    DIR *d = opendir(dir);
    if (!d) return errno == ENOENT;
    struct dirent *entry;
    errno = 0;
    while ((entry = readdir(d)) != NULL) {
        const char *name = entry->d_name;
        if (strlen(name) != 12 || strspn(name, "0123456789abcdefABCDEF") != 8) continue;
        uint32_t seq = (uint32_t)strtoul(name, NULL, 16);
        if (strcasecmp(name + 8, ".GCQ") == 0) {
            if (!index->count || seq < index->oldest) index->oldest = seq;
            index->count++;
        } else if (strcasecmp(name + 8, ".BAD") == 0) {
            index->rejected++;
        } else continue;
        if (seq > index->newest) index->newest = seq;
    }
    bool ok = errno == 0;
    closedir(d);
    return ok;
}

static bool outbox_mkdir(const char *path)
{
    return mkdir(path, 0777) == 0 || errno == EEXIST;
}

static bool outbox_push(const WebhookJob *job)
{
    if (!job->jpeg || job->jpeg_len < 4 || job->jpeg_len > OUTBOX_MAX_JPEG ||
        job->jpeg[0] != 0xff || job->jpeg[1] != 0xd8) return false;
    char dir[64], temp[80], path[80];
    bool suspended = false;
    if (!outbox_directory(job->url, dir, sizeof(dir)) || !outbox_mount(&suspended)) return false;
    bool ok = false;
    OutboxIndex index;
    if (!outbox_mkdir(SD_GHOSTESP_ROOT) || !outbox_mkdir(OUTBOX_ROOT) ||
        !outbox_mkdir(dir) || !outbox_scan(dir, &index)) goto done;
    if (index.count + index.rejected >= OUTBOX_LIMIT || index.newest == UINT32_MAX) {
        glog("[MOTION] Discord outbox full, keeping older photos\n");
        goto done;
    }
    snprintf(path, sizeof(path), "%s/%08X.GCQ", dir, (unsigned)(index.newest + 1));
    snprintf(temp, sizeof(temp), "%s/PENDING.TMP", dir);
    OutboxRecord record = {
        .magic = OUTBOX_MAGIC, .event = job->event,
        .epoch = job->detected_at >= MOTION_TIME_VALID_EPOCH ? (uint32_t)job->detected_at : 0,
        .length = job->jpeg_len, .orientation = job->orientation,
        .changed_tenths = (uint16_t)(job->changed_pct * 10 + 0.5f),
        .crc = esp_rom_crc32_le(0, job->jpeg, job->jpeg_len),
    };
    MotionFile file = { .fd = open(temp, O_CREAT | O_WRONLY | O_TRUNC, 0666) };
    if (file.fd < 0) goto done;
    ok = motion_file_write(&file, &record, sizeof(record)) &&
         motion_file_write(&file, job->jpeg, job->jpeg_len);
    ok = motion_file_finish(&file, temp, ok);
    if (ok && rename(temp, path) != 0) {
        remove(temp);
        ok = false;
    }
    if (ok) glog("[MOTION] Discord #%d queued on SD\n", job->event);
done:
    sd_card_jit_end(suspended);
    return ok;
}

typedef enum { OUTBOX_EMPTY, OUTBOX_READY, OUTBOX_RETRY, OUTBOX_INVALID } OutboxResult;

static OutboxResult outbox_peek(WebhookJob *job, bool *more)
{
    char dir[64];
    bool suspended = false;
    if (!outbox_directory(job->url, dir, sizeof(dir)) || !outbox_mount(&suspended)) return OUTBOX_RETRY;
    OutboxResult result = OUTBOX_RETRY;
    OutboxIndex index;
    if (!outbox_scan(dir, &index)) goto done;
    if (!index.count) {
        result = OUTBOX_EMPTY;
        goto done;
    }
    *more = index.count > 1;
    snprintf(job->path, sizeof(job->path), "%s/%08X.GCQ", dir, (unsigned)index.oldest);
    struct stat st;
    if (stat(job->path, &st) != 0) goto done;
    int fd = open(job->path, O_RDONLY);
    if (fd < 0) goto done;
    OutboxRecord *r = &job->record;
    ssize_t n = read(fd, r, sizeof(*r));
    close(fd);
    if (n < 0 || (n < (ssize_t)sizeof(*r) && n != st.st_size)) goto done;
    if (n != (ssize_t)sizeof(*r) || r->magic != OUTBOX_MAGIC || r->length < 4 || r->length > OUTBOX_MAX_JPEG ||
        st.st_size != (off_t)(sizeof(*r) + r->length) || r->changed_tenths > 1000 ||
        r->orientation < 1 || r->orientation > 8) {
        result = OUTBOX_INVALID;
        goto done;
    }
    job->event = r->event;
    job->detected_at = r->epoch;
    job->changed_pct = r->changed_tenths / 10.0f;
    job->orientation = r->orientation;
    job->jpeg_len = r->length;
    result = OUTBOX_READY;
done:
    sd_card_jit_end(suspended);
    return result;
}

static bool outbox_retire(const WebhookJob *job, bool delivered)
{
    bool suspended = false;
    if (!outbox_mount(&suspended)) return false;
    bool ok = false;
    /* A card could have been swapped during the HTTP request. */
    int fd = open(job->path, O_RDONLY);
    if (fd >= 0) {
        OutboxRecord current = {0};
        ssize_t n = read(fd, &current, sizeof(current));
        close(fd);
        if ((n == (ssize_t)sizeof(current) || (!delivered && n >= 0)) && !memcmp(&current, &job->record, sizeof(current))) {
            if (delivered) {
                ok = remove(job->path) == 0;
            } else {
                char bad[sizeof(job->path)];
                strlcpy(bad, job->path, sizeof(bad));
                strcpy(strrchr(bad, '.'), ".BAD");
                ok = rename(job->path, bad) == 0;
                if (ok) glog("[MOTION] Discord image set aside: %s\n", bad);
            }
        }
    }
    sd_card_jit_end(suspended);
    return ok;
}

static void finish_webhook(WebhookJob *job, bool delivered)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&webhook_lock);
    if (delivered && strcmp(job->url, g_motion_detector.webhook_url) == 0) {
        last_webhook_us = now;
    }
    webhook_busy = false;
    portEXIT_CRITICAL(&webhook_lock);
    free(job->jpeg);
    free(job);
}

static esp_err_t webhook_header(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key && event->header_value &&
        strcasecmp(event->header_key, "Retry-After") == 0) {
        double seconds = strtod(event->header_value, NULL);
        if (seconds > 0 && seconds <= 86400) {
            *(int *)event->user_data = (int)(seconds * 1000) + 100;
        }
    }
    return ESP_OK;
}

static bool webhook_write(esp_http_client_handle_t client, const void *data, size_t len)
{
    const char *p = data;
    while (len) {
        int chunk = len > 4096 ? 4096 : (int)len;
        int sent = esp_http_client_write(client, p, chunk);
        if (sent <= 0) return false;
        p += sent;
        len -= sent;
    }
    return true;
}

/* Only the image body needs the SD bus. The first two bytes (SOI) are
 * already in the request when an EXIF segment is being inserted. */
static OutboxResult outbox_send(esp_http_client_handle_t client, const WebhookJob *job, size_t offset)
{
    bool suspended = false;
    if (!outbox_mount(&suspended)) return OUTBOX_RETRY;
    OutboxResult result = OUTBOX_RETRY;
    int fd = open(job->path, O_RDONLY);
    if (fd < 0) goto done;
    OutboxRecord current;
    if (read(fd, &current, sizeof(current)) != (ssize_t)sizeof(current) ||
        memcmp(&current, &job->record, sizeof(current))) goto done;

    uint8_t buf[1024];
    uint32_t crc = 0;
    size_t left = job->jpeg_len;
    while (left) {
        size_t n = left < sizeof(buf) ? left : sizeof(buf);
        if (read(fd, buf, n) != (ssize_t)n) goto done;
        crc = esp_rom_crc32_le(crc, buf, n);
        if ((left == job->jpeg_len && (buf[0] != 0xff || buf[1] != 0xd8)) ||
            (left == n && crc != current.crc)) {
            result = OUTBOX_INVALID;
            goto done;
        }
        if (!webhook_current(job) || !webhook_write(client, buf + offset, n - offset)) goto done;
        left -= n;
        offset = 0;
    }
    result = OUTBOX_READY;
done:
    if (fd >= 0) close(fd);
    sd_card_jit_end(suspended);
    return result;
}

/* Return HTTP status, zero on transport failure, or -1 for a corrupt SD image. */
static int post_webhook(const WebhookJob *job, int *retry_ms)
{
    static const char head[] =
        "--" MOTION_DISCORD_BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"payload_json\"\r\n"
        "Content-Type: application/json\r\n\r\n";
    static const char file[] =
        "\r\n--" MOTION_DISCORD_BOUNDARY "\r\n"
        "Content-Disposition: form-data; name=\"files[0]\"; filename=\"motion.jpg\"\r\n"
        "Content-Type: image/jpeg\r\n\r\n";
    static const char tail[] = "\r\n--" MOTION_DISCORD_BOUNDARY "--\r\n";

    char timestamp[64] = "";
    struct tm utc;
    if ((int64_t)job->detected_at >= MOTION_TIME_VALID_EPOCH && gmtime_r(&job->detected_at, &utc)) {
        strftime(timestamp, sizeof(timestamp), ",\"timestamp\":\"%Y-%m-%dT%H:%M:%SZ\"", &utc);
    }
    char payload[512];
    int n = snprintf(payload, sizeof(payload),
        "{\"username\":\"GhostCam\",\"embeds\":[{\"title\":\"Motion detected\","
        "\"description\":\"%.1f%% of the scene changed\",\"color\":16753920,"
        "\"footer\":{\"text\":\"GhostCam  |  Event #%d\"}%s%s}]}",
        job->changed_pct, job->event, timestamp,
        job->jpeg_len ? ",\"image\":{\"url\":\"attachment://motion.jpg\"}" : "");
    if (n <= 0 || (size_t)n >= sizeof(payload)) return 0;

    /* UI URLs have no query. Preserve any explicit query supplied by CLI. */
    char url[sizeof(job->url) + sizeof("?wait=true")];
    const char *query = strchr(job->url, '?');
    const char *suffix = !query ? "?wait=true" : strstr(query, "wait=") ? "" : "&wait=true";
    snprintf(url, sizeof(url), "%s%s", job->url, suffix);
    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 12000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .transport_type = HTTP_TRANSPORT_OVER_SSL,
        .disable_auto_redirect = true,
        .event_handler = webhook_header,
        .user_data = retry_ms,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return 0;

    const char *type = job->jpeg_len ? "multipart/form-data; boundary=" MOTION_DISCORD_BOUNDARY
                                 : "application/json";
    /* The browser calculates the EXIF orientation. Insert a single APP1
     * segment after SOI without copying the frame or changing its pixels. */
    const uint8_t exif[] = {
        0xff, 0xe1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0, 0,
        'I', 'I', 42, 0, 8, 0, 0, 0, 1, 0,
        0x12, 0x01, 3, 0, 1, 0, 0, 0, job->orientation, 0, 0, 0,
        0, 0, 0, 0
    };
    static const uint8_t soi[] = {0xff, 0xd8};
    bool orient = job->jpeg_len >= 2 && job->orientation > 1 && job->orientation <= 8 &&
                  (!job->jpeg || memcmp(job->jpeg, soi, sizeof(soi)) == 0);
    size_t len = (size_t)n + (orient ? sizeof(exif) : 0);
    if (job->jpeg_len) len += (sizeof(head) - 1) + (sizeof(file) - 1) + job->jpeg_len + (sizeof(tail) - 1);
    int status = 0;
    if (esp_http_client_set_header(client, "Content-Type", type) != ESP_OK ||
        esp_http_client_open(client, (int)len) != ESP_OK || !webhook_current(job)) goto cleanup;
    if (job->jpeg_len && !webhook_write(client, head, sizeof(head) - 1)) goto cleanup;
    if (!webhook_write(client, payload, (size_t)n)) goto cleanup;
    if (job->jpeg_len) {
        if (!webhook_write(client, file, sizeof(file) - 1)) goto cleanup;
        size_t offset = 0;
        if (orient) {
            if (!webhook_write(client, soi, sizeof(soi)) ||
                !webhook_write(client, exif, sizeof(exif))) goto cleanup;
            offset = sizeof(soi);
        }
        if (job->jpeg) {
            if (!webhook_write(client, job->jpeg + offset, job->jpeg_len - offset)) goto cleanup;
        } else {
            OutboxResult result = outbox_send(client, job, offset);
            if (result == OUTBOX_INVALID) status = -1;
            if (result != OUTBOX_READY) goto cleanup;
        }
        if (!webhook_write(client, tail, sizeof(tail) - 1)) goto cleanup;
    }
    if (esp_http_client_fetch_headers(client) >= 0) {
        int response = esp_http_client_get_status_code(client);
        if (response > 0) status = response;  /* Keep transport errors retryable. */
    }
cleanup:
    esp_http_client_cleanup(client);
    return status;
}

static void webhook_rate_limit(const WebhookJob *job, int retry_ms)
{
    if (!retry_ms) retry_ms = 5000;
    int64_t until = esp_timer_get_time() + (int64_t)retry_ms * 1000;
    portENTER_CRITICAL(&webhook_lock);
    if (strcmp(job->url, g_motion_detector.webhook_url) == 0) rate_limited_until_us = until;
    portEXIT_CRITICAL(&webhook_lock);
}

static void webhook_task(void *arg)
{
    WebhookJob *job = arg;
    bool delivered = false;
    for (int attempt = 1; attempt <= MOTION_DISCORD_ATTEMPTS; ++attempt) {
        if (!webhook_current(job)) break;
        int retry_ms = 0;
        int status = 0;
        if (is_wifi_sta_connected() && wifi_manager_wait_for_valid_time(5000)) {
            if (!webhook_current(job)) break;
            status = post_webhook(job, &retry_ms);
        }
        if (status >= 200 && status < 300) {
            delivered = true;
            glog("[MOTION] Discord #%d sent (HTTP %d, %u JPEG bytes)\n",
                 job->event, status, (unsigned)job->jpeg_len);
            break;
        }
        if (status == 429) {
            if (!retry_ms) retry_ms = 5000;
            webhook_rate_limit(job, retry_ms);
        } else if (status == 413 && job->jpeg) {
            free(job->jpeg);
            job->jpeg = NULL;
            job->jpeg_len = 0;
        } else if (status > 0 && status < 500 && status != 408) {
            glog("[MOTION] Discord #%d rejected (HTTP %d)\n", job->event, status);
            break;
        }
        if (attempt == MOTION_DISCORD_ATTEMPTS || retry_ms > 30000) {
            glog("[MOTION] Discord #%d undelivered (status %d, attempts %d)\n",
                 job->event, status, attempt);
            break;
        }
        if (!retry_ms) retry_ms = attempt * 1500;
        glog("[MOTION] Discord #%d retry in %d ms (status %d)\n", job->event, retry_ms, status);
        vTaskDelay(pdMS_TO_TICKS(retry_ms));
    }
    finish_webhook(job, delivered);
    vTaskDelete(NULL);
}

/* Retry a disk entry once per worker. Release the TLS task stack between
 * attempts, including long Discord Retry-After intervals. */
static void outbox_run(WebhookJob *job)
{
    bool more = false;
    bool delivered = false;
    bool retry = false;
    int status = 0;
    OutboxResult result = outbox_peek(job, &more);
    if (result == OUTBOX_READY && webhook_current(job) &&
        is_wifi_sta_connected() && wifi_manager_wait_for_valid_time(5000) && webhook_current(job)) {
        int retry_ms = 0;
        status = post_webhook(job, &retry_ms);
        delivered = status >= 200 && status < 300;
        if (status == 429) webhook_rate_limit(job, retry_ms);
        glog("[MOTION] Discord SD #%d HTTP %d\n", job->event, status);
    }
    /* Quarantine corrupt files and permanent payload errors. An invalid
     * destination or a transport error must not consume the backlog. */
    if (delivered || result == OUTBOX_INVALID || status == -1 ||
        status == 400 || status == 413 || status == 415 || status == 422) {
        retry = !outbox_retire(job, delivered);
        if (retry) glog("[MOTION] Could not retire Discord SD record\n");
    } else if (result != OUTBOX_EMPTY) {
        retry = true;
    }

    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&webhook_lock);
    if (strcmp(job->url, g_motion_detector.webhook_url) == 0) {
        /* Never clear the pending flag here. Another capture may have
         * published a file since the worker took its directory snapshot. */
        if (more || retry) outbox_pending = true;
        if (delivered) last_webhook_us = now;
        if (retry) {
            unsigned delay = outbox_backoff_s ? outbox_backoff_s * 2 : 5;
            if (result == OUTBOX_RETRY && delay < 60) delay = 60;
            if (status == 401 || status == 403 || status == 404 || delay > 300) delay = 300;
            outbox_backoff_s = delay;
            outbox_retry_us = now + (int64_t)delay * 1000000;
        } else {
            outbox_backoff_s = 0;
            outbox_retry_us = 0;
        }
    }
    webhook_busy = false;
    portEXIT_CRITICAL(&webhook_lock);
}

static void outbox_task(void *arg)
{
    (void)arg;
    WebhookJob job = {0};
    portENTER_CRITICAL(&webhook_lock);
    strlcpy(job.url, g_motion_detector.webhook_url, sizeof(job.url));
    bool enabled = g_motion_detector.webhook_enabled && g_motion_detector.send_discord_image;
    if (!enabled) webhook_busy = false;
    portEXIT_CRITICAL(&webhook_lock);
    if (enabled) outbox_run(&job);
    vTaskDelete(NULL);
}

static void outbox_kick(void *arg)
{
    (void)arg;
    if (!is_wifi_sta_connected()) return;
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&webhook_lock);
    bool start = outbox_pending && !webhook_busy && g_motion_detector.webhook_enabled &&
                 g_motion_detector.send_discord_image && now >= outbox_retry_us &&
                 webhook_wait_seconds_locked(now) == 0;
    if (start) {
        outbox_pending = false;
        webhook_busy = true;
    }
    portEXIT_CRITICAL(&webhook_lock);
    if (start && xTaskCreate(outbox_task, "disc_sd", 12288, NULL, 4, NULL) != pdPASS) {
        portENTER_CRITICAL(&webhook_lock);
        webhook_busy = false;
        outbox_pending = true;
        portEXIT_CRITICAL(&webhook_lock);
    }
}

static void send_motion_webhook(WebhookJob *job)
{
    if (!job) return;
    if (!webhook_current(job)) {
        free(job->jpeg);
        free(job);
        return;
    }
    if (job->jpeg && outbox_timer && outbox_push(job)) {
        portENTER_CRITICAL(&webhook_lock);
        outbox_pending = true;
        portEXIT_CRITICAL(&webhook_lock);
        free(job->jpeg);
        free(job);
        outbox_kick(NULL);
        return;
    }

    /* Text alerts and images without writable storage retain direct delivery. */
    if (job->jpeg) glog("[MOTION] Discord SD queue unavailable, trying direct delivery\n");
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&webhook_lock);
    bool start = !webhook_busy && webhook_wait_seconds_locked(now) == 0;
    if (start) webhook_busy = true;
    portEXIT_CRITICAL(&webhook_lock);
    if (!start) {
        glog("[MOTION] Discord #%d skipped, uploader busy or cooling down and no queue space\n", job->event);
        free(job->jpeg);
        free(job);
        return;
    }
    if (job->include_image && !job->jpeg) {
        glog("[MOTION] Color capture unavailable, sending text alert\n");
    }
    if (xTaskCreate(webhook_task, "disc_webhook", 12288, job, 4, NULL) != pdPASS) {
        glog("[MOTION] Cannot start Discord task\n");
        finish_webhook(job, false);
    }
}

static void motion_detection_task(void *arg)
{
    int warmup_frames = MOTION_WARMUP_FRAMES;
    MotionTracker tracker = {0};

    glog("[MOTION] Running: QQVGA thresh=%d interval=%dms trigger=%d%% step=%d psram=%s capture=%d flash=%d clip=%ds\n",
         g_motion_detector.threshold,
         g_motion_detector.interval_ms,
         g_motion_detector.trigger_percent,
         g_motion_detector.sample_step,
         g_motion_detector.using_psram ? "yes" : "no",
         g_motion_detector.capture_mode,
         g_motion_detector.flash_mode,
         g_motion_detector.clip_seconds);

    if (g_motion_detector.flash_mode == MOTION_FLASH_AUTO &&
        is_wifi_sta_connected()) {
        (void)wifi_manager_wait_for_valid_time(1500);
    }
    (void)motion_detector_get_night_time(NULL);

    while (g_motion_detector.is_running) {
        TickType_t sample_start = xTaskGetTickCount();
        camera_fb_t *fb = esp_camera_fb_get();
        if (!g_motion_detector.is_running) {
            if (fb) esp_camera_fb_return(fb);
            break;
        }
        if (!fb || fb->format != PIXFORMAT_GRAYSCALE || (int)fb->len < prev_frame_len) {
            if (fb) esp_camera_fb_return(fb);
            tracker.pending = false;
            vTaskDelay(pdMS_TO_TICKS(g_motion_detector.interval_ms));
            continue;
        }

        /* Drain startup frames at camera speed, also after JPEG capture.
         * esp_camera_fb_get blocks for a fresh frame when the queue is empty. */
        if (warmup_frames > 0) {
            if (--warmup_frames == 0) memcpy(prev_frame_buf, fb->buf, prev_frame_len);
            esp_camera_fb_return(fb);
            continue;
        }

        MotionScore score = motion_score(&tracker, fb->buf, prev_frame_buf, frame_width, frame_height,
                                         g_motion_detector.threshold, g_motion_detector.sample_step);
        g_motion_detector.low_light = tracker.low_light;
        g_motion_detector.effective_threshold = score.cutoff;
        if (motion_update(&tracker, score, g_motion_detector.trigger_percent,
                          fb->buf, prev_frame_buf, prev_frame_len)) {
            g_motion_detector.motion_count++;
            glog("[MOTION] #%d %.1f%% scene, %.1f%% peak region\n",
                 g_motion_detector.motion_count, score.scene_pct, score.region_pct);

            /* A pending upload must not suppress a new color capture when
             * image alerts can be spooled to SD. */
            WebhookJob *job = prepare_motion_webhook(score.scene_pct);
            int mode = g_motion_detector.capture_mode;
            bool save_photo = mode == MOTION_CAPTURE_PHOTO || g_motion_detector.save_snapshots;
            if (mode == MOTION_CAPTURE_VIDEO || save_photo || (job && job->include_image)) {
                esp_camera_fb_return(fb);
                fb = NULL;
                deinit_camera();
                motion_run_trigger_capture(mode, save_photo, job);
                warmup_frames = MOTION_WARMUP_FRAMES;
                tracker.active = false;
                tracker.quiet_frames = 0;
                tracker.light_frames = 0;
            }
            send_motion_webhook(job);
        }

        if (fb) {
            /* Hold the only buffer during the wait. Returning it early would
             * queue a stale sample immediately, before the detection interval. */
            int delay_ms = tracker.pending ? MOTION_CONFIRM_MS : g_motion_detector.interval_ms;
            TickType_t period = pdMS_TO_TICKS(delay_ms);
            TickType_t elapsed = xTaskGetTickCount() - sample_start;
            while (g_motion_detector.is_running && elapsed < period) {
                TickType_t wait = period - elapsed;
                if (wait > pdMS_TO_TICKS(500)) wait = pdMS_TO_TICKS(500);
                vTaskDelay(wait);
                elapsed = xTaskGetTickCount() - sample_start;
            }
            esp_camera_fb_return(fb);
        }
    }

    deinit_camera();
    free(prev_frame_buf);
    prev_frame_buf = NULL;
    glog("[MOTION] Stopped (%d events)\n", g_motion_detector.motion_count);
    motion_task_handle = NULL;
    s_motion_task_exited = true;
    vTaskDelete(NULL);
}

void motion_detector_init(void)
{
    g_motion_detector.is_initialized = true;
    g_motion_detector.is_running = false;
    g_motion_detector.motion_count = 0;
    g_motion_detector.threshold = CONFIG_MOTION_DETECT_THRESHOLD;
    g_motion_detector.interval_ms = CONFIG_MOTION_DETECT_INTERVAL_MS;
    g_motion_detector.trigger_percent = CONFIG_MOTION_DETECT_PERCENT;
    g_motion_detector.sample_step = CONFIG_MOTION_DETECT_SAMPLE_STEP;
    g_motion_detector.save_snapshots = false;
    g_motion_detector.send_discord_image = true;
    g_motion_detector.webhook_enabled = false;
    g_motion_detector.webhook_cooldown_ms = MOTION_INITIAL_COOLDOWN_MS;
    g_motion_detector.using_psram = false;
    g_motion_detector.webhook_url[0] = '\0';
    g_motion_detector.capture_mode = MOTION_CAPTURE_OFF;
    g_motion_detector.flash_mode = MOTION_FLASH_OFF;
    g_motion_detector.clip_seconds = 5;
    g_motion_detector.time_valid = false;
    g_motion_detector.night_time = false;
    g_motion_detector.last_capture_ok = false;
    g_motion_detector.last_capture[0] = '\0';
    s_motion_task_exited = true;
    last_webhook_us = 0;
    rate_limited_until_us = 0;
    load_webhook_from_nvs();
    load_motion_settings_from_nvs();
    outbox_pending = g_motion_detector.webhook_enabled;
    if (!outbox_timer) {
        const esp_timer_create_args_t timer = {
            .callback = outbox_kick,
            .name = "disc_retry",
            .skip_unhandled_events = true,
        };
        if (esp_timer_create(&timer, &outbox_timer) != ESP_OK ||
            esp_timer_start_periodic(outbox_timer, 3000000) != ESP_OK) {
            if (outbox_timer) esp_timer_delete(outbox_timer);
            outbox_timer = NULL;
            glog("[MOTION] Discord SD retry timer unavailable, using direct delivery\n");
        }
    }
    (void)motion_detector_get_night_time(NULL);
    glog("[MOTION] Manager initialized\n");
}

esp_err_t motion_detector_start(void)
{
    if (g_motion_detector.is_running) {
        glog("[MOTION] Already running\n");
        return ESP_OK;
    }
    if (!s_motion_task_exited) {
        glog("[MOTION] Previous stop still in progress\n");
        return ESP_ERR_INVALID_STATE;
    }

    if (!init_camera()) return ESP_FAIL;

    bool psram = g_motion_detector.using_psram;
    int caps = psram ? (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : MALLOC_CAP_8BIT;

    prev_frame_buf = heap_caps_malloc(prev_frame_len, caps);
    if (!prev_frame_buf && psram) prev_frame_buf = malloc(prev_frame_len);
    if (!prev_frame_buf) {
        glog("[MOTION] Failed to alloc prev frame buffer\n");
        deinit_camera();
        return ESP_FAIL;
    }

    g_motion_detector.is_running = true;
    g_motion_detector.low_light = false;
    g_motion_detector.effective_threshold = 0;
    g_motion_detector.motion_count = 0;
    g_motion_detector.last_capture_ok = false;
    g_motion_detector.last_capture[0] = '\0';
    s_motion_task_exited = false;

    BaseType_t ret = xTaskCreate(
        motion_detection_task, "motion_det", 8192, NULL, 5, &motion_task_handle);

    if (ret != pdPASS) {
        glog("[MOTION] Task create failed\n");
        s_motion_task_exited = true;
        g_motion_detector.is_running = false;
        free(prev_frame_buf);
        prev_frame_buf = NULL;
        deinit_camera();
        return ESP_FAIL;
    }

    return ESP_OK;
}

bool motion_detector_stop(void)
{
    if (!g_motion_detector.is_running && s_motion_task_exited) return true;
    g_motion_detector.is_running = false;
    int waited_ms = 0;
    while (!s_motion_task_exited && waited_ms < 6000) {
        vTaskDelay(pdMS_TO_TICKS(50));
        waited_ms += 50;
    }
    if (!s_motion_task_exited) {
        glog("[MOTION] Stop timed out waiting for task; will not free active buffers\n");
        return false;
    }
    return true;
}

void motion_detector_set_threshold(int threshold)
{
    if (threshold < 1) threshold = 1;
    if (threshold > 255) threshold = 255;
    g_motion_detector.threshold = threshold;
    glog("[MOTION] Threshold=%d\n", threshold);
}

void motion_detector_set_interval(int interval_ms)
{
    if (interval_ms < 100) interval_ms = 100;
    if (interval_ms > 10000) interval_ms = 10000;
    g_motion_detector.interval_ms = interval_ms;
    glog("[MOTION] Interval=%dms\n", interval_ms);
}

void motion_detector_set_trigger_percent(int percent)
{
    if (percent < 1) percent = 1;
    if (percent > 100) percent = 100;
    g_motion_detector.trigger_percent = percent;
    glog("[MOTION] Trigger=%d%%\n", percent);
}

void motion_detector_set_sample_step(int sample_step)
{
    if (sample_step < 1) sample_step = 1;
    if (sample_step > 32) sample_step = 32;
    g_motion_detector.sample_step = sample_step;
    glog("[MOTION] Sample=%d\n", sample_step);
}

void motion_detector_set_save_snapshots(bool save)
{
    g_motion_detector.save_snapshots = save;
    glog("[MOTION] Snapshots=%s\n", save ? "ON" : "OFF");
}

void motion_detector_set_discord_image(bool enabled)
{
    portENTER_CRITICAL(&webhook_lock);
    g_motion_detector.send_discord_image = enabled;
    if (enabled) outbox_pending = true;
    portEXIT_CRITICAL(&webhook_lock);
    glog("[MOTION] Discord image=%s\n", enabled ? "ON" : "OFF");
}

static esp_err_t save_motion_setting_u8(const char *key, uint8_t value)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(MOTION_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, key, value);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static void load_motion_settings_from_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(MOTION_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
    uint8_t val = 0;
    if (nvs_get_u8(h, MOTION_NVS_ORIENTATION_KEY, &val) == ESP_OK && val >= 1 && val <= 8) {
        webhook_orientation = val;
    }
    if (nvs_get_u8(h, MOTION_NVS_CAPTURE_MODE_KEY, &val) == ESP_OK &&
        val <= MOTION_CAPTURE_VIDEO) {
        g_motion_detector.capture_mode = val;
    }
    if (nvs_get_u8(h, MOTION_NVS_FLASH_MODE_KEY, &val) == ESP_OK &&
        val <= MOTION_FLASH_AUTO) {
        g_motion_detector.flash_mode = val;
    }
    if (nvs_get_u8(h, MOTION_NVS_CLIP_SECONDS_KEY, &val) == ESP_OK &&
        val >= 1 && val <= MOTION_VIDEO_MAX_SECONDS) {
        g_motion_detector.clip_seconds = val;
    }
    nvs_close(h);
}

esp_err_t motion_detector_set_webhook_orientation(uint8_t orientation)
{
    if (orientation < 1 || orientation > 8) return ESP_ERR_INVALID_ARG;
    if (orientation == webhook_orientation) return ESP_OK;
    esp_err_t err = save_motion_setting_u8(MOTION_NVS_ORIENTATION_KEY, orientation);
    if (err != ESP_OK) return err;
    portENTER_CRITICAL(&webhook_lock);
    webhook_orientation = orientation;
    portEXIT_CRITICAL(&webhook_lock);
    return ESP_OK;
}

void motion_detector_set_capture_mode(int mode)
{
    if (mode < MOTION_CAPTURE_OFF || mode > MOTION_CAPTURE_VIDEO) {
        mode = MOTION_CAPTURE_OFF;
    }
    g_motion_detector.capture_mode = mode;
    save_motion_setting_u8(MOTION_NVS_CAPTURE_MODE_KEY, (uint8_t)mode);
    glog("[MOTION] Capture mode=%d\n", mode);
}

void motion_detector_set_flash_mode(int mode)
{
    if (mode < MOTION_FLASH_OFF || mode > MOTION_FLASH_AUTO) {
        mode = MOTION_FLASH_OFF;
    }
    g_motion_detector.flash_mode = mode;
    save_motion_setting_u8(MOTION_NVS_FLASH_MODE_KEY, (uint8_t)mode);
    glog("[MOTION] Flash mode=%d\n", mode);
}

void motion_detector_set_clip_seconds(int seconds)
{
    if (seconds < 1) seconds = 1;
    if (seconds > MOTION_VIDEO_MAX_SECONDS) seconds = MOTION_VIDEO_MAX_SECONDS;
    g_motion_detector.clip_seconds = seconds;
    save_motion_setting_u8(MOTION_NVS_CLIP_SECONDS_KEY, (uint8_t)seconds);
    glog("[MOTION] Clip length=%ds\n", seconds);
}

static esp_err_t save_webhook_to_nvs(const char *url)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(MOTION_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    if (url && url[0]) {
        err = nvs_set_str(h, MOTION_NVS_WEBHOOK_KEY, url);
    } else {
        err = nvs_erase_key(h, MOTION_NVS_WEBHOOK_KEY);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static void load_webhook_from_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(MOTION_NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(g_motion_detector.webhook_url);
    if (nvs_get_str(h, MOTION_NVS_WEBHOOK_KEY, g_motion_detector.webhook_url, &len) == ESP_OK) {
        g_motion_detector.webhook_enabled = true;
        glog("[MOTION] Webhook restored from NVS\n");
    }
    nvs_close(h);
}

esp_err_t motion_detector_set_webhook(const char *url)
{
    if (!url) url = "";
    if (strlen(url) >= sizeof(g_motion_detector.webhook_url)) return ESP_ERR_INVALID_SIZE;
    esp_err_t err = save_webhook_to_nvs(url);
    if (err != ESP_OK) {
        glog("[MOTION] Cannot save webhook: %s\n", esp_err_to_name(err));
        return err;
    }
    portENTER_CRITICAL(&webhook_lock);
    strlcpy(g_motion_detector.webhook_url, url, sizeof(g_motion_detector.webhook_url));
    g_motion_detector.webhook_enabled = url[0] != '\0';
    outbox_pending = g_motion_detector.webhook_enabled;
    outbox_retry_us = 0;
    outbox_backoff_s = 0;
    last_webhook_us = 0;
    rate_limited_until_us = 0;
    portEXIT_CRITICAL(&webhook_lock);
    glog("[MOTION] Discord webhook %s\n", url[0] ? "enabled" : "disabled");
    return ESP_OK;
}

esp_err_t motion_detector_clear_webhook(void)
{
    return motion_detector_set_webhook("");
}

void motion_detector_set_webhook_cooldown(int cooldown_ms)
{
    if (cooldown_ms < 0) cooldown_ms = 0;
    if (cooldown_ms > 3600000) cooldown_ms = 3600000;
    portENTER_CRITICAL(&webhook_lock);
    g_motion_detector.webhook_cooldown_ms = cooldown_ms;
    portEXIT_CRITICAL(&webhook_lock);
    glog("[MOTION] Cooldown=%dms\n", cooldown_ms);
}

MotionDetectorState motion_detector_get_state(void)
{
    MotionDetectorState state = g_motion_detector;
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&webhook_lock);
    state.webhook_busy = webhook_busy;
    state.webhook_wait_seconds = webhook_wait_seconds_locked(now);
    portEXIT_CRITICAL(&webhook_lock);
    return state;
}
