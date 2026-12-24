#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "epd_hal.h"
#include "font_renderer.h"
#include "input_driver.h"
#include "layout_engine.h"
#include "news_models.h"
#include "power_pmic.h"
#include "storage.h"
#include "ui_state.h"
#include "wifi_sync.h"

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "app_main";
#define APP_EXT_RAM_BSS EXT_RAM_BSS_ATTR
#else
#define APP_EXT_RAM_BSS
#endif

/* Static allocation to keep FreeRTOS main task stack small; place large
 * buffers in 8 MB Octal PSRAM on ESP32-S3 so internal DRAM stays free for Wi-Fi. */
static APP_EXT_RAM_BSS epd_hal_t s_epd;
static font_renderer_t s_font;
static input_driver_t s_input;
static APP_EXT_RAM_BSS layout_cache_t s_layout_cache;
static APP_EXT_RAM_BSS digest_doc_t s_digest;
static APP_EXT_RAM_BSS device_state_t s_state;
static ui_ctx_t s_ui;

static ui_power_status_t read_ui_power_status(ui_power_mode_t mode)
{
    power_status_t ps;
    power_pmic_read(&ps);

    ui_power_status_t ups;
    ups.available = ps.available;
    ups.battery_pct = ps.battery_pct;
    ups.charging = ps.charging;
    ups.mode = mode;
    return ups;
}

#ifdef ESP_PLATFORM
static wifi_sync_config_t s_sync_cfg;

/* 2025-01-01T00:00:00Z: treat RTC earlier than this as unsynced (8h fallback) */
#define APP_MIN_VALID_EPOCH_SEC  1735689600LL
#define APP_NIGHTLY_SYNC_HOUR    4
#define APP_NIGHTLY_SYNC_MINUTE  30
#define APP_IDLE_SLEEP_MS        60000u

static bool run_wifi_sync_cycle(const char *reason)
{
    ESP_LOGI(TAG, "Starting Wi-Fi + Sync API cycle (%s)", reason);
    ui_power_status_t syncing = read_ui_power_status(UI_POWER_SYNCING);
    ui_set_power_status(&s_ui, &syncing);
    if (s_epd.initialized && s_ui.epd != NULL) {
        ui_refresh_power_badge(&s_ui);
    }

    if (!wifi_sync_load_config_from_nvs(&s_sync_cfg)) {
        ESP_LOGW(TAG, "Sync skipped: NVS 'secrets' config incomplete or missing");
        ui_power_status_t active = read_ui_power_status(UI_POWER_ACTIVE);
        ui_set_power_status(&s_ui, &active);
        return false;
    }

    wifi_sync_result_t res = wifi_sync_run_once(&s_sync_cfg,
                                                &s_digest,
                                                &s_state,
                                                &s_layout_cache);
    ESP_LOGI(TAG,
             "Sync done: wifi=%d sntp=%d state_up=%d digest_dl=%d not_mod=%d conflict=%d articles=%u",
             res.wifi_connected, res.sntp_synced, res.state_uploaded,
             res.digest_downloaded, res.digest_not_modified, res.conflict_detected,
             (unsigned)s_digest.article_count);

    ui_power_status_t active = read_ui_power_status(UI_POWER_ACTIVE);
    ui_set_power_status(&s_ui, &active);
    return res.digest_downloaded;
}

static void enter_nightly_deep_sleep(const char *reason)
{
    if (s_state.dirty) {
        storage_save_state_file(
            STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_STATE_FILENAME, &s_state);
    }

    ui_power_status_t sleeping = read_ui_power_status(UI_POWER_SLEEPING);
    ui_set_power_status(&s_ui, &sleeping);
    ui_show_sleep_indicator(&s_ui);

    epd_hal_sleep(&s_epd);
    storage_unmount();
    input_driver_prepare_sleep();
    power_pmic_prepare_deep_sleep();

    time_t now = time(NULL);
    int64_t now_utc = ((int64_t)now >= APP_MIN_VALID_EPOCH_SEC) ? (int64_t)now : 0;
    uint64_t sleep_sec = wifi_sync_seconds_until_next_jst(
        now_utc, APP_NIGHTLY_SYNC_HOUR, APP_NIGHTLY_SYNC_MINUTE);
    ESP_LOGI(TAG, "%s; entering deep sleep for %llu s (next %02d:%02d JST)",
             reason, (unsigned long long)sleep_sec,
             APP_NIGHTLY_SYNC_HOUR, APP_NIGHTLY_SYNC_MINUTE);
    wifi_sync_enter_deep_sleep(sleep_sec);
}
#endif

