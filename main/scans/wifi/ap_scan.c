/**
 * @file ap_scan.c
 * @brief WiFi Access Point scanning implementation
 * 
 * This module handles standard WiFi AP scanning operations including:
 * - Starting and stopping AP scans
 * - Managing scan results storage
 * - Selecting APs for further operations
 * - Printing scan results with vendor OUI lookup
 */

#include "scans/wifi/ap_scan.h"
#include "core/callbacks.h"
#include "scans/wifi/wifi_channels.h"
#include "scans/wifi/hop_profile.h"
#include "core/scan_saver.h"
#include "core/ouis.h"
#include "core/glog.h"
#include "core/utils.h"
#include "managers/ap_manager.h"
#include "managers/ghostchi_manager.h"
#include "managers/rgb_manager.h"
#include "managers/settings_manager.h"
#include "managers/status_display_manager.h"
#include "managers/views/terminal_screen.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/network_constants.h"

// Module tag for logging
static const char *TAG = "APScan";

void wifi_manager_configure_sta_from_settings_auto(void);
void wifi_manager_set_reconnect_hold(bool hold);

static void restore_wifi_after_scan(void) {
    (void)ap_manager_restore_after_attack("ap scan stop");
    wifi_manager_configure_sta_from_settings_auto();
    wifi_manager_set_reconnect_hold(false);
}

static void apply_country_for_scan(void) {
    static const char *tbl[] = {"US", "GB", "JP", "AU", "CN", "01"};
    uint8_t idx = settings_get_wifi_country(&G_Settings);
    if (idx >= sizeof(tbl) / sizeof(tbl[0])) idx = 5;
    esp_err_t err = esp_wifi_set_country_code(tbl[idx], true);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Country re-applied: %s", tbl[idx]);
    } else {
        ESP_LOGW(TAG, "Country re-apply failed: %s", esp_err_to_name(err));
    }
}

// Scan result storage (exported for legacy compatibility)
wifi_ap_record_t *scanned_aps = NULL;
uint16_t ap_count = 0;

// Selection storage (module-local)
static wifi_ap_record_t selected_ap;
static wifi_ap_record_t *selected_aps = NULL;
static int selected_ap_count = 0;
static bool blocking_scan_in_progress = false;
static bool async_scan_in_progress = false;
static int64_t async_scan_start_time = 0;
static bool scan_results_truncated = false;
// Set when an async scan already ran per-profile-channel scans and published
// merged results, so finish_async skips the driver harvest.
static bool async_profile_results_ready = false;

/* Per-profile-channel scan work, handed to a dedicated task by
 * ap_scan_start_async(). Running the per-channel sweep inline blocked the
 * caller's task for the whole plan: from the UI that is the LVGL task, so the
 * "Scanning APs" overlay never got a frame painted, queued taps were lost to a
 * full input queue, and the stale presses then cancelled the follow-up station
 * scan. The blocking ap_scan_start() CLI path is intentionally unchanged. */
static uint8_t s_profile_scan_channels[WIFI_CHANNELS_MAX];
static size_t s_profile_scan_count = 0;
static volatile bool async_profile_scan_running = false;
/* Set by ap_scan_cancel_async() while the worker still owns the radio. The
 * worker checks it before publishing, so a cancelled sweep cannot leave
 * async_profile_results_ready set for the next scan to consume. */
static volatile bool s_profile_scan_cancelled = false;

// External dependencies
extern RGBManager_t rgb_manager;
extern TaskHandle_t rgb_effect_task_handle;

// Forward declarations
static void sanitize_ssid_and_check_hidden(const uint8_t* input_ssid, char* output_buffer, size_t buffer_size);
static void print_ap_entry_formatted(uint16_t idx, const wifi_ap_record_t *rec, bool include_security);

// ============================================================================
// Helper Functions
// ============================================================================

/**
 * @brief Sanitize SSID string and handle hidden networks
 * 
 * @param input_ssid Raw SSID bytes from WiFi record
 * @param output_buffer Buffer to store sanitized SSID string
 * @param buffer_size Size of output buffer
 */
static void sanitize_ssid_and_check_hidden(const uint8_t* input_ssid, char* output_buffer, size_t buffer_size) {
    char temp_ssid[33];
    memcpy(temp_ssid, input_ssid, 32);
    temp_ssid[32] = '\0';

    if (strlen(temp_ssid) == 0) {
        snprintf(output_buffer, buffer_size, "(Hidden)");
    } else {
        int len = strlen(temp_ssid);
        int out_idx = 0;
        for (int k = 0; k < len && out_idx < buffer_size - 1; k++) {
            char c = temp_ssid[k];
            output_buffer[out_idx++] = (c >= 32 && c <= 126) ? c : '.';
        }
        output_buffer[out_idx] = '\0';
    }
}

/**
 * @brief Print a single AP entry in formatted style
 * 
 * @param idx Index number to display
 * @param rec WiFi AP record to print
 * @param include_security Whether to include security details
 */
