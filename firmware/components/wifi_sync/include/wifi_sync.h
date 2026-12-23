#ifndef EPAPER_WIFI_SYNC_H
#define EPAPER_WIFI_SYNC_H

#include <stdbool.h>
#include <stdint.h>
#include "layout_engine.h"
#include "news_models.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Configuration for nightly Wi-Fi + Google Drive sync.
 *
 * SECURITY / TODO:
 *   Never hardcode credentials or tokens in source control. Populate this struct
 *   at runtime from encrypted NVS or menuconfig secrets before calling
 *   `wifi_sync_run_once()`.
 */
typedef struct {
    const char *wifi_ssid;           /**< TODO(secrets): load from NVS / Kconfig */
    const char *wifi_password;       /**< TODO(secrets): load from NVS / Kconfig */
    const char *oauth_client_id;     /**< TODO(oauth2): Google OAuth2 client ID */
    const char *oauth_refresh_token; /**< TODO(oauth2): Google OAuth2 refresh token (scope: drive.file) */
    const char *drive_digest_id;     /**< TODO(drive): Google Drive file ID for digest_latest.json */
    const char *drive_state_id;      /**< TODO(drive): Google Drive file ID for device_state.json */
    const char *local_digest_path;   /**< e.g. "/littlefs/digest_latest.json" */
    const char *local_state_path;    /**< e.g. "/littlefs/device_state.json" */
    uint32_t sntp_timeout_ms;        /**< SNTP sync timeout (default 10000 ms) */
} wifi_sync_config_t;

typedef struct {
    bool wifi_connected;
    bool sntp_synced;
    bool state_uploaded;
    bool digest_downloaded;
    bool conflict_detected; /**< Set if Drive returned HTTP 412 (If-Match ETag mismatch) */
} wifi_sync_result_t;

/**
 * Execute one nightly sync cycle:
 *   1. Connect Wi-Fi STA.
 *   2. Sync wall-clock time via SNTP (needed for TLS certs and RFC3339 `updated_at`).
 *   3. Exchange OAuth2 refresh token for short-lived access token.
 *   4. If `state->dirty`, upload `device_state.json` to Google Drive and clear `dirty` on 2xx.
 *   5. Download `digest_latest.json` from Google Drive, persist locally, parse into `digest`,
 *      update `state->base_revision = digest->revision`, and invalidate `layout_cache`.
 *   6. Disconnect Wi-Fi and power down radio.
 */
wifi_sync_result_t wifi_sync_run_once(const wifi_sync_config_t *cfg,
                                      digest_doc_t *digest,
                                      device_state_t *state,
                                      layout_cache_t *layout_cache);

/**
 * Compute seconds until the next nightly sync window (e.g., 04:00 local time)
 * and arm ESP32-S3 deep-sleep timer + RTC GPIO button wake-up.
 */
void wifi_sync_enter_deep_sleep(uint64_t sleep_seconds);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_WIFI_SYNC_H */
