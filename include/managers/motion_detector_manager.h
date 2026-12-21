#ifndef MOTION_DETECTOR_MANAGER_H
#define MOTION_DETECTOR_MANAGER_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    MOTION_CAPTURE_OFF = 0,
    MOTION_CAPTURE_PHOTO = 1,
    MOTION_CAPTURE_VIDEO = 2,
} motion_capture_mode_t;

typedef enum {
    MOTION_FLASH_OFF = 0,
    MOTION_FLASH_ON = 1,
    MOTION_FLASH_AUTO = 2,
} motion_flash_mode_t;

typedef struct {
    bool is_running;
    bool is_initialized;
    bool low_light;
    uint8_t effective_threshold;
    int threshold;
    int interval_ms;
    int trigger_percent;
    int sample_step;
    bool save_snapshots;
    bool send_discord_image;
    bool webhook_enabled;
    int webhook_cooldown_ms;
    bool webhook_busy;
    int webhook_wait_seconds;
    bool using_psram;
    int motion_count;
    char webhook_url[256];
    int capture_mode;       /* motion_capture_mode_t */
    int flash_mode;         /* motion_flash_mode_t */
    int clip_seconds;       /* short video length for motion capture */
    bool time_valid;
    bool night_time;
    bool last_capture_ok;
    char last_capture[96];
} MotionDetectorState;

void motion_detector_init(void);
esp_err_t motion_detector_start(void);
bool motion_detector_stop(void);
void motion_detector_set_threshold(int threshold);
void motion_detector_set_interval(int interval_ms);
void motion_detector_set_trigger_percent(int percent);
void motion_detector_set_sample_step(int sample_step);
void motion_detector_set_save_snapshots(bool save);
void motion_detector_set_discord_image(bool enabled);
esp_err_t motion_detector_set_webhook(const char *url);
esp_err_t motion_detector_clear_webhook(void);
esp_err_t motion_detector_set_webhook_orientation(uint8_t orientation);
void motion_detector_set_webhook_cooldown(int cooldown_ms);
void motion_detector_set_capture_mode(int mode);
void motion_detector_set_flash_mode(int mode);
void motion_detector_set_clip_seconds(int seconds);
bool motion_detector_get_night_time(bool *time_valid);
MotionDetectorState motion_detector_get_state(void);

extern MotionDetectorState g_motion_detector;

#endif