static void print_ap_entry_formatted(uint16_t idx, const wifi_ap_record_t *rec, bool include_security) {
    char sanitized_ssid[33];
    sanitize_ssid_and_check_hidden(rec->ssid, sanitized_ssid, sizeof(sanitized_ssid));

    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             rec->bssid[0], rec->bssid[1], rec->bssid[2],
             rec->bssid[3], rec->bssid[4], rec->bssid[5]);

    char vendor[64] = {0};
    bool has_vendor = ouis_lookup_vendor(mac_str, vendor, sizeof(vendor));

    glog("[%u] SSID: %s,\n"
         "     BSSID: %s,\n"
         "     RSSI: %d,\n"
         "     Channel: %d,\n",
         idx, sanitized_ssid, mac_str,
         rec->rssi, rec->primary);

#if defined(CONFIG_IDF_TARGET_ESP32C5) || defined(CONFIG_IDF_TARGET_ESP32C6)
    if (include_security) {
        int ch = rec->primary;
        const char *band_str = wifi_channels_get_band_name(ch);
        glog("     Band: %s,\n", band_str);

        const char *auth_str = "Unknown";
        const char *pmf_str = NULL;

        switch (rec->authmode) {
            case WIFI_AUTH_OPEN:
                auth_str = "Open";
                break;
            case WIFI_AUTH_WEP:
                auth_str = "WEP";
                break;
            case WIFI_AUTH_WPA_PSK:
                auth_str = "WPA";
                break;
            case WIFI_AUTH_WPA2_PSK:
                auth_str = "WPA2";
                break;
            case WIFI_AUTH_WPA_WPA2_PSK:
                auth_str = "WPA/WPA2";
                break;
            case WIFI_AUTH_WPA2_ENTERPRISE:
                auth_str = "WPA2-Enterprise";
                break;
            case WIFI_AUTH_WPA3_PSK:
                auth_str = "WPA3";
                pmf_str = "Required";
                break;
            case WIFI_AUTH_WPA2_WPA3_PSK:
                auth_str = "WPA2/WPA3";
                pmf_str = "Required (WPA3)";
                break;
            case WIFI_AUTH_WAPI_PSK:
                auth_str = "WAPI";
                break;
            case WIFI_AUTH_WPA3_ENTERPRISE:
                auth_str = "WPA3-Enterprise";
                pmf_str = "Required";
                break;
            default:
                auth_str = "Unknown";
                break;
        }

        if (pmf_str) {
            glog("     Security: %s\n     PMF: %s\n", auth_str, pmf_str);
        } else {
            glog("     Security: %s\n", auth_str);
        }
    }
#else
    (void)include_security;
#endif

    if (has_vendor) {
        glog("     Vendor: %s\n", vendor);
    }
}

// ============================================================================
// Scan Operations
// ============================================================================

esp_err_t ap_scan_scan_channels(const uint8_t *channels, size_t count) {
    if (channels == NULL || count == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    wifi_ap_record_t *acc = calloc(AP_SCAN_MAX_RESULTS, sizeof(wifi_ap_record_t));
    if (acc == NULL) {
        return ESP_ERR_NO_MEM;
    }
    uint16_t acc_count = 0;
    uint16_t total_seen = 0;

    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
#ifdef CONFIG_IDF_TARGET_ESP32C5
        .scan_time = {.active.min = 250, .active.max = 300, .passive = 300}
#else
        .scan_time = {.active.min = 450, .active.max = 500, .passive = 500}
#endif
    };

    for (size_t i = 0; i < count; i++) {
        scan_config.channel = channels[i];
        scan_config.scan_type = wifi_channels_requires_passive_scan(channels[i])
            ? WIFI_SCAN_TYPE_PASSIVE
            : WIFI_SCAN_TYPE_ACTIVE;
        esp_err_t err = esp_wifi_scan_start(&scan_config, true);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Channel %u scan failed: %s",
                     (unsigned)channels[i], esp_err_to_name(err));
            continue;
        }

        uint16_t num = 0;
        if (esp_wifi_scan_get_ap_num(&num) != ESP_OK || num == 0) {
            continue;
        }
        total_seen += num;

        wifi_ap_record_t *recs = calloc(num, sizeof(wifi_ap_record_t));
        if (recs == NULL) {
            esp_wifi_clear_ap_list();
            continue;
        }
        uint16_t got = num;
        if (esp_wifi_scan_get_ap_records(&got, recs) == ESP_OK) {
            for (uint16_t r = 0; r < got; r++) {
                if (acc_count >= AP_SCAN_MAX_RESULTS) break;
                bool dup = false;
                for (uint16_t j = 0; j < acc_count; j++) {
                    if (memcmp(acc[j].bssid, recs[r].bssid, 6) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    acc[acc_count++] = recs[r];
                }
            }
        }
        free(recs);
    }

    if (total_seen > acc_count) {
        scan_results_truncated = true;
    }

    if (acc_count > 0) {
        if (scanned_aps != NULL) {
            free(scanned_aps);
            scanned_aps = NULL;
        }
        if (selected_aps != NULL) {
            free(selected_aps);
            selected_aps = NULL;
            selected_ap_count = 0;
        }
        scanned_aps = acc;
        ap_count = acc_count;
    } else {
        free(acc);
        ap_count = 0;
    }

    return ESP_OK;
}

/* Worker for the async per-profile-channel sweep. ap_scan_scan_channels()
 * publishes the merged results itself (scanned_aps / ap_count), so this only
 * has to signal completion. The running flag is cleared last: ap_scan_check_done()
 * polls it and must not report done before those writes are visible. */
