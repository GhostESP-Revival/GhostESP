#ifndef CAMERA_STREAM_MANAGER_H
#define CAMERA_STREAM_MANAGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include <esp_http_server.h>

typedef struct {
    bool is_running;
    int quality;
    int frame_size;
    int fps_target;
    bool using_psram;
    int client_count;
    int frames_sent;
    bool vflip;
    bool hmirror;
} CameraStreamState;

void camera_stream_init(void);
esp_err_t camera_stream_start(void);
void camera_stream_stop(void);
esp_err_t camera_stream_start_motion(void);
/* Pair each successful begin with end on the same task after returning the frame. */
bool camera_stream_begin_capture(void);
void camera_stream_end_capture(void);
void camera_stream_set_quality(int quality);
void camera_stream_set_framesize(const char *name);
void camera_stream_set_fps(int fps);
void camera_stream_set_vflip(bool enabled);
void camera_stream_set_hmirror(bool enabled);
CameraStreamState camera_stream_get_state(void);
bool camera_stream_get_temperature_c(float *out_celsius);
bool camera_stream_is_thermal_shutdown(void);
esp_err_t camera_stream_page_handler(httpd_req_t *req);
#define CAMERA_MDNS_SERVICE "_ghostcam"
void camera_stream_instance_name(char *name, size_t size);
esp_err_t camera_stream_peers_http_handler(httpd_req_t *req);
esp_err_t camera_stream_http_handler(httpd_req_t *req);
esp_err_t camera_stream_api_handler(httpd_req_t *req);
esp_err_t camera_stream_status_http_handler(httpd_req_t *req);
esp_err_t camera_stream_snapshot_http_handler(httpd_req_t *req);
esp_err_t camera_stream_motion_get_http_handler(httpd_req_t *req);
esp_err_t camera_stream_motion_post_http_handler(httpd_req_t *req);
esp_err_t camera_stream_wifi_status_http_handler(httpd_req_t *req);
esp_err_t camera_stream_wifi_scan_http_handler(httpd_req_t *req);
esp_err_t camera_stream_wifi_connect_http_handler(httpd_req_t *req);

#endif
