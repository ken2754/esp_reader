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
        target_min_jst = 5;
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

static int hex_digit_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static void append_byte_checked(char *out, size_t out_sz, size_t *pos,
                                char b, bool *overflowed)
{
    if (!out || out_sz == 0) {
        return;
    }
    if (*pos + 1 < out_sz) {
        out[*pos] = b;
        (*pos)++;
    } else if (overflowed) {
        *overflowed = true;
    }
}

static void append_utf8_bmp(char *out, size_t out_sz, size_t *pos,
                            uint32_t cp, bool *overflowed)
{
    if (cp <= 0x7Fu) {
        append_byte_checked(out, out_sz, pos, (char)cp, overflowed);
    } else if (cp <= 0x7FFu) {
        append_byte_checked(out, out_sz, pos, (char)(0xC0u | (cp >> 6)), overflowed);
        append_byte_checked(out, out_sz, pos, (char)(0x80u | (cp & 0x3Fu)), overflowed);
    } else {
        append_byte_checked(out, out_sz, pos, (char)(0xE0u | (cp >> 12)), overflowed);
        append_byte_checked(out, out_sz, pos, (char)(0x80u | ((cp >> 6) & 0x3Fu)), overflowed);
        append_byte_checked(out, out_sz, pos, (char)(0x80u | (cp & 0x3Fu)), overflowed);
    }
}

static bool parse_json_quoted_string(const char **cursor,
                                     char *out,
                                     size_t out_sz,
                                     bool *overflowed)
{
    const char *p = *cursor;
    size_t pos = 0;
    if (overflowed) {
        *overflowed = false;
    }
    if (*p != '"') {
        return false;
    }
    p++; /* skip opening quote */

    while (*p != '\0') {
        if (*p == '"') {
            if (out && out_sz > 0) {
                out[pos] = '\0';
            }
            *cursor = p + 1;
            return true;
        }
        if (*p == '\\') {
            p++;
            if (*p == '\0') {
                return false;
            }
            switch (*p) {
                case '"':  append_byte_checked(out, out_sz, &pos, '"', overflowed); break;
                case '\\': append_byte_checked(out, out_sz, &pos, '\\', overflowed); break;
                case '/':  append_byte_checked(out, out_sz, &pos, '/', overflowed); break;
                case 'b':  append_byte_checked(out, out_sz, &pos, '\b', overflowed); break;
                case 'f':  append_byte_checked(out, out_sz, &pos, '\f', overflowed); break;
                case 'n':  append_byte_checked(out, out_sz, &pos, '\n', overflowed); break;
                case 'r':  append_byte_checked(out, out_sz, &pos, '\r', overflowed); break;
                case 't':  append_byte_checked(out, out_sz, &pos, '\t', overflowed); break;
                case 'u': {
                    int h0 = hex_digit_value(p[1]);
                    int h1 = (h0 >= 0) ? hex_digit_value(p[2]) : -1;
                    int h2 = (h1 >= 0) ? hex_digit_value(p[3]) : -1;
                    int h3 = (h2 >= 0) ? hex_digit_value(p[4]) : -1;
                    if (h3 < 0) {
                        return false;
                    }
                    uint32_t cp = ((uint32_t)h0 << 12) | ((uint32_t)h1 << 8) |
                                  ((uint32_t)h2 << 4) | (uint32_t)h3;
                    append_utf8_bmp(out, out_sz, &pos, cp, overflowed);
                    p += 4;
                    break;
                }
                default:
                    return false;
            }
            p++;
        } else {
            append_byte_checked(out, out_sz, &pos, *p, overflowed);
            p++;
        }
    }
    return false; /* unterminated string */
}

static const char *skip_json_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return p;
}

bool wifi_sync_extract_json_string(const char *json,
                                   const char *key,
                                   char *out,
                                   size_t out_sz)
{
    if (!json || !key || key[0] == '\0' || !out || out_sz == 0) {
        return false;
    }
    out[0] = '\0';

    const char *p = json;
    while (*p != '\0') {
        if (*p == '"') {
            char cand_key[128];
            bool key_overflow = false;
            if (!parse_json_quoted_string(&p, cand_key, sizeof(cand_key), &key_overflow)) {
                return false;
            }
            p = skip_json_ws(p);
            if (*p == ':') {
                p = skip_json_ws(p + 1);
                if (!key_overflow && strcmp(cand_key, key) == 0) {
                    if (*p != '"') {
                        return false;
                    }
                    bool val_overflow = false;
                    if (!parse_json_quoted_string(&p, out, out_sz, &val_overflow) || val_overflow) {
                        out[0] = '\0';
                        return false;
                    }
                    return true;
                }
            }
        } else {
            p++;
        }
    }
    return false;
}