static void ap_scan_profile_task(void *arg) {
    (void)arg;
    esp_err_t perr = ap_scan_scan_channels(s_profile_scan_channels,
                                           s_profile_scan_count);
    if (s_profile_scan_cancelled) {
        /* Drop the merged results: the caller already abandoned this scan, and
         * publishing now would make the next scan's finish_async take the
         * profile branch with someone else's data. */
        ESP_LOGW(TAG, "Profile scan discarded (cancelled): %s",
                 esp_err_to_name(perr));
        async_profile_results_ready = false;
        if (scanned_aps != NULL) {
            free(scanned_aps);
            scanned_aps = NULL;
        }
        ap_count = 0;
    } else {
        async_profile_results_ready = (perr == ESP_OK);
        ESP_LOGI(TAG, "Profile scan task finished: %s, %u APs",
                 esp_err_to_name(perr), (unsigned)ap_count);
    }
    async_profile_scan_running = false;
    vTaskDelete(NULL);
}

void ap_scan_start(void) {
    if (wardriving_is_running()) {
        ESP_LOGW(TAG, "Stop wardriving before starting a general AP scan");
        return;
    }
    if (async_scan_in_progress || blocking_scan_in_progress) {
        ESP_LOGW(TAG, "Cannot start blocking scan while another AP scan is active");
        return;
    }

    blocking_scan_in_progress = true;
    wifi_manager_set_reconnect_hold(true);
    scan_results_truncated = false;
    log_heap_status(TAG, "scan_start_pre");
    status_display_show_status("WiFi Scanning...");

    // Free any previous selections or scan buffers before starting a fresh scan
    if (selected_aps != NULL) {
        free(selected_aps);
        selected_aps = NULL;
        selected_ap_count = 0;
    }
    if (scanned_aps != NULL) {
        free(scanned_aps);
        scanned_aps = NULL;
        ap_count = 0;
    }

    ap_manager_stop_services();

    wifi_mode_t current_mode;
    esp_err_t err = esp_wifi_get_mode(&current_mode);
    if (err == ESP_ERR_WIFI_NOT_INIT) {
        ESP_LOGW(TAG, "Wi-Fi not initialized, reinitializing driver...");
        err = ap_manager_ensure_wifi_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to reinit Wi-Fi: %s", esp_err_to_name(err));
            TERMINAL_VIEW_ADD_TEXT("WiFi init failed: %s\n", esp_err_to_name(err));
            blocking_scan_in_progress = false;
            goto cleanup;
        }
        apply_country_for_scan();
    }

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set STA mode: %s", esp_err_to_name(err));
        TERMINAL_VIEW_ADD_TEXT("WiFi mode set failed: %s\n", esp_err_to_name(err));
        blocking_scan_in_progress = false;
        goto cleanup;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Wi-Fi: %s", esp_err_to_name(err));
        TERMINAL_VIEW_ADD_TEXT("WiFi start failed: %s\n", esp_err_to_name(err));
        blocking_scan_in_progress = false;
        goto cleanup;
    }

    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
#ifdef CONFIG_IDF_TARGET_ESP32C5
        // Target ~5s total sweep on C5
        .scan_time = {.active.min = 250, .active.max = 300, .passive = 300}
#else
        .scan_time = {.active.min = 450, .active.max = 500, .passive = 500}
#endif
    };

    rgb_manager_set_color(&rgb_manager, -1, 50, 255, 50, false);

    // User hop profile: scan each profile channel and merge results instead
    // of the driver's all-country-channel sweep.
    uint8_t profile_channels[WIFI_CHANNELS_MAX];
    size_t profile_count = 0;
    hop_profile_resolve_monitor(profile_channels, WIFI_CHANNELS_MAX, &profile_count);
    if (profile_count > 0) {
        printf("WiFi Scan started (%u channels)\n", (unsigned)profile_count);
        TERMINAL_VIEW_ADD_TEXT("WiFi Scan started\n");
        err = ap_scan_scan_channels(profile_channels, profile_count);
        if (err != ESP_OK) {
            printf("WiFi scan failed to start: %s", esp_err_to_name(err));
            TERMINAL_VIEW_ADD_TEXT("WiFi scan failed to start\n");
            log_heap_status(TAG, "scan_start_failed");
            blocking_scan_in_progress = false;
            goto cleanup;
        }
        printf("Found %u access points\n", ap_count);
        TERMINAL_VIEW_ADD_TEXT("Found %u access points\n", ap_count);
        blocking_scan_in_progress = false;
        log_heap_status(TAG, "scan_start_post");
        esp_wifi_stop();
        goto cleanup;
    }

    printf("WiFi Scan started\n");
#ifdef CONFIG_IDF_TARGET_ESP32C5
    printf("Please wait ~5 Seconds...\n");
    TERMINAL_VIEW_ADD_TEXT("Please wait ~5 Seconds...\n");
#else
    printf("Please wait 5 Seconds...\n");
    TERMINAL_VIEW_ADD_TEXT("Please wait 5 Seconds...\n");
#endif

    err = esp_wifi_scan_start(&scan_config, true);

    if (err != ESP_OK) {
        printf("WiFi scan failed to start: %s", esp_err_to_name(err));
        TERMINAL_VIEW_ADD_TEXT("WiFi scan failed to start\n");
        log_heap_status(TAG, "scan_start_failed");
        blocking_scan_in_progress = false;
        goto cleanup;
    }

    ap_scan_stop();
    blocking_scan_in_progress = false;
    log_heap_status(TAG, "scan_start_post");
    esp_wifi_stop();

