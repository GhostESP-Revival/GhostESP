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
        "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1,viewport-fit=cover\"><meta name=\"theme-color\" content=\"#000\"><title>GhostESP Camera</title><style>\n"
        ":root{color-scheme:dark;--bg:#000;--panel:#0a0a0a;--panel-2:#111114;--panel-3:#16161a;--line:rgba(255,255,255,.08);--line-strong:rgba(255,255,255,.2);--text:#fff;--muted:#b3b3b8;--dim:#76767d;--good:#34d399;--warn:#f59e0b;--bad:#f87171;--radius:4px;--mono:ui-monospace,SFMono-Regular,Menlo,Monaco,Consolas,'Liberation Mono',monospace;--body:Inter,ui-sans-serif,system-ui,-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif}\n"
        "*{box-sizing:border-box}[hidden]{display:none!important}html,body{height:100%}\n"
        "body{margin:0;min-height:100vh;min-height:100dvh;overflow:hidden;background:var(--bg);color:var(--text);font-family:var(--body);-webkit-font-smoothing:antialiased;-moz-osx-font-smoothing:grayscale}\n"
        "button,input,select{font:inherit}button{color:inherit;background:none;border:none;cursor:pointer}\n"
        ".shell{width:min(1280px,100%);height:100vh;height:100dvh;margin:0 auto;display:grid;grid-template-rows:auto minmax(0,1fr) auto}\n"
        ".topbar{display:flex;align-items:center;justify-content:space-between;gap:12px;padding:10px 14px;border-bottom:1px solid var(--line);background:var(--panel)}\n"
        ".title{display:flex;align-items:baseline;gap:8px;min-width:0}\n"
        ".title h1{margin:0;font-size:.86rem;font-weight:600;letter-spacing:.01em}\n"
        ".title .device{color:var(--dim);font-family:var(--mono);font-size:.66rem;letter-spacing:.08em;text-transform:uppercase}\n"
        ".status{display:inline-flex;align-items:center;gap:6px;color:var(--muted);font-family:var(--mono);font-size:.66rem;letter-spacing:.05em;text-transform:uppercase;white-space:nowrap}\n"
        ".status .dot{width:6px;height:6px;border-radius:50%;background:var(--dim);flex:0 0 auto}\n"
        ".status[data-state='good'] .dot{background:var(--good)}\n"
        ".status[data-state='warn'] .dot{background:var(--warn)}\n"
        ".status[data-state='bad'] .dot{background:var(--bad)}\n"
        ".stage{position:relative;min-height:0;display:flex;align-items:center;justify-content:center;overflow:hidden;background:#000}\n"
        ".stage img{display:block;width:100%;height:100%;max-width:100%;max-height:100%;object-fit:contain;background:#000}\n"
        ".loading{position:absolute;inset:0;display:flex;align-items:center;justify-content:center;gap:8px;color:var(--dim);font-family:var(--mono);font-size:.66rem;letter-spacing:.08em;text-transform:uppercase;pointer-events:none}\n"
        ".spinner{width:13px;height:13px;border:1px solid var(--line-strong);border-top-color:var(--muted);border-radius:50%;animation:spin .8s linear infinite}\n"
        "@keyframes spin{to{transform:rotate(360deg)}}\n"
        ".controls{display:grid;grid-template-columns:minmax(150px,1fr) minmax(220px,1.6fr) minmax(88px,.6fr) auto;grid-template-areas:\"resolution quality fps actions\";align-items:start;gap:14px;padding:12px 14px;border-top:1px solid var(--line);background:var(--panel)}\n"
        ".field{display:grid;gap:5px;min-width:0}\n"
        ".resolution{grid-area:resolution}.quality{grid-area:quality}.fps{grid-area:fps}\n"
        ".actions{grid-area:actions;display:flex;align-items:flex-end;justify-content:flex-end;gap:6px;flex-wrap:wrap}\n"
        ".field-label{display:flex;align-items:center;justify-content:space-between;gap:8px;color:var(--dim);font-family:var(--mono);font-size:.6rem;font-weight:600;letter-spacing:.08em;text-transform:uppercase;white-space:nowrap}\n"
        ".field output{color:var(--muted);font-family:var(--mono);font-size:.66rem}\n"
        "select{width:100%;height:32px;padding:0 8px;border:1px solid var(--line);border-radius:var(--radius);background:var(--bg);color:var(--text);font-size:.8rem;outline:none}\n"
        "select:hover{border-color:var(--line-strong)}select:focus{border-color:var(--line-strong);box-shadow:0 0 0 2px rgba(255,255,255,.06)}\n"
        ".range-row{display:grid;gap:2px;min-width:0}\n"
        "input[type=range]{width:100%;height:22px;margin:0;padding:0;accent-color:#e5e7eb;cursor:pointer}\n"
        ".range-scale{display:flex;justify-content:space-between;gap:8px;color:var(--dim);font-family:var(--mono);font-size:.56rem;letter-spacing:.02em;white-space:nowrap}\n"
        ".btn{height:32px;min-width:84px;padding:0 14px;border:1px solid var(--line-strong);border-radius:var(--radius);background:var(--panel-2);color:var(--text);font-size:.78rem;font-weight:600;white-space:nowrap;cursor:pointer;transition:background .12s ease,border-color .12s ease}\n"
        ".btn:hover:not(:disabled){background:var(--panel-3);border-color:rgba(255,255,255,.32)}\n"
        ".btn:disabled{opacity:.4;cursor:not-allowed}\n"
        ".btn.primary{background:var(--text);color:var(--bg);border-color:var(--text)}\n"
        ".btn.primary:hover:not(:disabled){background:#e5e5e5;border-color:#e5e5e5}\n"
        ".btn.danger{border-color:rgba(248,113,113,.35);color:#fecaca;background:transparent}\n"
        ".btn.danger:hover:not(:disabled){background:rgba(248,113,113,.1);border-color:rgba(248,113,113,.5)}\n"
        "@media(max-width:640px){.topbar{padding:8px 10px}.controls{grid-template-columns:minmax(0,1fr) minmax(0,1fr);grid-template-areas:\"resolution fps\" \"quality quality\" \"actions actions\";gap:10px 12px;padding:10px}.actions .btn{flex:1 1 0;min-width:0;min-height:38px;padding:0 8px}}\n"
        "@media(max-height:520px) and (orientation:landscape){.topbar{padding:6px 12px}.controls{grid-template-columns:minmax(130px,1fr) minmax(160px,1.4fr) minmax(72px,.6fr) auto;grid-template-areas:\"resolution quality fps actions\";gap:10px;padding:8px 12px}.field{gap:3px}.field-label{font-size:.56rem}select,.btn{height:28px;font-size:.74rem}input[type=range]{height:18px}.range-scale{display:none}}\n"
        "@media(prefers-reduced-motion:reduce){.spinner{animation:none}}\n"
        "</style></head><body><div class=\"shell\">\n"
        "<header class=\"topbar\"><div class=\"title\"><h1>Camera</h1><span class=\"device\">GhostESP</span></div><span class=\"status\" id=\"status\" role=\"status\" aria-live=\"polite\"><span class=\"dot\" aria-hidden=\"true\"></span><span id=\"statusText\">Starting</span></span></header>\n"
        "<main class=\"stage\" id=\"stage\"><img id=\"stream\" alt=\"Camera stream\" hidden><div class=\"loading\" id=\"loading\" aria-hidden=\"true\"><span class=\"spinner\"></span><span>Connecting</span></div></main>\n"
        "<section class=\"controls\" aria-label=\"Camera controls\">\n"
        "<label class=\"field resolution\"><span class=\"field-label\">Resolution</span><select id=\"resolution\"><option value=\"QQVGA\">160 &times; 120</option><option value=\"QVGA\">320 &times; 240</option><option value=\"VGA\">640 &times; 480</option><option value=\"SVGA\" selected>800 &times; 600</option><option value=\"XGA\">1024 &times; 768</option><option value=\"SXGA\">1280 &times; 1024</option><option value=\"UXGA\">1600 &times; 1200</option></select></label>\n"
        "<label class=\"field quality\"><span class=\"field-label\">JPEG quality <output id=\"qualityValue\" for=\"quality\">80</output></span><div class=\"range-row\"><input id=\"quality\" type=\"range\" min=\"10\" max=\"100\" step=\"1\" value=\"80\"><div class=\"range-scale\"><span>10 &middot; smaller</span><span>100 &middot; best</span></div></div></label>\n"
        "<label class=\"field fps\"><span class=\"field-label\">Frame rate</span><select id=\"fps\"><option value=\"5\">5 fps</option><option value=\"10\">10 fps</option><option value=\"15\" selected>15 fps</option><option value=\"20\">20 fps</option><option value=\"25\">25 fps</option><option value=\"30\">30 fps</option></select></label>\n"
        "<div class=\"actions\"><button class=\"btn\" id=\"snap\" type=\"button\" title=\"Save current frame as JPEG\" aria-label=\"Capture photo\" disabled>Capture</button><button class=\"btn\" id=\"record\" type=\"button\" title=\"Record the stream to a video file\" aria-label=\"Record video\" disabled>Record</button><button class=\"btn danger\" id=\"toggle\" type=\"button\" aria-label=\"Stop stream\">Stop</button></div>\n"
        "</section></div>\n"
        "<script>\n"
        "(function(){\n"
        "var stream=document.getElementById('stream'),loading=document.getElementById('loading'),statusEl=document.getElementById('status'),statusText=document.getElementById('statusText'),toggle=document.getElementById('toggle'),quality=document.getElementById('quality'),qualityValue=document.getElementById('qualityValue'),resolution=document.getElementById('resolution'),fps=document.getElementById('fps'),snapBtn=document.getElementById('snap'),recordBtn=document.getElementById('record'),desired=false,startTimer=null,retryTimer=null,reloadTimer=null;\n"
        "var START_DELAY=1500,RETRY_DELAY=2500,RELOAD_DELAY=300;\n"
        "var REC_SUPPORTED=!!(window.MediaRecorder&&HTMLCanvasElement.prototype.captureStream);\n"
        "var rec=null,recChunks=[],recStream=null,recCanvas=null,recCtx=null,recRaf=null,recTimer=null,recStart=0;\n"
        "if(!REC_SUPPORTED){recordBtn.title='Video recording is not supported in this browser';}\n"
        "function cmd(command){return new Promise(function(resolve,reject){var xhr=new XMLHttpRequest();xhr.open('POST','/camera/api');xhr.setRequestHeader('Content-Type','application/json');xhr.timeout=5000;xhr.onload=function(){if(xhr.status>=200&&xhr.status<300){resolve();}else{reject(new Error('Request failed'));}};xhr.onerror=function(){reject(new Error('Network error'));};xhr.ontimeout=function(){reject(new Error('Request timeout'));};xhr.send(JSON.stringify({command:command}));});}\n"
        "function clearTimers(){if(startTimer){clearTimeout(startTimer);startTimer=null;}if(retryTimer){clearTimeout(retryTimer);retryTimer=null;}if(reloadTimer){clearTimeout(reloadTimer);reloadTimer=null;}}\n"
        "function setStatus(text,state){statusText.textContent=text;statusEl.dataset.state=state||'';}\n"
        "function showLoading(on){loading.hidden=!on;}\n"
        "function streamReady(){return desired&&!stream.hidden&&stream.complete&&stream.naturalWidth>0;}\n"
        "function updateButtons(){var ready=streamReady();snapBtn.disabled=!ready;if(!rec){recordBtn.disabled=!ready||!REC_SUPPORTED;recordBtn.className='btn';recordBtn.textContent='Record';recordBtn.setAttribute('aria-label','Record video');}else{recordBtn.disabled=false;}}\n"
        "function stamp(){var d=new Date(),p=function(n){return String(n).padStart(2,'0');};return d.getFullYear()+p(d.getMonth()+1)+p(d.getDate())+'_'+p(d.getHours())+p(d.getMinutes())+p(d.getSeconds());}\n"
        "function downloadBlob(blob,name){var url=URL.createObjectURL(blob),a=document.createElement('a');a.href=url;a.download=name;document.body.appendChild(a);a.click();a.remove();setTimeout(function(){URL.revokeObjectURL(url);},10000);}\n"
        "function makeCanvas(){var c=document.createElement('canvas');c.width=stream.naturalWidth||640;c.height=stream.naturalHeight||480;return c;}\n"
        "function capturePhoto(){if(!streamReady())return;var c=makeCanvas(),ctx=c.getContext('2d');ctx.drawImage(stream,0,0,c.width,c.height);var q=Math.min(1,Math.max(0.1,Number(quality.value)/100));c.toBlob(function(blob){if(!blob){setStatus('Capture failed','bad');setTimeout(function(){if(desired)setStatus('Streaming','good');},1500);return;}downloadBlob(blob,'ghostesp_'+stamp()+'.jpg');},'image/jpeg',q);}\n"
        "function pickMime(){if(!window.MediaRecorder)return '';var types=['video/webm;codecs=vp9','video/webm;codecs=vp8','video/webm','video/mp4'];for(var i=0;i<types.length;i++){if(MediaRecorder.isTypeSupported(types[i]))return types[i];}return '';}\n"
        "function clearRecTimers(){if(recRaf){cancelAnimationFrame(recRaf);recRaf=null;}if(recTimer){clearInterval(recTimer);recTimer=null;}}\n"
        "function stopRecording(){if(!rec)return;clearRecTimers();var active=rec;rec=null;recordBtn.className='btn';recordBtn.textContent='Record';recordBtn.disabled=true;recordBtn.setAttribute('aria-label','Record video');try{if(active.state!=='inactive')active.stop();}catch(e){}}\n"
        "function startRecording(){\n"
        " if(!REC_SUPPORTED||!streamReady()||rec)return;\n"
        " recCanvas=makeCanvas();recCtx=recCanvas.getContext('2d');recCtx.drawImage(stream,0,0,recCanvas.width,recCanvas.height);\n"
        " var targetFps=Math.min(30,Math.max(5,Number(fps.value)||15));\n"
        " try{recStream=recCanvas.captureStream(targetFps);}catch(e){recCanvas=null;recCtx=null;return;}\n"
        " recChunks=[];var mime=pickMime();var actualMime=mime||'video/webm';\n"
        " try{rec=new MediaRecorder(recStream,mime?{mimeType:mime}:undefined);actualMime=rec.mimeType||actualMime;}catch(e){recStream.getTracks().forEach(function(t){try{t.stop();}catch(_e){}});recStream=null;recCanvas=null;recCtx=null;return;}\n"
        " rec.ondataavailable=function(e){if(e.data&&e.data.size)recChunks.push(e.data);};\n"
        " rec.onerror=function(){setStatus('Recording failed','bad');};\n"
        " rec.onstop=function(){\n"
        "  clearRecTimers();\n"
        "  if(recStream){recStream.getTracks().forEach(function(t){try{t.stop();}catch(_e){}});recStream=null;}\n"
        "  var blob=new Blob(recChunks,{type:actualMime});var ext=actualMime.indexOf('mp4')>=0?'mp4':'webm';\n"
        "  recChunks=[];rec=null;recCanvas=null;recCtx=null;\n"
        "  if(blob.size>0)downloadBlob(blob,'ghostesp_'+stamp()+'.'+ext);\n"
        "  updateButtons();\n"
        " };\n"
        " try{rec.start(1000);}catch(e){rec=null;if(recStream){recStream.getTracks().forEach(function(t){try{t.stop();}catch(_e){}});recStream=null;}recCanvas=null;recCtx=null;updateButtons();return;}\n"
        " recStart=Date.now();recordBtn.className='btn danger';recordBtn.textContent='Stop 00:00';recordBtn.setAttribute('aria-label','Stop recording');recordBtn.disabled=false;\n"
        " function draw(){if(!rec)return;if(!stream.hidden&&stream.naturalWidth>0){try{recCtx.drawImage(stream,0,0,recCanvas.width,recCanvas.height);}catch(_e){}}recRaf=requestAnimationFrame(draw);}\n"
        " recRaf=requestAnimationFrame(draw);\n"
        " recTimer=setInterval(function(){if(!rec)return;var s=Math.floor((Date.now()-recStart)/1000),mm=String(Math.floor(s/60)).padStart(2,'0'),ss=String(s%60).padStart(2,'0');recordBtn.textContent='Stop '+mm+':'+ss;},250);\n"
        " updateButtons();\n"
        "}\n"
        "function setToggle(running){toggle.textContent=running?'Stop':'Start';toggle.className=running?'btn danger':'btn primary';toggle.setAttribute('aria-label',running?'Stop stream':'Start stream');}\n"
        "function loadStream(){if(!desired)return;stream.hidden=true;updateButtons();showLoading(true);stream.src='/camera/stream?t='+Date.now();}\n"
        "function scheduleStart(){if(!desired)return;if(startTimer)clearTimeout(startTimer);startTimer=setTimeout(function(){startTimer=null;if(desired)loadStream();},START_DELAY);}\n"
        "function start(){if(desired)return;desired=true;clearTimers();setToggle(true);setStatus('Starting','warn');showLoading(true);stream.hidden=true;updateButtons();cmd('camerastream start').then(scheduleStart,function(){if(desired)setStatus('Unavailable','bad');scheduleStart();});}\n"
        "function stop(){if(!desired)return;if(rec)stopRecording();desired=false;clearTimers();stream.hidden=true;stream.removeAttribute('src');showLoading(false);setStatus('Stopped','');setToggle(false);updateButtons();cmd('camerastream stop').catch(function(){});}\n"
        "stream.addEventListener('load',function(){if(!desired)return;retryTimer=null;stream.hidden=false;showLoading(false);setStatus('Streaming','good');updateButtons();});\n"
        "stream.addEventListener('error',function(){if(!desired)return;stream.hidden=true;updateButtons();showLoading(true);setStatus('Reconnecting','warn');if(retryTimer)return;retryTimer=setTimeout(function(){retryTimer=null;if(desired)loadStream();},RETRY_DELAY);});\n"
        "function applySetting(command,reload){cmd(command).catch(function(){});if(!reload||!desired)return;if(reloadTimer)clearTimeout(reloadTimer);reloadTimer=setTimeout(function(){reloadTimer=null;if(desired)loadStream();},RELOAD_DELAY);}\n"
        "toggle.addEventListener('click',function(){if(desired)stop();else start();});\n"
        "snapBtn.addEventListener('click',capturePhoto);\n"
        "recordBtn.addEventListener('click',function(){if(rec)stopRecording();else startRecording();});\n"
        "quality.addEventListener('input',function(){qualityValue.textContent=quality.value;});\n"
        "quality.addEventListener('change',function(){applySetting('camerastream quality '+quality.value,false);});\n"
        "resolution.addEventListener('change',function(){applySetting('camerastream resolution '+resolution.value,true);});\n"
        "fps.addEventListener('change',function(){applySetting('camerastream fps '+fps.value,true);});\n"
        "document.addEventListener('visibilitychange',function(){if(document.visibilityState==='visible'&&desired&&stream.hidden)loadStream();});\n"
        "start();\n"
        "})();\n"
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
