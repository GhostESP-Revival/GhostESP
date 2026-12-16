#include "managers/camera_stream_manager.h"
#include "managers/ap_manager.h"
#include "managers/motion_detector_manager.h"
#include "core/glog.h"
#include "core/serial_manager.h"
#include "sdkconfig.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "img_converters.h"
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "camera_stream";

static volatile bool stream_running = false;
static volatile bool stream_active = false;

static CameraStreamState stream_state = {
    .is_running = false,
    .quality = 80,
    .frame_size = FRAMESIZE_SVGA,
    .fps_target = 15,
    .using_psram = false,
    .client_count = 0,
    .frames_sent = 0,
};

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

void camera_stream_init(void) {
    stream_state.is_running = false;
    stream_state.frames_sent = 0;
    stream_state.client_count = 0;
    glog("[CAM_STREAM] Initialized (default: SVGA, quality 80, 15 fps)\n");
}

static bool init_camera_stream(void) {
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
        .pixel_format = PIXFORMAT_JPEG,
        .frame_size = stream_state.frame_size,
        .jpeg_quality = stream_state.quality,
        .fb_count = has_psram ? 2 : 1,
        .fb_location = has_psram ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM,
        .grab_mode = CAMERA_GRAB_LATEST,
    };

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        glog("[CAM_STREAM] Camera init failed: %s\n", esp_err_to_name(err));
        return false;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s) {
        s->set_brightness(s, 0);
        s->set_contrast(s, 1);
        s->set_saturation(s, 0);
        s->set_sharpness(s, 1);
    }

    stream_state.using_psram = has_psram;

    glog("[CAM_STREAM] Camera: %s JPEG quality=%d (%s buffers)\n",
         framesize_to_name(stream_state.frame_size),
         stream_state.quality,
         has_psram ? "PSRAM" : "DRAM");
    return true;
}

