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
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(0, 4, 5), 28800ULL);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(-100, 4, 5), 28800ULL);
}

static void test_jst_sleep_before_and_after_target(void)
{
    /* 03:00:00 JST -> 1h 05m (3900 s) until 04:05 JST */
    int64_t t_0300 = utc_from_jst_hms(3, 0, 0);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_0300, 4, 5), 3900ULL);

    /* 04:10:00 JST -> already past 04:05 JST -> 23h 55m (86100 s) */
    int64_t t_0410 = utc_from_jst_hms(4, 10, 0);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_0410, 4, 5), 86100ULL);

    /* 23:05:00 JST -> wraps across midnight -> 5h 00m (18000 s) */
    int64_t t_2305 = utc_from_jst_hms(23, 5, 0);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_2305, 4, 5), 18000ULL);
}

static void test_jst_sleep_min_guard_300s(void)
{
    /* 04:00:00 JST -> exactly 300 s until 04:05 JST -> allowed (not wrapped) */
    int64_t t_0400 = utc_from_jst_hms(4, 0, 0);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_0400, 4, 5), 300ULL);

    /* 04:00:01 JST -> 299 s < 300 s guard -> wraps to next day (86400 + 299 = 86699 s) */
    int64_t t_040001 = utc_from_jst_hms(4, 0, 1);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_040001, 4, 5), 86699ULL);

    /* 04:05:00 JST -> delta == 0 < 300 s -> wraps to next day (86400 s) */
    int64_t t_0405 = utc_from_jst_hms(4, 5, 0);
    ASSERT_EQ(wifi_sync_seconds_until_next_jst(t_0405, 4, 5), 86400ULL);
}

static void test_extract_json_string_oauth_token(void)
{
    char tok[128];

    /* Standard Google OAuth2 token response with whitespace/newlines */
    const char *resp =
        "{\n"
        "  \"access_token\" : \"ya29.a0AfH6SM_test-token/123\",\n"
        "  \"expires_in\": 3599,\n"
        "  \"scope\": \"https://www.googleapis.com/auth/drive.file\",\n"
        "  \"token_type\" : \"Bearer\"\n"
        "}";
    ASSERT_TRUE(wifi_sync_extract_json_string(resp, "access_token", tok, sizeof(tok)));
    ASSERT_STR_EQ(tok, "ya29.a0AfH6SM_test-token/123");

    ASSERT_TRUE(wifi_sync_extract_json_string(resp, "token_type", tok, sizeof(tok)));
    ASSERT_STR_EQ(tok, "Bearer");
}

static void test_extract_json_string_escapes_and_decoy(void)
{
    char out[128];

    /* Key name embedded inside another string value must be ignored; escapes decoded */
    const char *json =
        "{"
        "\"note\": \"fake \\\"access_token\\\": \\\"wrong\\\"\","
        "\"access_token\": \"a\\/b\\\\c\\u0041\\n\\t\\\"ok\\\"\""
        "}";
    ASSERT_TRUE(wifi_sync_extract_json_string(json, "access_token", out, sizeof(out)));
    ASSERT_STR_EQ(out, "a/b\\cA\n\t\"ok\"");
}

static void test_extract_json_string_errors(void)
{
    char out[16];
    const char *json = "{\"expires_in\": 3599, \"access_token\": \"0123456789abcdef0123\"}";

    /* Missing key */
    ASSERT_TRUE(!wifi_sync_extract_json_string(json, "refresh_token", out, sizeof(out)));
    /* Non-string value */
    ASSERT_TRUE(!wifi_sync_extract_json_string(json, "expires_in", out, sizeof(out)));
    /* Output buffer too small */
    ASSERT_TRUE(!wifi_sync_extract_json_string(json, "access_token", out, sizeof(out)));
    ASSERT_STR_EQ(out, "");
    /* NULL arguments */
    ASSERT_TRUE(!wifi_sync_extract_json_string(NULL, "access_token", out, sizeof(out)));
    ASSERT_TRUE(!wifi_sync_extract_json_string(json, NULL, out, sizeof(out)));
    ASSERT_TRUE(!wifi_sync_extract_json_string(json, "access_token", NULL, 16));
}

void run_wifi_sync_tests(void)
{
    RUN_TEST(test_jst_sleep_unsynced_fallback);
    RUN_TEST(test_jst_sleep_before_and_after_target);
    RUN_TEST(test_jst_sleep_min_guard_300s);
    RUN_TEST(test_extract_json_string_oauth_token);
    RUN_TEST(test_extract_json_string_escapes_and_decoy);
    RUN_TEST(test_extract_json_string_errors);
}