cleanup:
    restore_wifi_after_scan();
    if (err == ESP_OK) {
        // Restore saved static color if no RGB effect is running
        if (rgb_effect_task_handle == NULL) {
            RGBMode mode = settings_get_rgb_mode(&G_Settings);
            if (mode != RGB_MODE_RAINBOW && mode != RGB_MODE_STEALTH &&
                mode != RGB_MODE_KNIGHT_RIDER && mode != RGB_MODE_NORMAL) {
                rgb_manager_apply_static_from_settings();
            }
        }
    }
}

#ifdef CONFIG_IDF_TARGET_ESP32C5
#define MIN_SCAN_TIME_MS 6000
#else
#define MIN_SCAN_TIME_MS 5000
#endif

esp_err_t ap_scan_start_async(void) {
    if (wardriving_is_running()) return ESP_ERR_INVALID_STATE;
    if (async_scan_in_progress || blocking_scan_in_progress) {
        ESP_LOGW(TAG, "Cannot start async scan while another AP scan is active");
        return ESP_ERR_INVALID_STATE;
    }

    async_scan_in_progress = true;
    wifi_manager_set_reconnect_hold(true);
    scan_results_truncated = false;
    log_heap_status(TAG, "async_scan_start");
    status_display_show_status("WiFi Scanning...");
    ghostchi_manager_add_xp(3);

    if (selected_aps != NULL) {
        free(selected_aps);
        selected_aps = NULL;
        selected_ap_count = 0;
    }
    if (scanned_aps != NULL) {
        free(scanned_aps);
        scanned_aps = NULL;
        ap_count = 0;
    }

    ap_manager_stop_services();

    wifi_mode_t current_mode;
    esp_err_t err = esp_wifi_get_mode(&current_mode);
    if (err == ESP_ERR_WIFI_NOT_INIT) {
        ESP_LOGW(TAG, "Wi-Fi not initialized, reinitializing driver...");
        err = ap_manager_ensure_wifi_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to reinit Wi-Fi: %s", esp_err_to_name(err));
            TERMINAL_VIEW_ADD_TEXT("WiFi init failed: %s\n", esp_err_to_name(err));
            async_scan_in_progress = false;
            goto cleanup;
        }
        apply_country_for_scan();
    }

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set STA mode: %s", esp_err_to_name(err));
        TERMINAL_VIEW_ADD_TEXT("WiFi mode set failed: %s\n", esp_err_to_name(err));
        async_scan_in_progress = false;
        goto cleanup;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Wi-Fi: %s", esp_err_to_name(err));
        TERMINAL_VIEW_ADD_TEXT("WiFi start failed: %s\n", esp_err_to_name(err));
        async_scan_in_progress = false;
        goto cleanup;
    }

    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
#ifdef CONFIG_IDF_TARGET_ESP32C5
        .scan_time = {.active.min = 250, .active.max = 300, .passive = 300}
#else
        .scan_time = {.active.min = 450, .active.max = 500, .passive = 500}
#endif
    };

    rgb_manager_set_color(&rgb_manager, -1, 50, 255, 50, false);

    // User hop profile: run the per-channel sweep on a worker task and publish
    // merged results, then let the normal async completion flow collect them.
    // This must not run inline: the UI calls this from the LVGL task, and a
    // blocking multi-channel sweep would starve it, so the "Scanning APs"
    // overlay would never paint and queued taps would overflow the input queue.
    size_t profile_count = 0;
    hop_profile_resolve_monitor(s_profile_scan_channels, WIFI_CHANNELS_MAX,
                                &profile_count);
    if (profile_count > 0) {
        s_profile_scan_count = profile_count;
        s_profile_scan_cancelled = false;
        async_profile_results_ready = false;
        async_profile_scan_running = true;
        if (xTaskCreate(ap_scan_profile_task, "ap_profile_scan", 4096, NULL, 5,
                        NULL) != pdPASS) {
            async_profile_scan_running = false;
            ESP_LOGE(TAG, "Failed to spawn profile scan task");
            async_scan_in_progress = false;
            goto cleanup;
        }
        printf("WiFi Scan started (%u channels)\n", (unsigned)profile_count);
        TERMINAL_VIEW_ADD_TEXT("WiFi Scan started\n");
        async_scan_start_time = esp_timer_get_time();
        log_heap_status(TAG, "async_scan_started");
        return ESP_OK;
    }

    printf("WiFi Scan started (async)\n");
#ifdef CONFIG_IDF_TARGET_ESP32C5
    printf("Please wait ~5 Seconds...\n");
    TERMINAL_VIEW_ADD_TEXT("Please wait ~5 Seconds...\n");
#else
    printf("Please wait 5 Seconds...\n");
    TERMINAL_VIEW_ADD_TEXT("Please wait 5 Seconds...\n");
#endif

    err = esp_wifi_scan_start(&scan_config, false);
    if (err == ESP_ERR_WIFI_STATE) {
        ESP_LOGW(TAG, "STA busy, forcing disconnect before scan retry");
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(250));
        err = esp_wifi_scan_start(&scan_config, false);
    }
    if (err != ESP_OK) {
        printf("WiFi scan failed to start: %s", esp_err_to_name(err));
        TERMINAL_VIEW_ADD_TEXT("WiFi scan failed to start\n");
        log_heap_status(TAG, "async_scan_start_failed");
        async_scan_in_progress = false;
        goto cleanup;
    }

    async_scan_start_time = esp_timer_get_time();
    log_heap_status(TAG, "async_scan_started");
    return ESP_OK;

