#include "wifi_sync.h"
#include "storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef ESP_PLATFORM
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sleep.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "wifi_sync";

#define WIFI_CONNECTED_BIT       BIT0
#define WIFI_FAIL_BIT            BIT1
#define WIFI_CONNECT_TIMEOUT_MS  20000u
#define WIFI_CONNECT_MAX_RETRIES 5

static esp_netif_t *s_sta_netif = NULL;

typedef struct {
    EventGroupHandle_t eg;
    int retry_count;
    int max_retries;
} wifi_connect_ctx_t;
#endif

static void *wifi_sync_alloc(size_t n)
{
#ifdef ESP_PLATFORM
    size_t sz = (n == 0) ? 1u : n;
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) {
        return p;
    }
    return heap_caps_malloc(sz, MALLOC_CAP_8BIT);
#else
    return malloc(n);
#endif
}

static void wifi_sync_free(void *ptr)
{
#ifdef ESP_PLATFORM
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

/* =========================================================================
 * Pure-C testable helpers (compiled on both ESP32-S3 and Linux host)
 * ========================================================================= */

uint64_t wifi_sync_seconds_until_next_jst(int64_t now_utc_sec,
                                          int target_hour_jst,
                                          int target_min_jst)
{
    const int64_t k_jst_offset_sec = 9 * 3600;
    const int64_t k_day_sec = 86400;
    const int64_t k_min_sleep_sec = 300;
    const uint64_t k_fallback_sleep_sec = 8ULL * 3600ULL;

    if (now_utc_sec <= 0) {
        return k_fallback_sleep_sec;
    }
    if (target_hour_jst < 0 || target_hour_jst > 23 ||
        target_min_jst < 0 || target_min_jst > 59) {
        target_hour_jst = 4;
        target_min_jst = 30;
    }

    int64_t now_jst = now_utc_sec + k_jst_offset_sec;
    int64_t sec_of_day = now_jst % k_day_sec;
    if (sec_of_day < 0) {
        sec_of_day += k_day_sec;
    }

    int64_t target_sec = (int64_t)target_hour_jst * 3600 + (int64_t)target_min_jst * 60;
    int64_t delta = target_sec - sec_of_day;
    if (delta < k_min_sleep_sec) {
        delta += k_day_sec;
    }
    return (uint64_t)delta;
}

void wifi_sync_strip_trailing_slash(char *url)
{
    if (!url) {
        return;
    }
    size_t len = strlen(url);
    while (len > 0 && url[len - 1] == '/') {
        url[--len] = '\0';
    }
}

static size_t base_url_trimmed_len(const char *api_base_url)
{
    if (!api_base_url) {
        return 0;
    }
    size_t len = strlen(api_base_url);
    while (len > 0 && api_base_url[len - 1] == '/') {
        len--;
    }
    return len;
}

bool wifi_sync_build_state_url(const char *api_base_url,
                               char *out,
                               size_t out_cap)
{
    if (!api_base_url || !out || out_cap == 0) {
        return false;
    }
    out[0] = '\0';
    size_t base_len = base_url_trimmed_len(api_base_url);
    if (base_len == 0) {
        return false;
    }
    int n = snprintf(out, out_cap, "%.*s/v1/state", (int)base_len, api_base_url);
    if (n <= 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

bool wifi_sync_build_digest_url(const char *api_base_url,
                                uint32_t since_revision,
                                char *out,
                                size_t out_cap)
{
    if (!api_base_url || !out || out_cap == 0) {
        return false;
    }
    out[0] = '\0';
    size_t base_len = base_url_trimmed_len(api_base_url);
    if (base_len == 0) {
        return false;
    }
    int n = snprintf(out, out_cap, "%.*s/v1/digest?since_revision=%u",
                     (int)base_len, api_base_url, (unsigned)since_revision);
    if (n <= 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* =========================================================================
 * NVS secrets loader (4 keys: wifi_ssid, wifi_pass, api_base_url, api_token)
 * ========================================================================= */

#ifdef ESP_PLATFORM
static bool nvs_read_str_key(nvs_handle_t h, const char *key,
                             char *buf, size_t buf_sz, bool allow_empty)
{
    size_t len = buf_sz;
    esp_err_t err = nvs_get_str(h, key, buf, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND && allow_empty) {
        buf[0] = '\0';
        return true;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "NVS key '%s' read failed: %s", key, esp_err_to_name(err));
        buf[0] = '\0';
        return false;
    }
    if (!allow_empty && buf[0] == '\0') {
        ESP_LOGW(TAG, "NVS key '%s' is empty", key);
        return false;
    }
    return true;
}
#endif

bool wifi_sync_load_config_from_nvs(wifi_sync_config_t *out_cfg)
{
    if (!out_cfg) {
        return false;
    }
    memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->local_digest_path = STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_DIGEST_FILENAME;
    out_cfg->local_state_path = STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_STATE_FILENAME;
    out_cfg->sntp_timeout_ms = 10000u;

#ifdef ESP_PLATFORM
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(WIFI_SYNC_NVS_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open('%s') failed: %s",
                 WIFI_SYNC_NVS_NAMESPACE, esp_err_to_name(err));
        return false;
    }

    bool ok = true;
    ok &= nvs_read_str_key(h, WIFI_SYNC_NVS_KEY_SSID,
                           out_cfg->_buf_wifi_ssid, sizeof(out_cfg->_buf_wifi_ssid), false);
    ok &= nvs_read_str_key(h, WIFI_SYNC_NVS_KEY_PASS,
                           out_cfg->_buf_wifi_password, sizeof(out_cfg->_buf_wifi_password), true);
    ok &= nvs_read_str_key(h, WIFI_SYNC_NVS_KEY_API_URL,
                           out_cfg->_buf_api_base_url, sizeof(out_cfg->_buf_api_base_url), false);
    ok &= nvs_read_str_key(h, WIFI_SYNC_NVS_KEY_API_TOKEN,
                           out_cfg->_buf_api_token, sizeof(out_cfg->_buf_api_token), false);
    nvs_close(h);

    wifi_sync_strip_trailing_slash(out_cfg->_buf_api_base_url);
    if (out_cfg->_buf_api_base_url[0] == '\0') {
        ok = false;
    }

    out_cfg->wifi_ssid = out_cfg->_buf_wifi_ssid;
    out_cfg->wifi_password = out_cfg->_buf_wifi_password;
    out_cfg->api_base_url = out_cfg->_buf_api_base_url;
    out_cfg->api_token = out_cfg->_buf_api_token;
    return ok;
#else
    return false;
#endif
}

/* =========================================================================
 * Internal helpers
 * ========================================================================= */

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

#ifdef ESP_PLATFORM
static void wifi_event_handler(void *arg,
                               esp_event_base_t event_base,
                               int32_t event_id,
                               void *event_data)
{
    wifi_connect_ctx_t *ctx = (wifi_connect_ctx_t *)arg;
    if (!ctx || !ctx->eg) {
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (ctx->retry_count < ctx->max_retries) {
            ctx->retry_count++;
            ESP_LOGW(TAG, "Wi-Fi disconnected, retrying (%d/%d)...",
                     ctx->retry_count, ctx->max_retries);
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(ctx->eg, WIFI_FAIL_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)event_data;
        if (ev) {
            ESP_LOGI(TAG, "Wi-Fi got IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        }
        ctx->retry_count = 0;
        xEventGroupSetBits(ctx->eg, WIFI_CONNECTED_BIT);
    }
}
#endif

static bool wifi_connect_sta(const wifi_sync_config_t *cfg)
{
    if (!cfg || !cfg->wifi_ssid || cfg->wifi_ssid[0] == '\0') {
        return false;
    }
#ifdef ESP_PLATFORM
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(err));
        return false;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(err));
        return false;
    }

    if (!s_sta_netif) {
        s_sta_netif = esp_netif_create_default_wifi_sta();
        if (!s_sta_netif) {
            ESP_LOGE(TAG, "esp_netif_create_default_wifi_sta failed");
            return false;
        }
    }

    ESP_LOGI(TAG,
             "Heap before esp_wifi_init: internal=%u B (largest=%u B), total=%u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG,
                 "esp_wifi_init failed: %s (internal=%u B, largest=%u B)",
                 esp_err_to_name(err),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return false;
    }

    wifi_connect_ctx_t ctx = {
        .eg = xEventGroupCreate(),
        .retry_count = 0,
        .max_retries = WIFI_CONNECT_MAX_RETRIES,
    };
    if (!ctx.eg) {
        esp_wifi_deinit();
        return false;
    }

    esp_event_handler_instance_t wifi_any_inst = NULL;
    esp_event_handler_instance_t ip_got_inst = NULL;
    err = esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, &ctx, &wifi_any_inst);
    if (err == ESP_OK) {
        err = esp_event_handler_instance_register(
            IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, &ctx, &ip_got_inst);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "event handler register failed: %s", esp_err_to_name(err));
        if (wifi_any_inst) {
            esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_any_inst);
        }
        vEventGroupDelete(ctx.eg);
        esp_wifi_deinit();
        return false;
    }

    wifi_config_t sta_cfg;
    memset(&sta_cfg, 0, sizeof(sta_cfg));
    strncpy((char *)sta_cfg.sta.ssid, cfg->wifi_ssid, sizeof(sta_cfg.sta.ssid) - 1);
    if (cfg->wifi_password && cfg->wifi_password[0] != '\0') {
        strncpy((char *)sta_cfg.sta.password, cfg->wifi_password, sizeof(sta_cfg.sta.password) - 1);
        sta_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        sta_cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }
    sta_cfg.sta.pmf_cfg.capable = true;
    sta_cfg.sta.pmf_cfg.required = false;

    bool connected = false;
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err == ESP_OK) {
        EventBits_t bits = xEventGroupWaitBits(
            ctx.eg,
            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdFALSE,
            pdFALSE,
            pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));
        connected = ((bits & WIFI_CONNECTED_BIT) != 0);
        if (!connected) {
            ESP_LOGW(TAG, "Wi-Fi STA connect failed or timed out for SSID '%s'", cfg->wifi_ssid);
        }
    } else {
        ESP_LOGE(TAG, "Wi-Fi STA start failed: %s", esp_err_to_name(err));
    }

    esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_got_inst);
    esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_any_inst);
    vEventGroupDelete(ctx.eg);

    if (!connected) {
        esp_wifi_stop();
        esp_wifi_deinit();
    }
    return connected;
