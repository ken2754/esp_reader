#include "wifi_sync.h"
#include "epd_pins.h"
#include "storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef ESP_PLATFORM
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_sntp.h"
#include "esp_wifi.h"

static const char *TAG = "wifi_sync";
#endif

static void format_utc_rfc3339(char *out, size_t cap)
{
    time_t now = time(NULL);
    const struct tm *tm_utc = gmtime(&now);
    if (tm_utc) {
        strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", tm_utc);
    } else if (cap > 0) {
        out[0] = '\0';
    }
}

static bool wifi_connect_sta(const wifi_sync_config_t *cfg)
{
    if (!cfg || !cfg->wifi_ssid || cfg->wifi_ssid[0] == '\0') {
        return false;
    }
#ifdef ESP_PLATFORM
    /*
     * TODO(wifi-credentials):
     *   Initialize esp_netif + esp_wifi_init() + WIFI_MODE_STA using SSID/password
     *   loaded from NVS, wait for IP_EVENT_STA_GOT_IP with timeout, and return true.
     */
    ESP_LOGW(TAG, "TODO(wifi-credentials): implement ESP-IDF Wi-Fi STA connect for SSID=%s",
             cfg->wifi_ssid);
    return false;
#else
    return false; /* Host build does not open real Wi-Fi radio */
#endif
}

static bool sync_sntp_time(const wifi_sync_config_t *cfg)
{
    (void)cfg;
#ifdef ESP_PLATFORM
    /*
     * TODO(sntp):
     *   Configure esp_sntp_setoperatingmode(SNTP_OPMODE_POLL),
     *   esp_sntp_setservername(0, "pool.ntp.org"), esp_sntp_init(),
     *   and wait up to cfg->sntp_timeout_ms until system time >= 2026.
     */
    ESP_LOGW(TAG, "TODO(sntp): implement SNTP wall-clock sync before TLS/Drive calls");
    return false;
#else
    return false;
#endif
}

static bool oauth2_fetch_access_token(const wifi_sync_config_t *cfg,
                                      char *out_token,
                                      size_t out_cap)
{
    if (!cfg || !cfg->oauth_client_id || !cfg->oauth_refresh_token || !out_token || out_cap == 0) {
        return false;
    }
    out_token[0] = '\0';
#ifdef ESP_PLATFORM
    /*
     * TODO(oauth2):
     *   POST https://oauth2.googleapis.com/token with:
     *     grant_type=refresh_token
     *     client_id=<oauth_client_id>
     *     refresh_token=<oauth_refresh_token>
     *   Required least-privilege scope: https://www.googleapis.com/auth/drive.file
     *   (or drive.appdata). Parse `access_token` from response JSON via TLS
     *   verified against ESP-IDF crt_bundle.
     */
    ESP_LOGW(TAG, "TODO(oauth2): exchange refresh token for Google Drive access token");
    return false;
#else
    return false;
#endif
}

static bool drive_upload_device_state(const wifi_sync_config_t *cfg,
                                      const char *access_token,
                                      device_state_t *state,
                                      bool *out_conflict)
{
    if (!cfg || !cfg->drive_state_id || !access_token || !state) {
        return false;
    }
    if (out_conflict) *out_conflict = false;

    format_utc_rfc3339(state->updated_at, sizeof(state->updated_at));

    const size_t cap = 65536u;
    char *payload = (char *)malloc(cap);
    if (!payload) return false;
    size_t len = storage_serialize_device_state_json(state, payload, cap);
    if (len == 0) {
        free(payload);
        return false;
    }

#ifdef ESP_PLATFORM
    /*
     * TODO(drive-upload):
     *   PATCH https://www.googleapis.com/upload/drive/v3/files/<drive_state_id>?uploadType=media
     *   Headers:
     *     Authorization: Bearer <access_token>
     *     Content-Type: application/json
     *     If-Match: <last_known_etag>  (optimistic concurrency; HTTP 412 -> *out_conflict = true)
     */
    ESP_LOGW(TAG, "TODO(drive-upload): upload %u bytes to Drive file %s",
             (unsigned)len, cfg->drive_state_id);
#endif

    free(payload);
    return false;
}