cleanup:
    if (!async_scan_in_progress) {
        restore_wifi_after_scan();
    }
    return err;
}

bool ap_scan_is_running(void) {
    return async_scan_in_progress || blocking_scan_in_progress;
}

bool ap_scan_check_done(void) {
    if (blocking_scan_in_progress) {
        return false;
    }

    if (!async_scan_in_progress) {
        return true;
    }

    // A profile scan runs on a worker task, so wait for it even though the
    // results are already merged the moment it exits.
    if (async_profile_scan_running) {
        return false;
    }

    if (async_profile_results_ready) {
        async_scan_in_progress = false;
        return true;
    }

    int64_t elapsed_ms = (esp_timer_get_time() - async_scan_start_time) / 1000;
    if (elapsed_ms < MIN_SCAN_TIME_MS) {
        ESP_LOGD(TAG, "Scan in progress: %lld ms elapsed, min %d ms", elapsed_ms, MIN_SCAN_TIME_MS);
        return false;
    }
    
    uint16_t num = 0;
    esp_err_t err = esp_wifi_scan_get_ap_num(&num);
    ESP_LOGI(TAG, "Scan check: elapsed=%lldms, err=%s, ap_num=%u", 
             elapsed_ms, esp_err_to_name(err), num);
    
    if (err == ESP_OK) {
        async_scan_in_progress = false;
        return true;
    }
    
    return false;
}

void ap_scan_finish_async(void) {
    async_scan_in_progress = false;

    rgb_manager_set_color(&rgb_manager, -1, 0, 0, 0, false);

    // Profile scans already published merged results; just clean up.
    if (async_profile_results_ready) {
        async_profile_results_ready = false;
        printf("Found %u access points\n", ap_count);
        TERMINAL_VIEW_ADD_TEXT("Found %u access points\n", ap_count);
        if (ap_count == 0) {
            printf("No access points found\n");
        }
        esp_wifi_scan_stop();
        esp_wifi_stop();
        restore_wifi_after_scan();
        if (rgb_effect_task_handle == NULL) {
            RGBMode mode = settings_get_rgb_mode(&G_Settings);
            if (mode != RGB_MODE_RAINBOW && mode != RGB_MODE_STEALTH &&
                mode != RGB_MODE_KNIGHT_RIDER && mode != RGB_MODE_NORMAL) {
                rgb_manager_apply_static_from_settings();
            }
        }
        log_heap_status(TAG, "async_scan_finished");
        return;
    }

    uint16_t initial_ap_count = 0;
    esp_err_t err = esp_wifi_scan_get_ap_num(&initial_ap_count);
    if (err != ESP_OK) {
        printf("Failed to get AP count: %s\n", esp_err_to_name(err));
        TERMINAL_VIEW_ADD_TEXT("Failed to get AP count: %s\n", esp_err_to_name(err));
        esp_wifi_stop();
        restore_wifi_after_scan();
        return;
    }

    printf("Found %u access points\n", initial_ap_count);
    TERMINAL_VIEW_ADD_TEXT("Found %u access points\n", initial_ap_count);

    if (initial_ap_count > AP_SCAN_MAX_RESULTS) {
        printf("Too many APs (%u). Truncating list to first %d\n", initial_ap_count, AP_SCAN_MAX_RESULTS);
        TERMINAL_VIEW_ADD_TEXT("Showing first %d APs (truncated)\n", AP_SCAN_MAX_RESULTS);
        initial_ap_count = AP_SCAN_MAX_RESULTS;
        scan_results_truncated = true;
    }

    if (initial_ap_count > 0) {
        if (scanned_aps != NULL) {
            free(scanned_aps);
            scanned_aps = NULL;
        }

        if (selected_aps != NULL) {
            free(selected_aps);
            selected_aps = NULL;
            selected_ap_count = 0;
        }

        scanned_aps = calloc(initial_ap_count, sizeof(wifi_ap_record_t));
        if (scanned_aps == NULL) {
            printf("Failed to allocate memory for AP info\n");
            ap_count = 0;
            esp_wifi_stop();
            restore_wifi_after_scan();
            return;
        }

        uint16_t actual_ap_count = initial_ap_count;
        err = esp_wifi_scan_get_ap_records(&actual_ap_count, scanned_aps);
        if (err != ESP_OK) {
            printf("Failed to get AP records: %s\n", esp_err_to_name(err));
            free(scanned_aps);
            scanned_aps = NULL;
            ap_count = 0;
            esp_wifi_stop();
            restore_wifi_after_scan();
            return;
        }

        ap_count = actual_ap_count;
    } else {
        printf("No access points found\n");
        ap_count = 0;
    }

    err = esp_wifi_scan_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGW(TAG, "Scan stop returned: %s", esp_err_to_name(err));
    }
    
    esp_wifi_stop();
    restore_wifi_after_scan();

    if (rgb_effect_task_handle == NULL) {
        RGBMode mode = settings_get_rgb_mode(&G_Settings);
        if (mode != RGB_MODE_RAINBOW && mode != RGB_MODE_STEALTH &&
            mode != RGB_MODE_KNIGHT_RIDER && mode != RGB_MODE_NORMAL) {
            rgb_manager_apply_static_from_settings();
        }
    }
    
    log_heap_status(TAG, "async_scan_finished");
}

