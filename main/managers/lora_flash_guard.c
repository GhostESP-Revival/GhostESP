// Runs LoRa flash writes on an internal-RAM stack. See lora_flash_guard.h.
#include "sdkconfig.h"
#ifdef CONFIG_HAS_LORA

#include "managers/lora_flash_guard.h"

#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "LoRaFlash";

// NVS set_blob + commit on the largest LoRa record (chat ring, peer index)
// plus ESP_LOG formatting. The chat blob itself is heap-allocated.
#define FLASH_GUARD_STACK 4096
#define FLASH_GUARD_PRIO 10  // same as lora_rx, so the waiting caller is not starved

typedef struct {
    lora_flash_guard_fn_t fn;
    void *arg;
} flash_job_t;

static StaticSemaphore_t s_call_lock_buf;
static StaticSemaphore_t s_done_buf;
static SemaphoreHandle_t s_call_lock;  // one job in flight at a time
static SemaphoreHandle_t s_done;       // worker -> caller: job finished
static QueueHandle_t s_jobs;
static TaskHandle_t s_worker;
static bool s_create_failed;

static bool stack_is_internal(void) {
    const void *sp = (const void *)esp_cpu_get_sp();
    return esp_ptr_in_dram(sp)
#if CONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP
           || esp_ptr_in_rtc_dram_fast(sp)
#endif
        ;
}

static void flash_guard_task(void *unused) {
    (void)unused;
    flash_job_t job;
    for (;;) {
        if (xQueueReceive(s_jobs, &job, portMAX_DELAY) == pdTRUE) {
            job.fn(job.arg);
            xSemaphoreGive(s_done);
        }
    }
}

void lora_flash_guard_init(void) {
    if (!s_call_lock) s_call_lock = xSemaphoreCreateMutexStatic(&s_call_lock_buf);
    if (!s_done) s_done = xSemaphoreCreateBinaryStatic(&s_done_buf);
}

// Called with s_call_lock held. The worker is created on first need only, so
// boards whose LoRa stacks are all internal never pay for it.
static bool ensure_worker(void) {
    if (s_worker) return true;
    if (s_create_failed) return false;
    if (!s_jobs) s_jobs = xQueueCreate(1, sizeof(flash_job_t));
    // xTaskCreate takes stack and TCB from internal RAM (the default caps).
    if (!s_jobs || xTaskCreate(flash_guard_task, "lora_flash", FLASH_GUARD_STACK,
                               NULL, FLASH_GUARD_PRIO, &s_worker) != pdPASS) {
        s_worker = NULL;
        s_create_failed = true;
        ESP_LOGW(TAG, "flash worker create failed (internal free %u); "
                      "chat and peer updates from the radio will not be saved",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return false;
    }
    return true;
}

bool lora_flash_guard_run(lora_flash_guard_fn_t fn, void *arg) {
    if (!fn) return false;
    if (stack_is_internal()) {
        fn(arg);
        return true;
    }
    if (!s_call_lock || !s_done) {
        // Not initialised: running here would assert, so skip the write.
        ESP_LOGW(TAG, "flash write skipped: guard not initialised");
        return false;
    }
    xSemaphoreTake(s_call_lock, portMAX_DELAY);
    bool ok = ensure_worker();
    if (ok) {
        flash_job_t job = {.fn = fn, .arg = arg};
        xQueueSend(s_jobs, &job, portMAX_DELAY);
        xSemaphoreTake(s_done, portMAX_DELAY);
    }
    xSemaphoreGive(s_call_lock);
    return ok;
}

#endif /* CONFIG_HAS_LORA */