/* =========================================================================
 * NVS secrets loader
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
    ok &= nvs_read_str_key(h, WIFI_SYNC_NVS_KEY_OAUTH_CID,
                           out_cfg->_buf_oauth_client_id, sizeof(out_cfg->_buf_oauth_client_id), false);
    ok &= nvs_read_str_key(h, WIFI_SYNC_NVS_KEY_OAUTH_CSEC,
                           out_cfg->_buf_oauth_client_secret, sizeof(out_cfg->_buf_oauth_client_secret), false);
    ok &= nvs_read_str_key(h, WIFI_SYNC_NVS_KEY_OAUTH_RTOK,
                           out_cfg->_buf_oauth_refresh_token, sizeof(out_cfg->_buf_oauth_refresh_token), false);
    ok &= nvs_read_str_key(h, WIFI_SYNC_NVS_KEY_DIGEST_ID,
                           out_cfg->_buf_drive_digest_id, sizeof(out_cfg->_buf_drive_digest_id), false);
    ok &= nvs_read_str_key(h, WIFI_SYNC_NVS_KEY_STATE_ID,
                           out_cfg->_buf_drive_state_id, sizeof(out_cfg->_buf_drive_state_id), false);
    nvs_close(h);

    out_cfg->wifi_ssid = out_cfg->_buf_wifi_ssid;
    out_cfg->wifi_password = out_cfg->_buf_wifi_password;
    out_cfg->oauth_client_id = out_cfg->_buf_oauth_client_id;
    out_cfg->oauth_client_secret = out_cfg->_buf_oauth_client_secret;
    out_cfg->oauth_refresh_token = out_cfg->_buf_oauth_refresh_token;
    out_cfg->drive_digest_id = out_cfg->_buf_drive_digest_id;
    out_cfg->drive_state_id = out_cfg->_buf_drive_state_id;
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
static size_t url_encode_component(const char *src, char *dst, size_t dst_cap)
{
    static const char k_hex[] = "0123456789ABCDEF";
    if (!src || !dst || dst_cap == 0) {
        return 0;
    }
    size_t pos = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p != '\0'; p++) {
        unsigned char c = *p;
        bool unreserved = (c >= 'A' && c <= 'Z') ||
                          (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') ||
                          c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved) {
            if (pos + 1 >= dst_cap) {
                dst[0] = '\0';
                return 0;
            }
            dst[pos++] = (char)c;
        } else {
            if (pos + 3 >= dst_cap) {
                dst[0] = '\0';
                return 0;
            }
            dst[pos++] = '%';
            dst[pos++] = k_hex[(c >> 4) & 0x0Fu];
            dst[pos++] = k_hex[c & 0x0Fu];
        }
    }
    dst[pos] = '\0';
    return pos;
}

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

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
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

static bool oauth2_fetch_access_token(const wifi_sync_config_t *cfg,
                                      char *out_token,
                                      size_t out_cap)
{
    if (!cfg || !cfg->oauth_client_id || cfg->oauth_client_id[0] == '\0' ||
        !cfg->oauth_client_secret || cfg->oauth_client_secret[0] == '\0' ||
        !cfg->oauth_refresh_token || cfg->oauth_refresh_token[0] == '\0' ||
        !out_token || out_cap == 0) {
        return false;
    }
    out_token[0] = '\0';

#ifdef ESP_PLATFORM
    char *enc_cid = (char *)malloc(512u);
    char *enc_csec = (char *)malloc(384u);
    char *enc_rtok = (char *)malloc(1536u);
    char *post_body = (char *)malloc(2560u);
    char *resp_buf = (char *)malloc(4096u);
    if (!enc_cid || !enc_csec || !enc_rtok || !post_body || !resp_buf) {
        free(enc_cid);
        free(enc_csec);
        free(enc_rtok);
        free(post_body);
        free(resp_buf);
        return false;
    }

    bool ok = false;
    if (url_encode_component(cfg->oauth_client_id, enc_cid, 512u) > 0 &&
        url_encode_component(cfg->oauth_client_secret, enc_csec, 384u) > 0 &&
        url_encode_component(cfg->oauth_refresh_token, enc_rtok, 1536u) > 0) {
        int body_len = snprintf(
            post_body, 2560u,
            "client_id=%s&client_secret=%s&refresh_token=%s&grant_type=refresh_token",
            enc_cid, enc_csec, enc_rtok);
        if (body_len > 0 && body_len < 2560) {
            esp_http_client_config_t http_cfg = {
                .url = "https://oauth2.googleapis.com/token",
                .method = HTTP_METHOD_POST,
                .crt_bundle_attach = esp_crt_bundle_attach,
                .timeout_ms = 20000,
                .buffer_size = 2048,
                .buffer_size_tx = 2048,
            };
            esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
            if (client) {
                esp_http_client_set_header(client, "Content-Type",
                                           "application/x-www-form-urlencoded");
                esp_err_t err = esp_http_client_open(client, body_len);
                if (err == ESP_OK) {
                    int written = esp_http_client_write(client, post_body, body_len);
                    if (written == body_len && esp_http_client_fetch_headers(client) >= 0) {
                        int status = esp_http_client_get_status_code(client);
                        size_t total = 0;
                        while (total + 1 < 4096u) {
                            int r = esp_http_client_read(client, resp_buf + total,
                                                         (int)(4096u - 1u - total));
                            if (r <= 0) {
                                break;
                            }
                            total += (size_t)r;
                        }
                        resp_buf[total] = '\0';
                        if (status == 200) {
                            ok = wifi_sync_extract_json_string(
                                resp_buf, "access_token", out_token, out_cap);
                            if (!ok) {
                                ESP_LOGE(TAG, "OAuth2 response missing access_token");
                            }
                        } else {
                            ESP_LOGE(TAG, "OAuth2 token refresh failed: HTTP %d", status);
                        }
                    }
                    esp_http_client_close(client);
                } else {
                    ESP_LOGE(TAG, "OAuth2 HTTP open failed: %s", esp_err_to_name(err));
                }
                esp_http_client_cleanup(client);
            }
        }
    }

    free(enc_cid);
    free(enc_csec);
    free(enc_rtok);
    free(post_body);
    free(resp_buf);
    return ok;
#else
    return false;
#endif
}

static bool drive_upload_device_state(const wifi_sync_config_t *cfg,
                                      const char *access_token,
                                      device_state_t *state,
                                      bool *out_conflict)
{
    if (!cfg || !cfg->drive_state_id || cfg->drive_state_id[0] == '\0' ||
        !access_token || access_token[0] == '\0' || !state) {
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
    char *payload = (char *)malloc(cap);
    if (!payload) {
        return false;
    }
    size_t len = storage_serialize_device_state_json(state, payload, cap);
    if (len == 0) {
        free(payload);
        return false;
    }

    bool ok = false;
#ifdef ESP_PLATFORM
    char url[256];
    int url_len = snprintf(
        url, sizeof(url),
        "https://www.googleapis.com/upload/drive/v3/files/%s?uploadType=media",
        cfg->drive_state_id);

    size_t auth_cap = strlen(access_token) + 16u;
    char *auth_hdr = (char *)malloc(auth_cap);
    if (url_len > 0 && (size_t)url_len < sizeof(url) && auth_hdr) {
        snprintf(auth_hdr, auth_cap, "Bearer %s", access_token);

        esp_http_client_config_t http_cfg = {
            .url = url,
            .method = HTTP_METHOD_PATCH,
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
                        ESP_LOGI(TAG, "Uploaded device_state.json (%u bytes) to Drive",
                                 (unsigned)len);
                    } else if (status == 412) {
                        if (out_conflict) {
                            *out_conflict = true;
                        }
                        ESP_LOGW(TAG, "Drive state upload conflict (HTTP 412)");
                    } else if (status == 404) {
                        ESP_LOGE(TAG,
                                 "Drive state upload failed: HTTP 404 (check NVS drv_state_id '%s' "
                                 "and ensure OAuth2 refresh token uses full 'drive' scope, not 'drive.file')",
                                 cfg->drive_state_id);
                    } else {
                        ESP_LOGE(TAG, "Drive state upload failed: HTTP %d", status);
                    }
                }
                esp_http_client_close(client);
            } else {
                ESP_LOGE(TAG, "Drive upload HTTP open failed: %s", esp_err_to_name(err));
            }
            esp_http_client_cleanup(client);
        }
    }
    free(auth_hdr);
#endif

    free(payload);
    return ok;
}

static bool drive_download_digest(const wifi_sync_config_t *cfg,
                                  const char *access_token,
                                  digest_doc_t *digest,
                                  device_state_t *state,
                                  layout_cache_t *layout_cache)
{
    if (!cfg || !cfg->drive_digest_id || cfg->drive_digest_id[0] == '\0' ||
        !access_token || access_token[0] == '\0' || !digest || !state) {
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

    char url[256];
    int url_len = snprintf(
        url, sizeof(url),
        "https://www.googleapis.com/drive/v3/files/%s?alt=media",
        cfg->drive_digest_id);
    if (url_len <= 0 || (size_t)url_len >= sizeof(url)) {
        return false;
    }

    size_t auth_cap = strlen(access_token) + 16u;
    char *auth_hdr = (char *)malloc(auth_cap);
    char *chunk = (char *)malloc(2048u);
    if (!auth_hdr || !chunk) {
        free(auth_hdr);
        free(chunk);
        return false;
    }
    snprintf(auth_hdr, auth_cap, "Bearer %s", access_token);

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
                if (status == 200) {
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
                } else if (status == 404) {
                    ESP_LOGE(TAG,
                             "Drive digest download failed: HTTP 404 (check NVS drv_digest_id '%s' "
                             "and ensure OAuth2 refresh token uses full 'drive' scope, not 'drive.file')",
                             cfg->drive_digest_id);
                } else {
                    ESP_LOGE(TAG, "Drive digest download failed: HTTP %d", status);
                }
            }
            esp_http_client_close(client);
        } else {
            ESP_LOGE(TAG, "Drive download HTTP open failed: %s", esp_err_to_name(err));
        }
        esp_http_client_cleanup(client);
    }

    free(auth_hdr);
    free(chunk);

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

    char *access_token = (char *)malloc(1024u);
    if (access_token && oauth2_fetch_access_token(cfg, access_token, 1024u)) {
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
    free(access_token);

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