esp_err_t camera_stream_start(void) {
    if (stream_running) {
        glog("[CAM_STREAM] Already running\n");
        return ESP_OK;
    }

    if (g_motion_detector.is_running) {
        glog("[CAM_STREAM] Stopping motion detector to free camera...\n");
        motion_detector_stop();
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    if (!init_camera_stream()) {
        glog("[CAM_STREAM] Failed to start\n");
        return ESP_FAIL;
    }

    stream_running = true;
    stream_state.is_running = true;
    stream_state.frames_sent = 0;
    glog("[CAM_STREAM] Started - %s @ %d fps, quality %d\n",
         framesize_to_name(stream_state.frame_size),
         stream_state.fps_target, stream_state.quality);
    return ESP_OK;
}

void camera_stream_stop(void) {
    if (!stream_running) {
        glog("[CAM_STREAM] Not running\n");
        return;
    }

    stream_running = false;

    int timeout = 60;
    while (stream_active && timeout-- > 0) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (stream_active) {
        glog("[CAM_STREAM] Warning: stream still active during stop\n");
    }

    esp_camera_deinit();
    stream_state.is_running = false;
    glog("[CAM_STREAM] Stopped (frames sent: %d)\n", stream_state.frames_sent);
}

void camera_stream_set_quality(int quality) {
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    stream_state.quality = quality;

    if (stream_running) {
        sensor_t *s = esp_camera_sensor_get();
        if (s) {
            s->set_quality(s, quality);
        }
    }
    glog("[CAM_STREAM] Quality set to %d\n", quality);
}

void camera_stream_set_framesize(const char *name) {
    if (!name) return;

    for (int i = 0; i < (int)FRAMESIZE_TABLE_LEN; i++) {
        if (strcasecmp(framesize_table[i].name, name) == 0) {
            int new_size = framesize_table[i].size;

            if (stream_running) {
                sensor_t *s = esp_camera_sensor_get();
                if (s) {
                    if (s->set_framesize(s, new_size) != 0) {
                        glog("[CAM_STREAM] Failed to set resolution to %s\n", name);
                        return;
                    }
                }
            }

            stream_state.frame_size = new_size;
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
    stream_state.fps_target = fps;
    glog("[CAM_STREAM] Target FPS set to %d\n", fps);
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

esp_err_t camera_stream_page_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;
    const char *html =
        "<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1,viewport-fit=cover'>"
        "<meta name='theme-color' content='#000'>"
        "<title>GhostESP Camera</title>"
        "<style>"
        ":root{color-scheme:dark;--bg:#000;--panel:#0a0a0a;--panel-2:#111114;--panel-3:#16161a;"
        "--line:rgba(255,255,255,.08);--line-strong:rgba(255,255,255,.18);--text:#fff;"
        "--muted:#b3b3b8;--dim:#76767d;--good:#34d399;--warn:#f59e0b;--bad:#f87171;"
        "--blue:#60a5fa;--radius:12px;--radius-sm:8px;--shadow:0 2px 12px rgba(0,0,0,.45);"
        "--mono:ui-monospace,SFMono-Regular,Menlo,Monaco,Consolas,'Liberation Mono',monospace;"
        "--body:'Space Grotesk',Inter,ui-sans-serif,system-ui,-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif}"
        "*{box-sizing:border-box}[hidden]{display:none!important}html,body{height:100%}"
        "body{margin:0;min-height:100vh;min-height:100dvh;overflow:hidden;background:var(--bg);"
        "color:var(--text);font-family:var(--body);-webkit-font-smoothing:antialiased;"
        "-moz-osx-font-smoothing:grayscale}"
        "button,input,select{font:inherit}button{color:inherit;background:none;border:none;cursor:pointer}"
        ".shell{width:min(1200px,100%);height:100vh;height:100dvh;margin:0 auto;"
        "padding:max(12px,env(safe-area-inset-top)) max(12px,env(safe-area-inset-right)) "
        "max(12px,env(safe-area-inset-bottom)) max(12px,env(safe-area-inset-left));"
        "display:grid;grid-template-rows:auto minmax(0,1fr) auto;gap:12px}"
        ".topbar{display:flex;align-items:center;justify-content:space-between;gap:12px;min-height:32px;padding:0 2px}"
        ".topbar h1{margin:0;font-size:1.05rem;font-weight:600;letter-spacing:-.02em;line-height:1.1}"
        ".status{display:inline-flex;align-items:center;gap:7px;padding:5px 10px;"
        "border:1px solid var(--line);border-radius:999px;background:var(--panel-2);color:var(--muted);"
        "font-family:var(--mono);font-size:.72rem;font-weight:500;letter-spacing:.02em;white-space:nowrap}"
        ".status .dot{width:8px;height:8px;border-radius:50%;background:var(--dim);flex:0 0 auto}"
        ".status[data-state='good']{color:var(--text)}"
        ".status[data-state='good'] .dot{background:var(--good);box-shadow:0 0 8px rgba(52,211,153,.35)}"
        ".status[data-state='warn'] .dot{background:var(--warn);box-shadow:0 0 8px rgba(245,158,11,.35)}"
        ".status[data-state='bad'] .dot{background:var(--bad);box-shadow:0 0 8px rgba(248,113,113,.35)}"
        ".stage{position:relative;min-height:0;display:flex;align-items:center;justify-content:center;"
        "overflow:hidden;border:1px solid var(--line);border-radius:var(--radius);background:var(--panel);"
        "box-shadow:var(--shadow)}"
        ".stage img{display:block;width:100%;height:100%;max-width:100%;max-height:100%;"
        "object-fit:contain;background:#000}"
        ".loading{position:absolute;inset:0;display:grid;place-items:center;pointer-events:none}"
        ".spinner{width:28px;height:28px;border:3px solid var(--line-strong);border-top-color:var(--text);"
        "border-radius:50%;animation:spin .8s linear infinite}"
        "@keyframes spin{to{transform:rotate(360deg)}}"
        ".controls{display:grid;grid-template-columns:minmax(170px,1.4fr) minmax(130px,1fr) minmax(90px,.8fr) auto;"
        "align-items:end;gap:12px;padding:12px 14px;border:1px solid var(--line);"
        "border-radius:var(--radius);background:var(--panel);box-shadow:var(--shadow)}"
        ".field{display:grid;gap:6px;min-width:0}"
        ".field-label{display:flex;align-items:center;justify-content:space-between;gap:8px;margin:0;"
        "color:var(--dim);font-size:.68rem;font-weight:600;letter-spacing:.1em;text-transform:uppercase;white-space:nowrap}"
        ".field output{color:var(--blue);font-family:var(--mono);font-size:.78rem;letter-spacing:0;text-transform:none}"
        "select,input[type=range]{width:100%;min-width:0}"
        "select{height:36px;padding:0 10px;border:1px solid var(--line);border-radius:var(--radius-sm);"
        "background:var(--bg);color:var(--text);font-size:.84rem;outline:none}"
        "select:focus{border-color:var(--line-strong);box-shadow:0 0 0 3px rgba(255,255,255,.06)}"
        "input[type=range]{height:36px;margin:0;padding:0;accent-color:var(--good);cursor:pointer}"
        ".btn{min-height:36px;padding:0 16px;border:1px solid var(--line-strong);border-radius:var(--radius-sm);"
        "background:var(--panel-2);color:var(--text);font-size:.84rem;font-weight:600;white-space:nowrap;"
        "cursor:pointer;transition:background .15s ease,border-color .15s ease;touch-action:manipulation}"
        ".btn:hover{background:var(--panel-3);border-color:rgba(255,255,255,.32)}"
        ".btn:active{transform:scale(.98)}"
        ".btn.primary{background:var(--text);color:var(--bg);border-color:var(--text)}"
        ".btn.primary:hover{background:#fff;border-color:#fff}"
        ".btn.danger{border-color:rgba(248,113,113,.4);background:rgba(248,113,113,.08);color:#fecaca}"
        ".btn.danger:hover{background:rgba(248,113,113,.16)}"
        "@media(max-width:640px){.shell{padding:max(8px,env(safe-area-inset-top)) max(8px,env(safe-area-inset-right)) "
        "max(8px,env(safe-area-inset-bottom)) max(8px,env(safe-area-inset-left));gap:8px}"
        ".controls{grid-template-columns:minmax(0,1fr) minmax(0,1fr);gap:10px;padding:12px}"
        ".field-quality{grid-column:1/-1}#toggle{grid-column:1/-1;min-height:44px}}"
        "@media(max-height:540px) and (orientation:landscape){.shell{gap:6px;"
        "padding-top:max(6px,env(safe-area-inset-top));padding-bottom:max(6px,env(safe-area-inset-bottom))}"
        ".topbar{min-height:24px}.controls{grid-template-columns:minmax(130px,1.2fr) minmax(100px,1fr) minmax(72px,.8fr) auto;"
        "gap:8px;padding:8px 10px}.field-quality{grid-column:auto}.field{gap:4px}"
        ".field-label{font-size:.58rem}#toggle{grid-column:auto;min-height:34px;padding:0 12px}"
        "select,input[type=range]{height:34px}select{padding:0 8px;font-size:.78rem}}"
        "@media(prefers-reduced-motion:reduce){.spinner{animation:none}}"
        "</style></head><body>"
        "<div class='shell'>"
        "<header class='topbar'><h1>Camera</h1>"
        "<span class='status' id='status' role='status' aria-live='polite'>"
        "<span class='dot' aria-hidden='true'></span><span id='statusText'>Starting</span></span></header>"
        "<main class='stage' id='stage'><img id='stream' alt='Camera stream' hidden>"
        "<div class='loading' id='loading' aria-hidden='true'><span class='spinner'></span></div></main>"
        "<section class='controls' aria-label='Camera controls'>"
        "<label class='field field-quality'><span class='field-label'>Quality "
        "<output id='qualityValue' for='quality'>80%</output></span>"
        "<input id='quality' type='range' min='10' max='100' step='1' value='80'></label>"
        "<label class='field'><span class='field-label'>Resolution</span>"
        "<select id='resolution'>"
        "<option value='QQVGA'>160x120</option>"
        "<option value='QVGA'>320x240</option>"
        "<option value='VGA'>640x480</option>"
        "<option value='SVGA' selected>800x600</option>"
        "<option value='XGA'>1024x768</option>"
        "<option value='SXGA'>1280x1024</option>"
        "<option value='UXGA'>1600x1200</option>"
        "</select></label>"
        "<label class='field'><span class='field-label'>FPS</span>"
        "<select id='fps'>"
        "<option value='5'>5</option><option value='10'>10</option>"
        "<option value='15' selected>15</option><option value='20'>20</option>"
        "<option value='25'>25</option><option value='30'>30</option>"
        "</select></label>"
        "<button class='btn danger' id='toggle' type='button' aria-label='Stop stream'>Stop</button>"
        "</section></div>"
        "<script>"
        "(function(){"
        "var stream=document.getElementById('stream'),"
        "loading=document.getElementById('loading'),"
        "statusEl=document.getElementById('status'),"
        "statusText=document.getElementById('statusText'),"
        "toggle=document.getElementById('toggle'),"
        "quality=document.getElementById('quality'),"
        "qualityValue=document.getElementById('qualityValue'),"
        "resolution=document.getElementById('resolution'),"
        "fps=document.getElementById('fps'),"
        "desired=false,startTimer=null,retryTimer=null,reloadTimer=null;"
        "var START_DELAY=1500,RETRY_DELAY=2500,RELOAD_DELAY=300;"
        "function cmd(command){return new Promise(function(resolve,reject){"
        "var xhr=new XMLHttpRequest();"
        "xhr.open('POST','/camera/api');"
        "xhr.setRequestHeader('Content-Type','application/json');"
        "xhr.timeout=5000;"
        "xhr.onload=function(){if(xhr.status>=200&&xhr.status<300){resolve();}"
        "else{reject(new Error('Request failed'));}};"
        "xhr.onerror=function(){reject(new Error('Network error'));};"
        "xhr.ontimeout=function(){reject(new Error('Request timeout'));};"
        "xhr.send(JSON.stringify({command:command}));});}"
        "function clearTimers(){"
        "if(startTimer){clearTimeout(startTimer);startTimer=null;}"
        "if(retryTimer){clearTimeout(retryTimer);retryTimer=null;}"
        "if(reloadTimer){clearTimeout(reloadTimer);reloadTimer=null;}}"
        "function setStatus(text,state){statusText.textContent=text;statusEl.dataset.state=state||'';}"
        "function showLoading(on){loading.hidden=!on;}"
        "function setToggle(running){"
        "toggle.textContent=running?'Stop':'Start';"
        "toggle.className=running?'btn danger':'btn primary';"
        "toggle.setAttribute('aria-label',running?'Stop stream':'Start stream');}"
        "function loadStream(){"
        "if(!desired)return;"
        "stream.hidden=true;showLoading(true);"
        "stream.src='/camera/stream?t='+Date.now();}"
        "function scheduleStart(){"
        "if(!desired)return;"
        "if(startTimer)clearTimeout(startTimer);"
        "startTimer=setTimeout(function(){startTimer=null;if(desired)loadStream();},START_DELAY);}"
        "function start(){"
        "if(desired)return;"
        "desired=true;clearTimers();setToggle(true);setStatus('Starting','warn');"
        "showLoading(true);stream.hidden=true;"
        "cmd('camerastream start').then(scheduleStart,function(){"
        "if(desired)setStatus('Unavailable','bad');scheduleStart();});}"
        "function stop(){"
        "if(!desired)return;"
        "desired=false;clearTimers();"
        "stream.hidden=true;stream.removeAttribute('src');showLoading(false);"
        "setStatus('Stopped','');setToggle(false);"
        "cmd('camerastream stop').catch(function(){});}"
        "stream.addEventListener('load',function(){"
        "if(!desired)return;"
        "retryTimer=null;stream.hidden=false;showLoading(false);"
        "setStatus('Streaming','good');});"
        "stream.addEventListener('error',function(){"
        "if(!desired)return;"
        "stream.hidden=true;showLoading(true);setStatus('Reconnecting','warn');"
        "if(retryTimer)return;"
        "retryTimer=setTimeout(function(){retryTimer=null;if(desired)loadStream();},RETRY_DELAY);});"
        "function applySetting(command,reload){"
        "cmd(command).catch(function(){});"
        "if(!reload||!desired)return;"
        "if(reloadTimer)clearTimeout(reloadTimer);"
        "reloadTimer=setTimeout(function(){reloadTimer=null;if(desired)loadStream();},RELOAD_DELAY);}"
        "toggle.addEventListener('click',function(){if(desired)stop();else start();});"
        "quality.addEventListener('input',function(){qualityValue.textContent=quality.value+'%';});"
        "quality.addEventListener('change',function(){applySetting('camerastream quality '+quality.value,false);});"
        "resolution.addEventListener('change',function(){applySetting('camerastream resolution '+resolution.value,true);});"
        "fps.addEventListener('change',function(){applySetting('camerastream fps '+fps.value,true);});"
        "document.addEventListener('visibilitychange',function(){"
        "if(document.visibilityState==='visible'&&desired&&stream.hidden)loadStream();});"
        "start();})();"
        "</script></body></html>";

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, must-revalidate");
    return httpd_resp_sendstr(req, html);
}

esp_err_t camera_stream_http_handler(httpd_req_t *req) {
    if (!ap_manager_webui_request_allowed(req)) return ESP_OK;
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

    stream_active = true;

    esp_err_t res = httpd_resp_set_type(req, "multipart/x-mixed-replace; boundary=frame");
    if (res != ESP_OK) {
        stream_active = false;
        return res;
    }

    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "X-Framerate", "15");

    TickType_t frame_delay = pdMS_TO_TICKS(1000 / stream_state.fps_target);
    int frames = 0;

    while (stream_running) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) {
            glog("[CAM_STREAM] Frame capture failed\n");
            break;
        }

        char part_hdr[96];
        int hl = snprintf(part_hdr, sizeof(part_hdr),
                          "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                          (unsigned)fb->len);

        res = httpd_resp_send_chunk(req, part_hdr, hl);
        if (res != ESP_OK) {
            esp_camera_fb_return(fb);
            break;
        }

        res = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);
        if (res != ESP_OK) {
            esp_camera_fb_return(fb);
            break;
        }

        res = httpd_resp_send_chunk(req, "\r\n", 2);
        esp_camera_fb_return(fb);
        if (res != ESP_OK) {
            break;
        }

        frames++;
        stream_state.frames_sent = frames;
        vTaskDelay(frame_delay);
    }

    stream_active = false;
    glog("[CAM_STREAM] Client disconnected after %d frames\n", frames);
    return ESP_OK;
}