void app_main(void)
{
#ifdef ESP_PLATFORM
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_LOGI(TAG,
             "Starting e-paper news reader (1bpp, SSD1677 800x480) — internal=%u B (largest=%u B), total=%u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
#endif

    input_driver_prepare_boot();

    digest_doc_init(&s_digest);
    device_state_init_default(&s_state);
    layout_cache_init(&s_layout_cache);

    storage_mount(STORAGE_DEFAULT_MOUNT_POINT);
    epd_hal_init(&s_epd);
    font_renderer_init_from_partition(&s_font, "fonts");
    input_driver_init(&s_input);
    power_pmic_init();

    storage_load_state_file(STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_STATE_FILENAME, &s_state);
    storage_load_digest_file(STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_DIGEST_FILENAME,
                             &s_digest, &s_layout_cache);

#ifdef ESP_PLATFORM
    ESP_LOGI(TAG,
             "After loading digest (%u articles): internal=%u B (largest=%u B), total=%u B",
             (unsigned)s_digest.article_count,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    esp_sleep_wakeup_cause_t wake_cause = esp_sleep_get_wakeup_cause();
    if (wake_cause == ESP_SLEEP_WAKEUP_TIMER) {
        /* (a) Scheduled nightly 04:30 JST wake-up: sync, render fresh Categories, immediately sleep */
        ui_init(&s_ui, &s_digest, &s_state, &s_epd, &s_font, &s_layout_cache);
        run_wifi_sync_cycle("scheduled timer wake");
        ui_handle_digest_reloaded(&s_ui);
        ui_power_status_t active = read_ui_power_status(UI_POWER_ACTIVE);
        ui_set_power_status(&s_ui, &active);
        enter_nightly_deep_sleep("Nightly 04:30 JST sync complete");
    } else if (s_digest.article_count == 0) {
        /* (b) First cold boot / empty SD card: fetch initial digest automatically */
        ui_init(&s_ui, &s_digest, &s_state, &s_epd, &s_font, &s_layout_cache);
        run_wifi_sync_cycle("no local digest on SD");
    }
#endif

    ui_init(&s_ui, &s_digest, &s_state, &s_epd, &s_font, &s_layout_cache);
    {
        ui_power_status_t active = read_ui_power_status(UI_POWER_ACTIVE);
        ui_set_power_status(&s_ui, &active);
        ui_refresh_power_badge(&s_ui);
    }

#ifdef ESP_PLATFORM
    uint32_t idle_ticks = 0;
    const uint32_t idle_sleep_threshold = APP_IDLE_SLEEP_MS / INPUT_POLL_INTERVAL_MS; /* 60s @ 50Hz */

    for (;;) {
        ui_event_t ev = input_driver_poll(&s_input, s_ui.screen);
        bool manual_sync = input_driver_sync_requested(&s_input);

        if (manual_sync) {
            /* (c) Manual Wi-Fi + Sync API sync triggered via BOOT 2s long-press */
            idle_ticks = 0;
            if (s_state.dirty) {
                storage_save_state_file(
                    STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_STATE_FILENAME, &s_state);
            }
            if (run_wifi_sync_cycle("manual BOOT long-press")) {
                ui_handle_digest_reloaded(&s_ui);
                ui_power_status_t active = read_ui_power_status(UI_POWER_ACTIVE);
                ui_set_power_status(&s_ui, &active);
                ui_refresh_power_badge(&s_ui);
            } else {
                ui_power_status_t active = read_ui_power_status(UI_POWER_ACTIVE);
                ui_set_power_status(&s_ui, &active);
                ui_render(&s_ui, EPD_REFRESH_FULL);
            }
        } else if (ev != UI_EV_NONE) {
            idle_ticks = 0;
            ui_handle_event(&s_ui, ev);
            if (s_state.dirty) {
                storage_save_state_file(
                    STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_STATE_FILENAME, &s_state);
            }
        } else {
            idle_ticks++;
            if (idle_ticks >= idle_sleep_threshold) {
                enter_nightly_deep_sleep("Idle 60s");
            }
        }
        vTaskDelay(pdMS_TO_TICKS(INPUT_POLL_INTERVAL_MS));
    }
#endif
}