#else
    return false; /* Host build does not open real Wi-Fi radio */
#endif
}

static bool sync_sntp_time(const wifi_sync_config_t *cfg)
{
#ifdef ESP_PLATFORM
    setenv("TZ", "JST-9", 1);
    tzset();

    if (esp_sntp_enabled()) {
        esp_sntp_stop();
    }
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();

    uint32_t timeout_ms = (cfg && cfg->sntp_timeout_ms > 0) ? cfg->sntp_timeout_ms : 10000u;
    const uint32_t step_ms = 200u;
    uint32_t waited_ms = 0;
    bool synced = false;

    while (waited_ms <= timeout_ms) {
        time_t now = time(NULL);
        struct tm tm_info;
        localtime_r(&now, &tm_info);
        if ((tm_info.tm_year + 1900) >= 2025) {
            synced = true;
            ESP_LOGI(TAG, "SNTP synced (JST): %04d-%02d-%02d %02d:%02d:%02d",
                     tm_info.tm_year + 1900, tm_info.tm_mon + 1, tm_info.tm_mday,
                     tm_info.tm_hour, tm_info.tm_min, tm_info.tm_sec);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(step_ms));
        waited_ms += step_ms;
    }

    esp_sntp_stop();
    if (!synced) {
        ESP_LOGW(TAG, "SNTP timed out after %u ms", (unsigned)timeout_ms);
    }
    return synced;
#else
    (void)cfg;
    return false;
#endif
}

