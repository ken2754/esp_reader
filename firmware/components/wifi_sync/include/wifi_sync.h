#ifndef EPAPER_WIFI_SYNC_H
#define EPAPER_WIFI_SYNC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "layout_engine.h"
#include "news_models.h"

#ifdef __cplusplus
extern "C" {
#endif

/* NVS namespace and <=15-char ESP-IDF compliant keys (matches firmware/nvs_secrets.csv.example) */
#define WIFI_SYNC_NVS_NAMESPACE      "secrets"
#define WIFI_SYNC_NVS_KEY_SSID       "wifi_ssid"
#define WIFI_SYNC_NVS_KEY_PASS       "wifi_pass"
#define WIFI_SYNC_NVS_KEY_OAUTH_CID  "oauth_cid"
#define WIFI_SYNC_NVS_KEY_OAUTH_CSEC "oauth_csec"
#define WIFI_SYNC_NVS_KEY_OAUTH_RTOK "oauth_rtok"
#define WIFI_SYNC_NVS_KEY_DIGEST_ID  "drv_digest_id"
#define WIFI_SYNC_NVS_KEY_STATE_ID   "drv_state_id"

/**
 * Configuration for nightly Wi-Fi + Google Drive sync.
 *
 * Populate via `wifi_sync_load_config_from_nvs(&cfg)` at runtime from the
 * `"secrets"` NVS namespace (never hardcode credentials in source control).
 */
typedef struct {
    const char *wifi_ssid;           /**< NVS key: "wifi_ssid" */
    const char *wifi_password;       /**< NVS key: "wifi_pass" */
    const char *oauth_client_id;     /**< NVS key: "oauth_cid" */
    const char *oauth_client_secret; /**< NVS key: "oauth_csec" */
    const char *oauth_refresh_token; /**< NVS key: "oauth_rtok" */
    const char *drive_digest_id;     /**< NVS key: "drv_digest_id" */
    const char *drive_state_id;      /**< NVS key: "drv_state_id" */
    const char *local_digest_path;   /**< e.g. "/littlefs/digest_latest.json" */
    const char *local_state_path;    /**< e.g. "/littlefs/device_state.json" */
    uint32_t sntp_timeout_ms;        /**< SNTP sync timeout (default 10000 ms) */

    /* Backing storage populated by wifi_sync_load_config_from_nvs() */
    char _buf_wifi_ssid[64];
    char _buf_wifi_password[96];
    char _buf_oauth_client_id[160];
    char _buf_oauth_client_secret[128];
    char _buf_oauth_refresh_token[512];
    char _buf_drive_digest_id[96];
    char _buf_drive_state_id[96];
} wifi_sync_config_t;

typedef struct {
    bool wifi_connected;
    bool sntp_synced;
    bool state_uploaded;
    bool digest_downloaded;
    bool conflict_detected; /**< Set if Drive returned HTTP 412 (If-Match ETag mismatch) */
} wifi_sync_result_t;

/**
 * Load Wi-Fi, Google OAuth2, and Google Drive file IDs from NVS namespace
 * `"secrets"` into `out_cfg` and populate default local paths and SNTP timeout.
 *
 * Callers may override `local_digest_path`, `local_state_path`, or
 * `sntp_timeout_ms` after this call returns.
 *
 * Returns true if all required NVS keys were loaded; returns false on missing
 * keys or on non-ESP host builds.
 */
bool wifi_sync_load_config_from_nvs(wifi_sync_config_t *out_cfg);

/**
 * Execute one nightly sync cycle:
 *   1. Connect Wi-Fi STA (with EventGroup, retries, 20s timeout).
 *   2. Sync wall-clock time via SNTP (`pool.ntp.org`, TZ=JST-9, year >= 2025).
 *   3. Exchange OAuth2 refresh token for short-lived access token via HTTPS POST.
 *   4. If `state->dirty`, serialize `device_state.json` locally and PATCH it to
 *      Google Drive, clearing `state->dirty` on HTTP 200.
 *   5. Download `digest_latest.json` from Google Drive to `<local_digest_path>.tmp`,
 *      atomically rename to `<local_digest_path>`, load via `storage_load_digest_file()`,
 *      update `state->edition` & `state->base_revision`, and invalidate `layout_cache`.
 *   6. Disconnect Wi-Fi and cleanly stop/deinit the radio before returning.
 */
wifi_sync_result_t wifi_sync_run_once(const wifi_sync_config_t *cfg,
                                      digest_doc_t *digest,
                                      device_state_t *state,
                                      layout_cache_t *layout_cache);

/**
 * Arm ESP32-S3 deep sleep with EXT0 wake-up on GPIO0 (Active Low, internal
 * pull-up enabled) and timer wake-up after `sleep_seconds`, then enter deep sleep.
 */
void wifi_sync_enter_deep_sleep(uint64_t sleep_seconds);

/**
 * Compute seconds from `now_utc_sec` (Unix epoch UTC) until the next occurrence
 * of `target_hour_jst:target_min_jst` in JST (UTC+9), with a minimum 300-second
 * guard so the device never enters an immediate wake-up loop.
 *
 * If `now_utc_sec <= 0`, returns a safe 8-hour fallback (28800 seconds).
 */
uint64_t wifi_sync_seconds_until_next_jst(int64_t now_utc_sec,
                                          int target_hour_jst,
                                          int target_min_jst);

/**
 * Extract the string value of `key` from a JSON object into `out` (NUL-terminated).
 * Handles JSON string escapes and ignores matching key names appearing inside
 * string values. Returns true on success, false if missing, non-string, or
 * `out_sz` is insufficient.
 */
bool wifi_sync_extract_json_string(const char *json,
                                   const char *key,
                                   char *out,
                                   size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_WIFI_SYNC_H */
