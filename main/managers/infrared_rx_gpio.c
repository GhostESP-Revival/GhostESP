/**
 * @file infrared_rx_gpio.c
 * @brief GPIO interrupt-based IR receiver
 *
 * Uses GPIO interrupts and hardware timer instead of RMT RX for reliable IR reception
 * Based on IRremoteESP8266 library approach
 */

#include "managers/infrared_manager.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "managers/infrared_decoder.h"
#include <string.h>

#ifdef CONFIG_HAS_INFRARED_RX

static const char *TAG = "ir_rx_gpio";

#define IR_RX_BUFFER_SIZE 512  // Raw timing buffer size
#define IR_RX_TIMEOUT_US 15000 // 15ms timeout (same as IRremote library default)
#define IR_RX_TICK_US 2        // 2us per tick for timing precision

// RX state machine
typedef enum {
    IR_RX_STATE_IDLE = 0,
    IR_RX_STATE_MARK,
    IR_RX_STATE_SPACE,
    IR_RX_STATE_STOP
} ir_rx_state_t;

// Volatile params accessed from ISR
typedef struct {
    volatile ir_rx_state_t state;
    volatile uint16_t rawbuf[IR_RX_BUFFER_SIZE];
    volatile uint16_t rawlen;
    volatile bool overflow;
    volatile uint32_t last_time_us;
    gpio_num_t pin;
} ir_rx_params_t;

static ir_rx_params_t ir_params = {0};
static esp_timer_handle_t ir_timeout_timer = NULL;
static InfraredDecoderContext *ir_decoder = NULL;
static volatile bool ir_rx_initialized = false;
static volatile bool ir_rx_cancel_flag = false;

#ifdef CONFIG_M5STACK_STICKS3
/* The StickS3 receiver is read through the RMT peripheral, as the board
 * documentation requires. The capture is handed to the same raw buffer the
 * GPIO path fills, so decoding is shared. */
#include "driver/rmt_rx.h"

#define IR_RMT_SYMBOLS 256

static rmt_channel_handle_t s_rmt_chan = NULL;
static rmt_symbol_word_t s_rmt_symbols[IR_RMT_SYMBOLS];
static volatile bool s_rmt_armed = false;

static bool IRAM_ATTR ir_rmt_done(rmt_channel_handle_t chan, const rmt_rx_done_event_data_t *data,
                                  void *arg) {
    uint16_t len = 0;
    ir_params.rawbuf[len++] = 1; /* placeholder for the mark start */
    for (size_t i = 0; i < data->num_symbols && len + 2 <= IR_RX_BUFFER_SIZE; i++) {
        rmt_symbol_word_t sym = data->received_symbols[i];
        if (sym.duration0 == 0) break;
        ir_params.rawbuf[len++] = sym.duration0 / IR_RX_TICK_US;
        if (sym.duration1 == 0) break;
        ir_params.rawbuf[len++] = sym.duration1 / IR_RX_TICK_US;
    }
    ir_params.rawlen = len;
    ir_params.state = IR_RX_STATE_STOP;
    s_rmt_armed = false;
    return false;
}

static void ir_rmt_arm(void) {
    if (!s_rmt_chan || s_rmt_armed) return;
    const rmt_receive_config_t cfg = {
        .signal_range_min_ns = 3000,              /* hardware glitch filter */
        .signal_range_max_ns = IR_RX_TIMEOUT_US * 1000, /* idle = end of frame */
    };
    s_rmt_armed = true;
    if (rmt_receive(s_rmt_chan, s_rmt_symbols, sizeof(s_rmt_symbols), &cfg) != ESP_OK) {
        s_rmt_armed = false;
    }
}

static void ir_rmt_close(void) {
    if (!s_rmt_chan) return;
    rmt_disable(s_rmt_chan);
    rmt_del_channel(s_rmt_chan);
    s_rmt_chan = NULL;
    s_rmt_armed = false;
}

