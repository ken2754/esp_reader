#include "test_harness.h"
#include "wifi_sync.h"

/* Helper: build a UTC epoch corresponding to a given JST wall-clock HH:MM:SS on a fixed day.
 * Base: 2026-06-01T00:00:00Z = 1780272000 (divisible by 86400).
 * JST = UTC + 9h, so UTC = base + jst_sec - 9*3600. */
static int64_t utc_from_jst_hms(int h, int m, int s)
{
    const int64_t k_base_utc_day = 1780272000LL; /* 2026-06-01 00:00:00 UTC */
    const int64_t k_jst_offset = 9LL * 3600LL;
    return k_base_utc_day + (int64_t)h * 3600LL + (int64_t)m * 60LL + (int64_t)s - k_jst_offset;
}

static void test_jst_sleep_unsynced_fallback(void)
{
    /* Unsynced time (<= 0) returns 8-hour fallback (28800 s) */
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(0, 4, 30), 28800ULL);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(-100, 4, 30), 28800ULL);
}

static void test_jst_sleep_before_and_after_target_0430(void)
{
    /* 03:00:00 JST -> 1h 30m (5400 s) until 04:30 JST */
    int64_t t_0300 = utc_from_jst_hms(3, 0, 0);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_0300, 4, 30), 5400ULL);

    /* 04:35:00 JST -> already past 04:30 JST -> 23h 55m (86100 s) */
    int64_t t_0435 = utc_from_jst_hms(4, 35, 0);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_0435, 4, 30), 86100ULL);

    /* 23:30:00 JST -> wraps across midnight -> 5h 00m (18000 s) */
    int64_t t_2330 = utc_from_jst_hms(23, 30, 0);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_2330, 4, 30), 18000ULL);
}

static void test_jst_sleep_min_guard_300s(void)
{
    /* 04:25:00 JST -> exactly 300 s until 04:30 JST -> allowed (not wrapped) */
    int64_t t_0425 = utc_from_jst_hms(4, 25, 0);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_0425, 4, 30), 300ULL);

    /* 04:25:01 JST -> 299 s < 300 s guard -> wraps to next day (86400 + 299 = 86699 s) */
    int64_t t_042501 = utc_from_jst_hms(4, 25, 1);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_042501, 4, 30), 86699ULL);

    /* 04:30:00 JST -> delta == 0 < 300 s -> wraps to next day (86400 s) */
    int64_t t_0430 = utc_from_jst_hms(4, 30, 0);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_0430, 4, 30), 86400ULL);
}

static void test_api_url_builders_and_trailing_slash(void)
{
    char buf[128];

    /* Strip trailing slashes in place */
    strcpy(buf, "https://esp-reader-sync-abc.a.run.app///");
    wifi_sync_strip_trailing_slash(buf);
    ASSERT_STR_EQ(buf, "https://esp-reader-sync-abc.a.run.app");

    /* PUT /v1/state URL with and without trailing slash */
    ASSERT_TRUE(wifi_sync_build_state_url("https://esp-reader-sync-abc.a.run.app/", buf, sizeof(buf)));
    ASSERT_STR_EQ(buf, "https://esp-reader-sync-abc.a.run.app/v1/state");

    ASSERT_TRUE(wifi_sync_build_state_url("https://esp-reader-sync-abc.a.run.app", buf, sizeof(buf)));
    ASSERT_STR_EQ(buf, "https://esp-reader-sync-abc.a.run.app/v1/state");

    /* GET /v1/digest?since_revision=<rev> URL */
    ASSERT_TRUE(wifi_sync_build_digest_url("https://esp-reader-sync-abc.a.run.app/", 0, buf, sizeof(buf)));
    ASSERT_STR_EQ(buf, "https://esp-reader-sync-abc.a.run.app/v1/digest?since_revision=0");

    ASSERT_TRUE(wifi_sync_build_digest_url("https://esp-reader-sync-abc.a.run.app", 42, buf, sizeof(buf)));
    ASSERT_STR_EQ(buf, "https://esp-reader-sync-abc.a.run.app/v1/digest?since_revision=42");

    /* Error cases: NULL, empty, slashes-only, buffer too small */
    char tiny[12];
    ASSERT_TRUE(!wifi_sync_build_state_url(NULL, buf, sizeof(buf)));
    ASSERT_TRUE(!wifi_sync_build_state_url("", buf, sizeof(buf)));
    ASSERT_TRUE(!wifi_sync_build_state_url("///", buf, sizeof(buf)));
    ASSERT_TRUE(!wifi_sync_build_state_url("https://example.com", tiny, sizeof(tiny)));
    ASSERT_TRUE(!wifi_sync_build_digest_url("https://example.com", 1, tiny, sizeof(tiny)));
}

static void test_nvs_keys_and_host_load_defaults(void)
{
    /* Verify all 4 NVS keys obey ESP-IDF's <= 15 char limit */
    ASSERT_TRUE(strlen(WIFI_SYNC_NVS_KEY_SSID) <= 15u);
    ASSERT_TRUE(strlen(WIFI_SYNC_NVS_KEY_PASS) <= 15u);
    ASSERT_TRUE(strlen(WIFI_SYNC_NVS_KEY_API_URL) <= 15u);
    ASSERT_TRUE(strlen(WIFI_SYNC_NVS_KEY_API_TOKEN) <= 15u);

    /* Host build returns false on NVS load while populating default local paths */
    wifi_sync_config_t cfg;
    ASSERT_TRUE(!wifi_sync_load_config_from_nvs(&cfg));
    ASSERT_TRUE(cfg.local_digest_path != NULL);
    ASSERT_TRUE(cfg.local_state_path != NULL);
    ASSERT_EQ(cfg.sntp_timeout_ms, 10000u);
}

void run_wifi_sync_tests(void)
{
    RUN_TEST(test_jst_sleep_unsynced_fallback);
    RUN_TEST(test_jst_sleep_before_and_after_target_0430);
    RUN_TEST(test_jst_sleep_min_guard_300s);
    RUN_TEST(test_api_url_builders_and_trailing_slash);
    RUN_TEST(test_nvs_keys_and_host_load_defaults);
}