static bool drive_download_digest(const wifi_sync_config_t *cfg,
                                  const char *access_token,
                                  digest_doc_t *digest,
                                  device_state_t *state,
                                  layout_cache_t *layout_cache)
{
    if (!cfg || !cfg->drive_digest_id || !access_token || !digest || !state) {
        return false;
    }
    (void)layout_cache;
#ifdef ESP_PLATFORM
    /*
     * TODO(drive-download):
     *   GET https://www.googleapis.com/drive/v3/files/<drive_digest_id>?alt=media
     *   Headers:
     *     Authorization: Bearer <access_token>
     *   Stream to cfg->local_digest_path (atomic tmp + rename), then call
     *   storage_load_digest_file(cfg->local_digest_path, digest, layout_cache).
     *   On success:
     *     strncpy(state->edition, digest->edition, sizeof(state->edition) - 1);
     *     state->base_revision = digest->revision;
     */
    ESP_LOGW(TAG, "TODO(drive-download): download Drive file %s to %s",
             cfg->drive_digest_id,
             cfg->local_digest_path ? cfg->local_digest_path : STORAGE_DIGEST_FILENAME);
#endif
    return false;
}

wifi_sync_result_t wifi_sync_run_once(const wifi_sync_config_t *cfg,
                                      digest_doc_t *digest,
                                      device_state_t *state,
                                      layout_cache_t *layout_cache)
{
    wifi_sync_result_t res;
    memset(&res, 0, sizeof(res));

    if (!cfg || !digest || !state) {
        return res;
    }

    res.wifi_connected = wifi_connect_sta(cfg);
    if (!res.wifi_connected) {
        return res;
    }

    res.sntp_synced = sync_sntp_time(cfg);

    char access_token[512];
    if (oauth2_fetch_access_token(cfg, access_token, sizeof(access_token))) {
        if (state->dirty) {
            res.state_uploaded = drive_upload_device_state(
                cfg, access_token, state, &res.conflict_detected);
            if (res.state_uploaded) {
                state->dirty = false;
                if (cfg->local_state_path) {
                    storage_save_state_file(cfg->local_state_path, state);
                }
            }
        }
        res.digest_downloaded = drive_download_digest(
            cfg, access_token, digest, state, layout_cache);
    }

#ifdef ESP_PLATFORM
    /* Always tear down Wi-Fi before returning to preserve battery */
    esp_wifi_disconnect();
    esp_wifi_stop();
#endif

    return res;
}

void wifi_sync_enter_deep_sleep(uint64_t sleep_seconds)
{
#ifdef ESP_PLATFORM
    /*
     * Aligned with ken2754/ESPresso deep-sleep pattern:
     *   - Power down SSD1677 (0x10 0x01) and free SPI2_HOST before sleep.
     *   - Unmount SD card and free SPI3_HOST before sleep.
     *   - Hold GPIO_AUDIO_PA_EN (GPIO39) LOW to avoid pop/leakage.
     *   - Call rtc_gpio_isolate() on jog switch pins (GPIO4/5/6).
     *   - Wake on EXT0 = INPUT_PIN_BOOT (GPIO0, Active Low) + timer wakeup.
     *   - TODO(verify-wake-pins): GPIO38 (PWR_IRQ) is NOT an RTC GPIO; if
     *     wake-by-jog-switch is desired, add EXT1 on RTC GPIOs GPIO4/5/6.
     */
    esp_sleep_enable_timer_wakeup(sleep_seconds * 1000000ULL);
    if (INPUT_PIN_BOOT >= 0 && INPUT_PIN_BOOT <= 21) {
        esp_sleep_enable_ext0_wakeup(INPUT_PIN_BOOT, 0);
    }
    ESP_LOGI(TAG, "Entering deep sleep for %llu s", (unsigned long long)sleep_seconds);
    esp_deep_sleep_start();
#else
    (void)sleep_seconds;
#endif
}