static bool ir_rmt_open(gpio_num_t pin) {
    const rmt_rx_channel_config_t chan_cfg = {
        .gpio_num = pin,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 1000000, /* 1 us */
        .mem_block_symbols = 2 * SOC_RMT_MEM_WORDS_PER_CHANNEL,
    };
    if (rmt_new_rx_channel(&chan_cfg, &s_rmt_chan) != ESP_OK) {
        s_rmt_chan = NULL;
        return false;
    }
    const rmt_rx_event_callbacks_t cbs = {.on_recv_done = ir_rmt_done};
    if (rmt_rx_register_event_callbacks(s_rmt_chan, &cbs, NULL) != ESP_OK ||
        rmt_enable(s_rmt_chan) != ESP_OK) {
        rmt_del_channel(s_rmt_chan);
        s_rmt_chan = NULL;
        return false;
    }
    return true;
}

/* With the backlight on, WiFi transmissions disturb the infrared receiver
 * (several false pulses per second), so WiFi is paused while receiving. */
#include "esp_wifi.h"
#include "managers/ap_manager.h"
#include "managers/wifi_manager.h"

static bool s_ap_paused = false;
static bool s_wifi_paused = false;

static void ir_wifi_pause(void) {
    int8_t power;
    bool ap_running = false;
    if (s_ap_paused || s_wifi_paused) return;
    if (esp_wifi_get_max_tx_power(&power) != ESP_OK) return; /* WiFi not started */
    wifi_manager_set_reconnect_hold(true);
    ap_manager_get_status(&ap_running, NULL, NULL);
    if (ap_running) {
        ap_manager_stop_services();
        s_ap_paused = true;
    } else if (esp_wifi_stop() == ESP_OK) {
        s_wifi_paused = true;
    } else {
        wifi_manager_set_reconnect_hold(false);
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(300)); /* the receiver settles after WiFi stops */
}

static void ir_wifi_resume(void) {
    esp_err_t err = ESP_OK;
    if (!s_ap_paused && !s_wifi_paused) return;
    if (s_ap_paused) err = ap_manager_start_services();
    else if (s_wifi_paused) err = esp_wifi_start();
    if (err != ESP_OK) ESP_LOGW(TAG, "WiFi not restored: %s", esp_err_to_name(err));
    s_ap_paused = false;
    s_wifi_paused = false;
    wifi_manager_set_reconnect_hold(false);
}
#endif

// ISR for timeout - signal end of IR capture
static void IRAM_ATTR ir_timeout_callback(void *arg) {
    if (ir_params.rawlen > 0) {
        ir_params.state = IR_RX_STATE_STOP;
    }
}

#ifndef CONFIG_M5STACK_STICKS3
// GPIO interrupt handler - captures edge timings
static void IRAM_ATTR ir_gpio_isr_handler(void *arg) {
    uint32_t now_us = (uint32_t)esp_timer_get_time();

    // Stop the timeout timer - we'll restart it at the end
    if (ir_timeout_timer) {
        esp_timer_stop(ir_timeout_timer);
    }

    uint16_t rawlen = ir_params.rawlen;

    // Check for buffer overflow
    if (rawlen >= IR_RX_BUFFER_SIZE) {
        ir_params.overflow = true;
        ir_params.state = IR_RX_STATE_STOP;
        return;
    }

    // Don't capture if we're stopped
    if (ir_params.state == IR_RX_STATE_STOP) {
        return;
    }

    // First edge - start of signal
    if (ir_params.state == IR_RX_STATE_IDLE) {
        ir_params.state = IR_RX_STATE_MARK;
        ir_params.rawbuf[rawlen] = 1;  // Mark start
        ir_params.rawlen++;
    } else {
        // Calculate time since last edge in ticks (2us per tick)
        uint32_t delta_us;
        if (now_us >= ir_params.last_time_us) {
            delta_us = now_us - ir_params.last_time_us;
        } else {
            // Handle timer wrap-around
            delta_us = (UINT32_MAX - ir_params.last_time_us) + now_us + 1;
        }

        uint16_t ticks = (uint16_t)(delta_us / IR_RX_TICK_US);
        if (ticks > 0 && rawlen < IR_RX_BUFFER_SIZE) {
            ir_params.rawbuf[rawlen] = ticks;
            ir_params.rawlen++;
        }
    }

    ir_params.last_time_us = now_us;

    // Restart timeout timer
    if (ir_timeout_timer) {
        esp_timer_start_once(ir_timeout_timer, IR_RX_TIMEOUT_US);
    }
}
#endif