void ap_scan_cancel_async(void) {
    if (!async_scan_in_progress) return;

    /* The profile worker owns the radio until it exits; tearing the driver down
     * underneath it would leave it scanning into a stopped stack. Let it finish
     * and discard the result instead - it is bounded by the plan length. */
    if (async_profile_scan_running) {
        ESP_LOGW(TAG, "Cancel during profile scan: worker will drain and discard");
        s_profile_scan_cancelled = true;
        async_profile_results_ready = false;
        async_scan_in_progress = false;
        return;
    }

    s_profile_scan_cancelled = false;
    async_profile_results_ready = false;
    esp_err_t err = esp_wifi_scan_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGW(TAG, "Async scan cancel returned: %s", esp_err_to_name(err));
    }

    async_scan_in_progress = false;
    rgb_manager_set_color(&rgb_manager, -1, 0, 0, 0, false);
    esp_wifi_stop();
    restore_wifi_after_scan();

    if (rgb_effect_task_handle == NULL) {
        RGBMode mode = settings_get_rgb_mode(&G_Settings);
        if (mode != RGB_MODE_RAINBOW && mode != RGB_MODE_STEALTH &&
            mode != RGB_MODE_KNIGHT_RIDER && mode != RGB_MODE_NORMAL) {
            rgb_manager_apply_static_from_settings();
        }
    }

    log_heap_status(TAG, "async_scan_cancelled");
}

void ap_scan_stop(void) {
    esp_err_t err;

    log_heap_status(TAG, "scan_stop_pre");
    err = esp_wifi_scan_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED) {
        printf("Failed to stop WiFi scan: %s\n", esp_err_to_name(err));
        TERMINAL_VIEW_ADD_TEXT("Failed to stop WiFi scan\n");
        return;
    }

    rgb_manager_set_color(&rgb_manager, -1, 0, 0, 0, false);

    uint16_t initial_ap_count = 0;
    err = esp_wifi_scan_get_ap_num(&initial_ap_count);
    if (err != ESP_OK) {
        printf("Failed to get AP count: %s\n", esp_err_to_name(err));
        TERMINAL_VIEW_ADD_TEXT("Failed to get AP count: %s\n", esp_err_to_name(err));
        return;
    }

    printf("Found %u access points\n", initial_ap_count);
    TERMINAL_VIEW_ADD_TEXT("Found %u access points\n", initial_ap_count);

    // Truncate to avoid excessive memory usage
    if (initial_ap_count > AP_SCAN_MAX_RESULTS) {
        printf("Too many APs (%u). Truncating list to first %d\n", initial_ap_count, AP_SCAN_MAX_RESULTS);
        TERMINAL_VIEW_ADD_TEXT("Showing first %d APs (truncated)\n", AP_SCAN_MAX_RESULTS);
        initial_ap_count = AP_SCAN_MAX_RESULTS;
        scan_results_truncated = true;
    }

    if (initial_ap_count > 0) {
        if (scanned_aps != NULL) {
            free(scanned_aps);
            scanned_aps = NULL;
        }

        if (selected_aps != NULL) {
            free(selected_aps);
            selected_aps = NULL;
            selected_ap_count = 0;
        }

        scanned_aps = calloc(initial_ap_count, sizeof(wifi_ap_record_t));
        if (scanned_aps == NULL) {
            printf("Failed to allocate memory for AP info\n");
            ap_count = 0;
            return;
        }

        uint16_t actual_ap_count = initial_ap_count;
        err = esp_wifi_scan_get_ap_records(&actual_ap_count, scanned_aps);
        if (err != ESP_OK) {
            printf("Failed to get AP records: %s\n", esp_err_to_name(err));
            free(scanned_aps);
            scanned_aps = NULL;
            ap_count = 0;
            return;
        }

        ap_count = actual_ap_count;
    } else {
        printf("No access points found\n");
        ap_count = 0;
    }
}

void ap_scan_get_results(uint16_t *count, wifi_ap_record_t **aps) {
    if (count != NULL) {
        *count = ap_count;
    }
    if (aps != NULL) {
        *aps = scanned_aps;
    }
}

void ap_scan_clear_results(void) {
    if (scanned_aps != NULL) {
        free(scanned_aps);
        scanned_aps = NULL;
        ap_count = 0;
    }
    if (selected_aps != NULL) {
        free(selected_aps);
        selected_aps = NULL;
        selected_ap_count = 0;
    }
}