static bool api_upload_device_state(const wifi_sync_config_t *cfg,
                                    device_state_t *state,
                                    bool *out_conflict)
{
    if (!cfg || !cfg->api_base_url || cfg->api_base_url[0] == '\0' ||
        !cfg->api_token || cfg->api_token[0] == '\0' || !state) {
        return false;
    }
    if (out_conflict) {
        *out_conflict = false;
    }

    format_utc_rfc3339(state->updated_at, sizeof(state->updated_at));

    if (cfg->local_state_path) {
        storage_save_state_file(cfg->local_state_path, state);
    }

    const size_t cap = 65536u;
    char *payload = (char *)wifi_sync_alloc(cap);
    if (!payload) {
        return false;
    }
    size_t len = storage_serialize_device_state_json(state, payload, cap);
    if (len == 0) {
        wifi_sync_free(payload);
        return false;
    }

    bool ok = false;
#ifdef ESP_PLATFORM
    char url[320];
    if (wifi_sync_build_state_url(cfg->api_base_url, url, sizeof(url))) {
        size_t auth_cap = strlen(cfg->api_token) + 16u;
        char *auth_hdr = (char *)wifi_sync_alloc(auth_cap);
        if (auth_hdr) {
            snprintf(auth_hdr, auth_cap, "Bearer %s", cfg->api_token);

            esp_http_client_config_t http_cfg = {
                .url = url,
                .method = HTTP_METHOD_PUT,
                .crt_bundle_attach = esp_crt_bundle_attach,
                .timeout_ms = 20000,
                .buffer_size = 2048,
                .buffer_size_tx = 2048,
            };
            esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
            if (client) {
                esp_http_client_set_header(client, "Authorization", auth_hdr);
                esp_http_client_set_header(client, "Content-Type", "application/json");
                esp_err_t err = esp_http_client_open(client, (int)len);
                if (err == ESP_OK) {
                    size_t sent = 0;
                    bool write_ok = true;
                    while (sent < len) {
                        int w = esp_http_client_write(client, payload + sent, (int)(len - sent));
                        if (w <= 0) {
                            write_ok = false;
                            break;
                        }
                        sent += (size_t)w;
                    }
                    if (write_ok && esp_http_client_fetch_headers(client) >= 0) {
                        int status = esp_http_client_get_status_code(client);
                        if (status == 200) {
                            ok = true;
                            ESP_LOGI(TAG, "Uploaded device_state.json (%u bytes) to Sync API",
                                     (unsigned)len);
                        } else if (status == 409) {
                            if (out_conflict) {
                                *out_conflict = true;
                            }
                            ESP_LOGW(TAG, "Sync API state upload conflict (HTTP 409)");
                        } else {
                            ESP_LOGE(TAG, "Sync API state upload failed: HTTP %d", status);
                        }
                    }
                    esp_http_client_close(client);
                } else {
                    ESP_LOGE(TAG, "Sync API state HTTP open failed: %s", esp_err_to_name(err));
                }
                esp_http_client_cleanup(client);
            }
            wifi_sync_free(auth_hdr);
        }
    }
#endif

    wifi_sync_free(payload);
    return ok;
}