bool infrared_manager_rx_init(void) {
    if (ir_rx_initialized) {
        ESP_LOGI(TAG, "IR RX already initialized");
        return true;
    }

    // Resolve the effective RX pin (settings override or compiled default) once
    // so config, ISR registration and logging always agree.
    gpio_num_t rx_pin = infrared_get_rx_pin();

#ifdef CONFIG_BUILD_CONFIG_TEMPLATE
    if (strcmp(CONFIG_BUILD_CONFIG_TEMPLATE, "poltergeist") == 0) {
        gpio_reset_pin(INFRARED_POLTERGEIST_SELECT_PIN);
        gpio_set_direction(INFRARED_POLTERGEIST_SELECT_PIN, GPIO_MODE_OUTPUT);
        gpio_set_level(INFRARED_POLTERGEIST_SELECT_PIN, 0);
        ESP_LOGI(TAG, "IO%d configured for poltergeist template", INFRARED_POLTERGEIST_SELECT_PIN);
    }
#endif

    // Configure GPIO for IR RX pin
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << rx_pin),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE  // Trigger on both edges
    };
#ifdef CONFIG_M5STACK_STICKS3
    io_conf.intr_type = GPIO_INTR_DISABLE; /* captured by RMT */
#endif

    if (gpio_config(&io_conf) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to configure GPIO %d", rx_pin);
        return false;
    }

    // Create timeout timer
    esp_timer_create_args_t timer_args = {
        .callback = ir_timeout_callback,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ir_rx_timeout"
    };

    if (esp_timer_create(&timer_args, &ir_timeout_timer) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create timeout timer");
        return false;
    }

    // Initialize decoder
    ir_decoder = infrared_decoder_alloc();
    if (!ir_decoder) {
        ESP_LOGE(TAG, "Failed to allocate IR decoder");
        esp_timer_delete(ir_timeout_timer);
        ir_timeout_timer = NULL;
        return false;
    }

    // Initialize state
    memset((void *)&ir_params, 0, sizeof(ir_params));
    ir_params.pin = rx_pin;
    ir_params.state = IR_RX_STATE_IDLE;

#ifdef CONFIG_M5STACK_STICKS3
    if (!ir_rmt_open(rx_pin)) {
        ESP_LOGE(TAG, "Failed to open the RMT receive channel");
        infrared_decoder_free(ir_decoder);
        ir_decoder = NULL;
        esp_timer_delete(ir_timeout_timer);
        ir_timeout_timer = NULL;
        return false;
    }
    /* The receiver output reaches the pin through a resistor divider: without
     * the internal pull-up the idle level is below the input threshold. */
    gpio_set_pull_mode(rx_pin, GPIO_PULLUP_ONLY);
#else
    // Install ISR service (only if not already installed)
    esp_err_t isr_ret = gpio_install_isr_service(0);
    if (isr_ret != ESP_OK && isr_ret != ESP_ERR_INVALID_STATE) {
        // Only fail if it's an error other than "already installed"
        ESP_LOGE(TAG, "Failed to install GPIO ISR service: %d", isr_ret);
        infrared_decoder_free(ir_decoder);
        ir_decoder = NULL;
        esp_timer_delete(ir_timeout_timer);
        ir_timeout_timer = NULL;
        return false;
    }

    // Add handler for this specific pin
    if (gpio_isr_handler_add(rx_pin, ir_gpio_isr_handler, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add GPIO ISR handler");
        infrared_decoder_free(ir_decoder);
        ir_decoder = NULL;
        esp_timer_delete(ir_timeout_timer);
        ir_timeout_timer = NULL;
        return false;
    }

#endif

#ifdef CONFIG_M5STACK_STICKS3
    ir_wifi_pause();
#endif

    ir_rx_initialized = true;
    ir_rx_cancel_flag = false;

#ifdef CONFIG_M5STACK_STICKS3
    ESP_LOGI(TAG, "IR RX initialized on GPIO %d (RMT)", rx_pin);
#else
    ESP_LOGI(TAG, "IR RX initialized on GPIO %d (GPIO interrupt mode)", rx_pin);
#endif
    return true;
}

