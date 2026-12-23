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
#define WIFI_SYNC_NVS_KEY_API_URL    "api_base_url"
#define WIFI_SYNC_NVS_KEY_API_TOKEN  "api_token"

/**
 * Configuration for nightly Wi-Fi + Cloud Run Sync API synchronization.
 *
 * Populate via `wifi_sync_load_config_from_nvs(&cfg)` at runtime from the
 * `"secrets"` NVS namespace (never hardcode credentials in source control).
 */
typedef struct {
    const char *wifi_ssid;         /**< NVS key: "wifi_ssid" */
    const char *wifi_password;     /**< NVS key: "wifi_pass" */
    const char *api_base_url;      /**< NVS key: "api_base_url" (trailing '/' stripped) */
    const char *api_token;         /**< NVS key: "api_token" (Bearer token) */
    const char *local_digest_path; /**< e.g. "/sdcard/digest_latest.json" */
    const char *local_state_path;  /**< e.g. "/sdcard/device_state.json" */
    uint32_t sntp_timeout_ms;      /**< SNTP sync timeout (default 10000 ms) */

    /* Backing storage populated by wifi_sync_load_config_from_nvs() */
    char _buf_wifi_ssid[64];
    char _buf_wifi_password[96];
    char _buf_api_base_url[256];
    char _buf_api_token[128];
} wifi_sync_config_t;

typedef struct {
    bool wifi_connected;
    bool sntp_synced;
    bool state_uploaded;
    bool digest_downloaded;
    bool digest_not_modified; /**< Set if Sync API returned HTTP 304 Not Modified */
    bool conflict_detected;   /**< Set if Sync API returned HTTP 409 Conflict */
} wifi_sync_result_t;

/**
 * Load Wi-Fi credentials and Cloud Run Sync API settings (4 keys) from NVS
 * namespace `"secrets"` into `out_cfg`, stripping any trailing `'/'` from
 * `api_base_url`, and populate default local paths and SNTP timeout.
 *
 * Callers may override `local_digest_path`, `local_state_path`, or
 * `sntp_timeout_ms` after this call returns.
 *
 * Returns true if all required NVS keys were loaded; returns false on missing
 * keys or on non-ESP host builds.
 */
bool wifi_sync_load_config_from_nvs(wifi_sync_config_t *out_cfg);

/**
 * Execute one sync cycle against the Cloud Run Sync API:
 *   1. Connect Wi-Fi STA (with EventGroup, retries, 20s timeout).
 *   2. Sync wall-clock time via SNTP (`pool.ntp.org`, TZ=JST-9, year >= 2025).
 *   3. If `state->dirty`, serialize `device_state.json` locally and send
 *      `PUT <api_base_url>/v1/state` with `Authorization: Bearer <api_token>`
 *      and `Content-Type: application/json` (`200` clears `state->dirty`;
 *      `409` sets `result.conflict_detected = true`).
 *   4. Request `GET <api_base_url>/v1/digest?since_revision=<current_rev>` with
 *      `Authorization: Bearer <api_token>`:
 *      - `304`: already up to date (`digest_not_modified = true`, `digest_downloaded = false`).
 *      - `200`: stream to `<local_digest_path>.tmp`, atomically rename to
 *        `<local_digest_path>`, load via `storage_load_digest_file(..., layout_cache)`,
 *        and update `state->edition` & `state->base_revision`.
 *   5. Disconnect Wi-Fi and cleanly stop/deinit the radio before returning.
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
 * Strip trailing '/' characters from `url` in place.
 */
void wifi_sync_strip_trailing_slash(char *url);

/**
 * Build `<api_base_url>/v1/state` into `out` (stripping trailing '/' from base_url).
 * Returns true on success, false if arguments are invalid or `out_cap` is too small.
 */
bool wifi_sync_build_state_url(const char *api_base_url,
                               char *out,
                               size_t out_cap);

/**
 * Build `<api_base_url>/v1/digest?since_revision=<since_revision>` into `out`
 * (stripping trailing '/' from base_url).
 * Returns true on success, false if arguments are invalid or `out_cap` is too small.
 */
bool wifi_sync_build_digest_url(const char *api_base_url,
                                uint32_t since_revision,
                                char *out,
                                size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_WIFI_SYNC_H */