void ap_scan_print_results(void) {
    if (scanned_aps == NULL) {
        glog("AP information not available\n");
        return;
    }

    scan_file_t sf = SCAN_FILE_INIT;
    bool saving = (scan_file_open(&sf, "ap_scan", "txt") == ESP_OK);

    uint16_t limit = ap_count;

    if (saving) {
        scan_file_printf(&sf, "--- AP Scan Results (%u APs) ---\n", limit);
    }

    for (uint16_t i = 0; i < limit; i++) {
        char sanitized_ssid[33];
        sanitize_ssid_and_check_hidden(scanned_aps[i].ssid, sanitized_ssid, sizeof(sanitized_ssid));

        char mac_str[18];
        snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                 scanned_aps[i].bssid[0], scanned_aps[i].bssid[1], scanned_aps[i].bssid[2],
                 scanned_aps[i].bssid[3], scanned_aps[i].bssid[4], scanned_aps[i].bssid[5]);
        char vendor[64] = {0};
        bool has_vendor = ouis_lookup_vendor(mac_str, vendor, sizeof(vendor));

        glog("[%u] SSID: %s,\n"
             "     BSSID: %02X:%02X:%02X:%02X:%02X:%02X,\n"
             "     RSSI: %d,\n"
             "     Channel: %d,\n",
             i, sanitized_ssid,
             scanned_aps[i].bssid[0], scanned_aps[i].bssid[1],
             scanned_aps[i].bssid[2], scanned_aps[i].bssid[3],
             scanned_aps[i].bssid[4], scanned_aps[i].bssid[5],
             scanned_aps[i].rssi,
             scanned_aps[i].primary);

        if (saving) {
            scan_file_printf(&sf, "[%u] SSID: %s, BSSID: %s, RSSI: %d, CH: %d",
                             i, sanitized_ssid, mac_str,
                             scanned_aps[i].rssi, scanned_aps[i].primary);
        }

#if defined(CONFIG_IDF_TARGET_ESP32C5) || defined(CONFIG_IDF_TARGET_ESP32C6)
        {
            int ch = scanned_aps[i].primary;
            const char *band_str = wifi_channels_get_band_name(ch);
            glog("     Band: %s,\n", band_str);

            const char *auth_str = "Unknown";
            const char *pmf_str = NULL;

            switch (scanned_aps[i].authmode) {
                case WIFI_AUTH_OPEN:
                    auth_str = "Open";
                    break;
                case WIFI_AUTH_WEP:
                    auth_str = "WEP";
                    break;
                case WIFI_AUTH_WPA_PSK:
                    auth_str = "WPA";
                    break;
                case WIFI_AUTH_WPA2_PSK:
                    auth_str = "WPA2";
                    break;
                case WIFI_AUTH_WPA_WPA2_PSK:
                    auth_str = "WPA/WPA2";
                    break;
                case WIFI_AUTH_WPA2_ENTERPRISE:
                    auth_str = "WPA2-Enterprise";
                    break;
                case WIFI_AUTH_WPA3_PSK:
                    auth_str = "WPA3";
                    pmf_str = "Required";
                    break;
                case WIFI_AUTH_WPA2_WPA3_PSK:
                    auth_str = "WPA2/WPA3";
                    pmf_str = "Required (WPA3)";
                    break;
                case WIFI_AUTH_WAPI_PSK:
                    auth_str = "WAPI";
                    break;
                case WIFI_AUTH_WPA3_ENTERPRISE:
                    auth_str = "WPA3-Enterprise";
                    pmf_str = "Required";
                    break;
                default:
                    auth_str = "Unknown";
                    break;
            }

            if (pmf_str) {
                glog("     Security: %s\n     PMF: %s\n", auth_str, pmf_str);
            } else {
                glog("     Security: %s\n", auth_str);
            }
            if (saving) {
                scan_file_printf(&sf, ", Band: %s, Security: %s", band_str, auth_str);
                if (pmf_str) scan_file_printf(&sf, ", PMF: %s", pmf_str);
            }
        }
#endif
        if (has_vendor) {
            glog("     Vendor: %s\n", vendor);
            if (saving) scan_file_printf(&sf, ", Vendor: %s", vendor);
        }
        if (saving) scan_file_printf(&sf, "\n");
    }

    if (saving) scan_file_close(&sf);
}

// ============================================================================
// Selection Operations
// ============================================================================

esp_err_t ap_scan_select(int index) {
    if (ap_count == 0) {
        printf("No access points found\n");
        TERMINAL_VIEW_ADD_TEXT("No access points found\n");
        return ESP_ERR_NOT_FOUND;
    }

    if (scanned_aps == NULL) {
        printf("No AP info available (scanned_aps is NULL)\n");
        TERMINAL_VIEW_ADD_TEXT("No AP info available (scanned_aps is NULL)\n");
        return ESP_ERR_NOT_FOUND;
    }

    if (index < 0 || index >= ap_count) {
        printf("Invalid index: %d. Index should be between 0 and %d\n", index, ap_count - 1);
        TERMINAL_VIEW_ADD_TEXT("Invalid index: %d. Index should be between 0 and %d\n", index, ap_count - 1);
        return ESP_ERR_INVALID_ARG;
    }

    selected_ap = scanned_aps[index];

    if (selected_aps != NULL) {
        free(selected_aps);
        selected_aps = NULL;
    }

    selected_aps = malloc(sizeof(wifi_ap_record_t));
    if (selected_aps != NULL) {
        selected_aps[0] = selected_ap;
        selected_ap_count = 1;
    } else {
        selected_ap_count = 0;
    }

    char sanitized_ssid[33];
    sanitize_ssid_and_check_hidden(selected_ap.ssid, sanitized_ssid, sizeof(sanitized_ssid));

    printf("Selected Access Point: SSID: %s, BSSID: %02X:%02X:%02X:%02X:%02X:%02X\n",
           sanitized_ssid, selected_ap.bssid[0], selected_ap.bssid[1], selected_ap.bssid[2],
           selected_ap.bssid[3], selected_ap.bssid[4], selected_ap.bssid[5]);

    TERMINAL_VIEW_ADD_TEXT(
        "Selected Access Point: SSID: %s, BSSID: %02X:%02X:%02X:%02X:%02X:%02X\n", sanitized_ssid,
        selected_ap.bssid[0], selected_ap.bssid[1], selected_ap.bssid[2], selected_ap.bssid[3],
        selected_ap.bssid[4], selected_ap.bssid[5]);

    printf("Selected Access Point Successfully\n");
    TERMINAL_VIEW_ADD_TEXT("Selected Access Point Successfully\n");

    return ESP_OK;
}