void infrared_manager_rx_deinit(void) {
    if (!ir_rx_initialized) return;

#ifdef CONFIG_M5STACK_STICKS3
    ir_rmt_close();
#else
    // Remove ISR handler
    gpio_isr_handler_remove(ir_params.pin);
#endif

    // Delete timer
    if (ir_timeout_timer) {
        esp_timer_stop(ir_timeout_timer);
        esp_timer_delete(ir_timeout_timer);
        ir_timeout_timer = NULL;
    }

    // Free decoder
    if (ir_decoder) {
        infrared_decoder_free(ir_decoder);
        ir_decoder = NULL;
    }

    ir_rx_initialized = false;
    ir_rx_cancel_flag = false;

#ifdef CONFIG_M5STACK_STICKS3
    ir_wifi_resume();
#endif

    ESP_LOGI(TAG, "IR RX deinitialized");
}

void infrared_manager_rx_cancel(void) {
    ir_rx_cancel_flag = true;
}

bool infrared_manager_rx_is_initialized(void) {
    return ir_rx_initialized;
}

void infrared_manager_rx_suspend(void) {
    if (ir_rx_initialized) {
#ifdef CONFIG_M5STACK_STICKS3
        rmt_disable(s_rmt_chan); /* aborts the pending receive */
        s_rmt_armed = false;
#else
        gpio_intr_disable(ir_params.pin);
#endif
        if (ir_timeout_timer) {
            esp_timer_stop(ir_timeout_timer);
        }
    }
}

void infrared_manager_rx_resume(void) {
    if (ir_rx_initialized) {
        // Reset state
        ir_params.state = IR_RX_STATE_IDLE;
        ir_params.rawlen = 0;
        ir_params.overflow = false;

#ifdef CONFIG_M5STACK_STICKS3
        rmt_enable(s_rmt_chan);
#else
        gpio_intr_enable(ir_params.pin);
#endif
    }
}

// Convert raw buffer to timings in microseconds
static void convert_raw_to_timings(uint32_t *timings, size_t *count, const volatile uint16_t *rawbuf, uint16_t rawlen) {
    *count = 0;
    for (uint16_t i = 1; i < rawlen && i < IR_RX_BUFFER_SIZE; i++) {  // Skip first entry (mark start)
        if (*count >= IR_RX_MAX_SYMBOLS * 2) break;
        timings[*count] = rawbuf[i] * IR_RX_TICK_US;  // Convert ticks to microseconds
        (*count)++;
    }
}

#ifdef CONFIG_M5STACK_STICKS3
#define IR_FIX_GAP_US 250       /* shorter pauses are dropouts inside a mark */
#define IR_FIX_MIN_MARK_US 250  /* shorter first marks are noise */
#define IR_FIX_MAX_MARK_US 10000 /* no remote sends longer marks */
#define IR_FIX_MIN_TIMINGS 11

static bool ir_fix_between(uint32_t v, uint32_t lo, uint32_t hi) { return v >= lo && v <= hi; }

/* The StickS3 receiver drops out for a moment inside a mark and ends marks
 * early, but the start-to-start period of each bit stays exact. Join the split
 * marks; if the frame is NEC or Samsung32 (32 pulse-distance bits) rebuild it
 * from the periods with nominal timings. The decoder still verifies the
 * complement bytes. Returns false for noise. */