static bool api_download_digest(const wifi_sync_config_t *cfg,
                                digest_doc_t *digest,
                                device_state_t *state,
                                layout_cache_t *layout_cache,
                                bool *out_not_modified)
{
    if (out_not_modified) {
        *out_not_modified = false;
    }
    if (!cfg || !cfg->api_base_url || cfg->api_base_url[0] == '\0' ||
        !cfg->api_token || cfg->api_token[0] == '\0' || !digest || !state) {
        return false;
    }

#ifdef ESP_PLATFORM
    const char *dst_path = cfg->local_digest_path
        ? cfg->local_digest_path
        : (STORAGE_DEFAULT_MOUNT_POINT "/" STORAGE_DIGEST_FILENAME);

    char tmp_path[256];
    int tmp_len = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path);
    if (tmp_len <= 0 || (size_t)tmp_len >= sizeof(tmp_path)) {
        return false;
    }

    char url[320];
    if (!wifi_sync_build_digest_url(cfg->api_base_url, digest->revision, url, sizeof(url))) {
        return false;
    }

    size_t auth_cap = strlen(cfg->api_token) + 16u;
    char *auth_hdr = (char *)wifi_sync_alloc(auth_cap);
    char *chunk = (char *)wifi_sync_alloc(2048u);
    if (!auth_hdr || !chunk) {
        wifi_sync_free(auth_hdr);
        wifi_sync_free(chunk);
        return false;
    }
    snprintf(auth_hdr, auth_cap, "Bearer %s", cfg->api_token);

    bool downloaded = false;
    esp_http_client_config_t http_cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (client) {
        esp_http_client_set_header(client, "Authorization", auth_hdr);
        esp_err_t err = esp_http_client_open(client, 0);
        if (err == ESP_OK) {
            if (esp_http_client_fetch_headers(client) >= 0) {
                int status = esp_http_client_get_status_code(client);
                if (status == 304) {
                    if (out_not_modified) {
                        *out_not_modified = true;
                    }
                    ESP_LOGI(TAG, "Digest already up to date (HTTP 304, rev=%u)",
                             (unsigned)digest->revision);
                } else if (status == 200) {
                    FILE *fp = fopen(tmp_path, "wb");
                    if (fp) {
                        size_t total = 0;
                        bool write_ok = true;
                        for (;;) {
                            int r = esp_http_client_read(client, chunk, 2048);
                            if (r < 0) {
                                write_ok = false;
                                break;
                            }
                            if (r == 0) {
                                break;
                            }
                            if (fwrite(chunk, 1, (size_t)r, fp) != (size_t)r) {
                                write_ok = false;
                                break;
                            }
                            total += (size_t)r;
                        }
                        if (fclose(fp) != 0) {
                            write_ok = false;
                        }
                        if (write_ok && total > 0) {
                            if (rename(tmp_path, dst_path) != 0) {
                                remove(dst_path);
                                if (rename(tmp_path, dst_path) == 0) {
                                    downloaded = true;
                                } else {
                                    remove(tmp_path);
                                }
                            } else {
                                downloaded = true;
                            }
                            if (downloaded) {
                                ESP_LOGI(TAG, "Downloaded digest_latest.json (%u bytes)",
                                         (unsigned)total);
                            }
                        } else {
                            remove(tmp_path);
                            ESP_LOGE(TAG, "Failed writing digest tmp file");
                        }
                    } else {
                        ESP_LOGE(TAG, "Failed to open %s for write", tmp_path);
                    }
                } else {
                    ESP_LOGE(TAG, "Sync API digest download failed: HTTP %d", status);
                }
            }
            esp_http_client_close(client);
        } else {
            ESP_LOGE(TAG, "Sync API digest HTTP open failed: %s", esp_err_to_name(err));
        }
        esp_http_client_cleanup(client);
    }

    wifi_sync_free(auth_hdr);
    wifi_sync_free(chunk);

    if (!downloaded) {
        return false;
    }

    if (!storage_load_digest_file(dst_path, digest, layout_cache)) {
        ESP_LOGE(TAG, "Downloaded digest failed JSON parse");
        return false;
    }

    strncpy(state->edition, digest->edition, sizeof(state->edition) - 1);
    state->edition[sizeof(state->edition) - 1] = '\0';
    state->base_revision = digest->revision;
    if (cfg->local_state_path) {
        storage_save_state_file(cfg->local_state_path, state);
    }
    return true;
