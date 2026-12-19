#ifndef LORA_FLASH_GUARD_H
#define LORA_FLASH_GUARD_H

#include <stdbool.h>

/*
 * Flash writes (NVS set/commit/erase) disable the flash/PSRAM cache, and ESP-IDF
 * asserts if the calling task's stack is in PSRAM
 * (esp_task_stack_is_sane_cache_disabled, with
 * CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM). The LoRa RX task keeps its stack
 * in PSRAM to save internal RAM, so any NVS write reached from the RX callback
 * crashed the board (issue #456: T-Deck Plus crashed on every received
 * Meshtastic message).
 *
 * lora_flash_guard_run() runs fn(arg) inline when the caller's stack is in
 * internal RAM, and otherwise hands it to a small internal-stack worker and
 * waits for it to finish, so callers keep synchronous semantics. fn must not
 * take a lock its caller already holds.
 *
 * Returns false (and fn is not run) only when the worker cannot be created;
 * the write is then skipped with a warning instead of crashing.
 */
typedef void (*lora_flash_guard_fn_t)(void *arg);

void lora_flash_guard_init(void);
bool lora_flash_guard_run(lora_flash_guard_fn_t fn, void *arg);

#endif /* LORA_FLASH_GUARD_H */