static bool ir_sticks3_repair(uint32_t *t, size_t *count) {
    size_t n = *count;

    /* Header: 4.5 ms pause preceded by a 4.5 or 9 ms mark, possibly split. */
    for (size_t sp = 1; sp < n && sp < 12; sp += 2) {
        if (!ir_fix_between(t[sp], 4100, 4900)) continue;
        uint32_t sum = 0, header = 0;
        for (size_t i = sp; i-- > 0;) {
            sum += t[i];
            if (i % 2) continue; /* a mark must come first */
            if (ir_fix_between(sum, 4100, 4900)) header = 4500;
            else if (ir_fix_between(sum, 8400, 9600)) header = 9000;
        }
        if (!header) continue;

        uint32_t bits = 0;
        size_t got = 0, i = sp + 1;
        while (got < 32 && i + 1 < n) {
            uint32_t period = t[i] + t[i + 1];
            while (t[i + 1] < IR_FIX_GAP_US && i + 3 < n) {
                i += 2;
                period += t[i] + t[i + 1];
            }
            if (ir_fix_between(period, 1700, 2700)) bits |= 1UL << got;
            else if (!ir_fix_between(period, 800, 1500)) break;
            got++;
            i += 2;
        }
        if (got < 32 || i >= n) continue; /* the stop mark must follow */

        size_t w = 0;
        t[w++] = header;
        t[w++] = 4500;
        for (size_t b = 0; b < 32; b++) {
            t[w++] = 560;
            t[w++] = (bits >> b) & 1 ? 1690 : 560;
        }
        t[w++] = 560;
        *count = w;
        return true;
    }

    /* Any other signal: only join the split marks. */
    size_t w = 0;
    for (size_t i = 0; i < n; i++) {
        if (i % 2 == 0 && w > 1 && t[w - 1] < IR_FIX_GAP_US) {
            w--; /* drop the short pause */
            t[w - 1] += t[w] + t[i];
        } else {
            t[w++] = t[i];
        }
    }
    *count = w;
    for (size_t i = 0; i < w; i += 2) {
        if (t[i] > IR_FIX_MAX_MARK_US) return false;
    }
    return w >= IR_FIX_MIN_TIMINGS && t[0] >= IR_FIX_MIN_MARK_US;
}
#endif