#else
    (void)layout_cache;
    return false;
#endif
}

/* =========================================================================
 * Public sync entrypoints
 * ========================================================================= */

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

    if (state->dirty) {
        res.state_uploaded = api_upload_device_state(cfg, state, &res.conflict_detected);
        if (res.state_uploaded) {
            state->dirty = false;
            if (cfg->local_state_path) {
                storage_save_state_file(cfg->local_state_path, state);
            }
        }
    }

    res.digest_downloaded = api_download_digest(
        cfg, digest, state, layout_cache, &res.digest_not_modified);

#ifdef ESP_PLATFORM
    /* Always tear down Wi-Fi cleanly before returning to preserve battery */
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();
#endif

    return res;
}

void wifi_sync_enter_deep_sleep(uint64_t sleep_seconds)
{
#ifdef ESP_PLATFORM
    rtc_gpio_pullup_en(GPIO_NUM_0);
    rtc_gpio_pulldown_dis(GPIO_NUM_0);
    esp_sleep_enable_ext0_wakeup(GPIO_NUM_0, 0);
    esp_sleep_enable_timer_wakeup(sleep_seconds * 1000000ULL);
    ESP_LOGI(TAG, "Entering deep sleep for %llu s", (unsigned long long)sleep_seconds);
    esp_deep_sleep_start();
#else
    (void)sleep_seconds;
#endif
}