esp_err_t ap_scan_select_multiple(int *indices, int count) {
    if (ap_count == 0) {
        printf("No access points found\n");
        TERMINAL_VIEW_ADD_TEXT("No access points found\n");
        return ESP_ERR_NOT_FOUND;
    }

    if (scanned_aps == NULL) {
        printf("No AP info available (scanned_aps is NULL)\n");
        TERMINAL_VIEW_ADD_TEXT("No AP info available (scanned_aps is NULL)\n");
        return ESP_ERR_NOT_FOUND;
    }

    if (count <= 0) {
        printf("Invalid count: %d\n", count);
        TERMINAL_VIEW_ADD_TEXT("Invalid count: %d\n", count);
        return ESP_ERR_INVALID_ARG;
    }

    for (int i = 0; i < count; i++) {
        if (indices[i] < 0 || indices[i] >= ap_count) {
            printf("Invalid index: %d. Index should be between 0 and %d\n", indices[i], ap_count - 1);
            TERMINAL_VIEW_ADD_TEXT("Invalid index: %d. Index should be between 0 and %d\n", indices[i], ap_count - 1);
            return ESP_ERR_INVALID_ARG;
        }
    }

    if (selected_aps != NULL) {
        free(selected_aps);
        selected_aps = NULL;
    }

    selected_aps = malloc(count * sizeof(wifi_ap_record_t));
    if (selected_aps == NULL) {
        printf("Failed to allocate memory for selected APs\n");
        TERMINAL_VIEW_ADD_TEXT("Failed to allocate memory for selected APs\n");
        selected_ap_count = 0;
        return ESP_ERR_NO_MEM;
    }

    selected_ap_count = count;

    for (int i = 0; i < count; i++) {
        selected_aps[i] = scanned_aps[indices[i]];
    }

    selected_ap = selected_aps[0];

    printf("Selected %d Access Points:\n", count);
    TERMINAL_VIEW_ADD_TEXT("Selected %d Access Points:\n", count);

    for (int i = 0; i < count; i++) {
        char sanitized_ssid[33];
        sanitize_ssid_and_check_hidden(selected_aps[i].ssid, sanitized_ssid, sizeof(sanitized_ssid));
        char vendor[64] = {0};
        bool has_vendor = ouis_lookup_vendor_bytes(selected_aps[i].bssid, vendor, sizeof(vendor));

        printf("[%d] SSID: %s, BSSID: %02X:%02X:%02X:%02X:%02X:%02X%s%s%s\n",
               i, sanitized_ssid,
               selected_aps[i].bssid[0], selected_aps[i].bssid[1], selected_aps[i].bssid[2],
               selected_aps[i].bssid[3], selected_aps[i].bssid[4], selected_aps[i].bssid[5],
               has_vendor ? " " : "", has_vendor ? vendor : "",
               (i == 0) ? " (Primary)" : "");

        TERMINAL_VIEW_ADD_TEXT("[%d] SSID: %s, BSSID: %02X:%02X:%02X:%02X:%02X:%02X%s%s%s\n",
               i, sanitized_ssid,
               selected_aps[i].bssid[0], selected_aps[i].bssid[1], selected_aps[i].bssid[2],
               selected_aps[i].bssid[3], selected_aps[i].bssid[4], selected_aps[i].bssid[5],
               has_vendor ? " " : "", has_vendor ? vendor : "",
               (i == 0) ? " (Primary)" : "");
    }

    printf("Multiple APs selected successfully. Primary AP: %s\n", (char*)selected_ap.ssid);
    TERMINAL_VIEW_ADD_TEXT("Multiple APs selected successfully.\n");

    return ESP_OK;
}

void ap_scan_get_selected(wifi_ap_record_t **aps, int *count) {
    if (aps != NULL) {
        *aps = selected_aps;
    }
    if (count != NULL) {
        *count = selected_ap_count;
    }
}

bool ap_scan_get_selection(wifi_ap_record_t *ap) {
    if (ap == NULL) {
        return false;
    }
    if (selected_ap_count == 0) {
        return false;
    }
    *ap = selected_ap;
    return true;
}

uint16_t ap_scan_get_count(void) {
    return ap_count;
}

bool ap_scan_results_truncated(void) {
    return scan_results_truncated;
}

bool ap_scan_has_selection(void) {
    return (selected_ap_count > 0);
}

void ap_scan_clear_selection(void) {
    if (selected_aps != NULL) {
        free(selected_aps);
        selected_aps = NULL;
        selected_ap_count = 0;
    }
    memset(&selected_ap, 0, sizeof(selected_ap));
}