bool infrared_manager_rx_receive(infrared_signal_t *signal, int timeout_ms) {
    if (!ir_rx_initialized || !signal) {
        ESP_LOGE(TAG, "IR RX not initialized or invalid signal pointer");
        return false;
    }

    int64_t deadline_us = -1;
    if (timeout_ms >= 0) {
        deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    }

    // Reset state to start receiving
    ir_params.state = IR_RX_STATE_IDLE;
    ir_params.rawlen = 0;
    ir_params.overflow = false;

    if (ir_decoder) {
        infrared_decoder_reset(ir_decoder);
    }

    ESP_LOGI(TAG, "Waiting for IR signal (timeout: %d ms)...", timeout_ms);

    while (true) {
        // Check for cancel
        if (ir_rx_cancel_flag) {
            ir_rx_cancel_flag = false;
            ESP_LOGI(TAG, "IR RX cancelled");
            return false;
        }

        // Check timeout
        if (deadline_us >= 0) {
            int64_t now_us = esp_timer_get_time();
            if (now_us >= deadline_us) {
                ESP_LOGW(TAG, "IR RX timeout");
                return false;
            }
        }

        // Check if we have a complete signal
        if (ir_params.state == IR_RX_STATE_STOP && ir_params.rawlen > 0) {
            ESP_LOGI(TAG, "IR signal captured: %d raw entries", ir_params.rawlen);

            if (ir_params.overflow) {
                ESP_LOGW(TAG, "Buffer overflow - signal may be truncated");
            }

            // Copy raw buffer to local (ISR could overwrite)
            uint16_t local_rawbuf[IR_RX_BUFFER_SIZE];
            uint16_t local_rawlen = ir_params.rawlen;
            memcpy(local_rawbuf, (void *)ir_params.rawbuf, local_rawlen * sizeof(uint16_t));

            // Reset for next signal
            ir_params.state = IR_RX_STATE_IDLE;
            ir_params.rawlen = 0;
            ir_params.overflow = false;

            // Validate signal has minimum entries
            if (local_rawlen < 6) {
                ESP_LOGW(TAG, "Signal too short (%d entries), ignoring", local_rawlen);
                continue;  // Keep listening
            }

            // Convert to timings
            uint32_t timings[IR_RX_MAX_SYMBOLS * 2];
            size_t timing_count = 0;
            convert_raw_to_timings(timings, &timing_count, local_rawbuf, local_rawlen);

            ESP_LOGI(TAG, "Converted to %zu timing values", timing_count);

#ifdef CONFIG_M5STACK_STICKS3
            if (!ir_sticks3_repair(timings, &timing_count)) {
                ESP_LOGD(TAG, "Noise ignored (%zu timings)", timing_count);
                continue; // Keep listening
            }
#endif

            // Try to decode using protocol decoder
            if (ir_decoder) {
                infrared_decoder_reset(ir_decoder);
                InfraredDecodedMessage *decoded = NULL;

                // Feed timings to decoder (alternating mark/space)
                bool current_level = true;  // Start with mark (IR receivers are inverted)
                for (size_t i = 0; i < timing_count; i++) {
                    InfraredDecodedMessage *res = infrared_decoder_decode(ir_decoder, current_level, timings[i]);
                    if (res) {
                        decoded = res;
                        break;
                    }
                    current_level = !current_level;
                }

                // Finalize decoding
                if (!decoded) {
                    InfraredDecodedMessage *res = infrared_decoder_decode(ir_decoder, false, 0);
                    if (res) {
                        decoded = res;
                    }
                }

                // If decoded successfully, return parsed signal
                if (decoded) {
                    memset(signal, 0, sizeof(*signal));
                    signal->is_raw = false;

                    const char *proto_name = infrared_protocol_to_string(decoded->protocol);
                    strncpy(signal->payload.message.protocol,
                            proto_name ? proto_name : "Unknown",
                            sizeof(signal->payload.message.protocol) - 1);
                    signal->payload.message.address = decoded->address;
                    signal->payload.message.command = decoded->command;
                    snprintf(signal->name, sizeof(signal->name), "Learned_%.20s",
                             signal->payload.message.protocol);

                    ESP_LOGI(TAG, "Decoded: %s addr=0x%lx cmd=0x%lx",
                             signal->payload.message.protocol,
                             (unsigned long)signal->payload.message.address,
                             (unsigned long)signal->payload.message.command);

                    return true;
                }
            }

            // Fallback: store as raw signal
            ESP_LOGI(TAG, "Storing as raw signal");
            memset(signal, 0, sizeof(*signal));
            signal->is_raw = true;
            signal->payload.raw.frequency = 38000;
            signal->payload.raw.duty_cycle = 0.33f;
            signal->payload.raw.timings_size = timing_count;
            signal->payload.raw.timings = malloc(timing_count * sizeof(uint32_t));

            if (!signal->payload.raw.timings) {
                ESP_LOGE(TAG, "Failed to allocate memory for raw timings");
                return false;
            }

            memcpy(signal->payload.raw.timings, timings, timing_count * sizeof(uint32_t));
            snprintf(signal->name, sizeof(signal->name), "Raw_IR");

            ESP_LOGI(TAG, "Raw signal stored: %zu timings", timing_count);
            return true;
        }

#ifdef CONFIG_M5STACK_STICKS3
        if (ir_params.state != IR_RX_STATE_STOP) ir_rmt_arm();
#endif

        // Wait a bit before checking again
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    return false;
}

// Stubs for compatibility (no longer needed with GPIO approach)
rmt_channel_handle_t infrared_manager_get_rx_channel(void) {
    return NULL;
}

QueueHandle_t infrared_manager_get_rx_queue(void) {
    return NULL;
}

#else  // !CONFIG_HAS_INFRARED_RX

bool infrared_manager_rx_init(void) { return false; }
void infrared_manager_rx_deinit(void) {}
bool infrared_manager_rx_receive(infrared_signal_t *signal, int timeout_ms) { return false; }
void infrared_manager_rx_cancel(void) {}
bool infrared_manager_rx_is_initialized(void) { return false; }
void infrared_manager_rx_suspend(void) {}
void infrared_manager_rx_resume(void) {}
rmt_channel_handle_t infrared_manager_get_rx_channel(void) { return NULL; }
QueueHandle_t infrared_manager_get_rx_queue(void) { return NULL; }

#endif  // CONFIG_HAS_INFRARED_RX
