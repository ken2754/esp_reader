#include <stdio.h>
#include <stdlib.h>

#include "epd_hal.h"
#include "font_renderer.h"
#include "layout_engine.h"
#include "news_models.h"
#include "storage.h"
#include "ui_state.h"
#include "wifi_sync.h"

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "app_main";
#endif

/* Static allocation to keep FreeRTOS main task stack small */
static epd_hal_t s_epd;
static font_renderer_t s_font;
static layout_cache_t s_layout_cache;
static digest_doc_t s_digest;
static device_state_t s_state;
static ui_ctx_t s_ui;

static ui_event_t poll_input_event(void)
{
    /*
     * TODO(verify-against-ESPresso-wiring):
     *   Map physical buttons / rotary encoder GPIO interrupts to logical UI events:
     *   UI_EV_NEXT, UI_EV_PREV, UI_EV_SELECT, UI_EV_BACK,
     *   UI_EV_STAR, UI_EV_TOGGLE_ORIENT, UI_EV_TOGGLE_FONT.
     */
    return UI_EV_NONE;
}

void app_main(void)
{
#ifdef ESP_PLATFORM
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    ESP_LOGI(TAG, "Starting e-paper news reader MVP (1bpp, SSD1677 800x480)");
#endif

    digest_doc_init(&s_digest);
    device_state_init_default(&s_state);
    layout_cache_init(&s_layout_cache);

    storage_mount(STORAGE_DEFAULT_MOUNT_POINT);
    storage_load_state_file(STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_STATE_FILENAME, &s_state);
    storage_load_digest_file(STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_DIGEST_FILENAME,
                             &s_digest, &s_layout_cache);

    epd_hal_init(&s_epd);
    font_renderer_init(&s_font, NULL, NULL);

#ifdef ESP_PLATFORM
    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER) {
        /* Nightly scheduled sync wake-up */
        wifi_sync_config_t sync_cfg = {
            .wifi_ssid = NULL,           /* TODO(secrets): load from NVS */
            .wifi_password = NULL,       /* TODO(secrets): load from NVS */
            .oauth_client_id = NULL,     /* TODO(oauth2): load from NVS */
            .oauth_refresh_token = NULL, /* TODO(oauth2): load from NVS */
            .drive_digest_id = NULL,     /* TODO(drive): load from NVS */
            .drive_state_id = NULL,      /* TODO(drive): load from NVS */
            .local_digest_path = STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_DIGEST_FILENAME,
            .local_state_path = STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_STATE_FILENAME,
            .sntp_timeout_ms = 10000,
        };
        wifi_sync_run_once(&sync_cfg, &s_digest, &s_state, &s_layout_cache);
    }
#endif

    ui_init(&s_ui, &s_digest, &s_state, &s_epd, &s_font, &s_layout_cache);

#ifdef ESP_PLATFORM
    uint32_t idle_ticks = 0;
    const uint32_t idle_sleep_threshold = 600; /* 60s @ 100ms poll */
    for (;;) {
        ui_event_t ev = poll_input_event();
        if (ev != UI_EV_NONE) {
            idle_ticks = 0;
            ui_handle_event(&s_ui, ev);
            if (s_state.dirty) {
                storage_save_state_file(
                    STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_STATE_FILENAME, &s_state);
            }
        } else {
            idle_ticks++;
            if (idle_ticks >= idle_sleep_threshold) {
                epd_hal_sleep(&s_epd);
                /* TODO(sntp): compute exact seconds until next 04:00 local nightly sync */
                wifi_sync_enter_deep_sleep(3600ULL * 8ULL);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
#else
    (void)poll_input_event();
#endif
}
