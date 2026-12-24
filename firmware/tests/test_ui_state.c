#include "test_harness.h"
#include "epd_hal.h"
#include "font_renderer.h"
#include "layout_engine.h"
#include "storage.h"
#include "ui_state.h"

static const char *SAMPLE_DIGEST_JSON =
"{\n"
"  \"schema_version\": 1,\n"
"  \"edition\": \"2026-12-23-morning\",\n"
"  \"generated_at\": \"2026-12-23T06:00:00Z\",\n"
"  \"revision\": 3,\n"
"  \"articles\": [\n"
"    {\n"
"      \"id\": \"news_0001\",\n"
"      \"channel\": \"news\",\n"
"      \"category\": \"maker\",\n"
"      \"source\": \"Tech JP\",\n"
"      \"title\": \"ESP32-S3電子ペーパー新ファームウェア公開\",\n"
"      \"lead\": \"1bpp専用設計により高速な部分書き換えを実現しました。\",\n"
"      \"paragraphs\": [\n"
"        \"第一段落：夜間にWi-Fiで最新ダイジェストを同期し、日中は完全オフラインで快適に閲覧できます。\",\n"
"        \"第二段落：スターを付けた記事は次回のバッチ実行でトピック監視に反映されます。\",\n"
"        \"第三段落：縦横切替や文字サイズ変更も端末内で瞬時に再レイアウトされます。\"\n"
"      ],\n"
"      \"url\": \"https://example.com/news/1\",\n"
"      \"tags\": [\"esp32\", \"epaper\"],\n"
"      \"edition\": \"2026-12-23-morning\"\n"
"    },\n"
"    {\n"
"      \"id\": \"news_0002\",\n"
"      \"channel\": \"news\",\n"
"      \"category\": \"ai_google\",\n"
"      \"source\": \"Cloud Weekly\",\n"
"      \"title\": \"Cloud Run Sync APIで軽量同期\",\n"
"      \"lead\": \"GCSとBearerトークンだけでステートレスに運用する構成です。\",\n"
"      \"paragraphs\": [\n"
"        \"データベースを持たず、JSONファイルのみで同期を完結させます。\"\n"
"      ],\n"
"      \"url\": \"https://example.com/news/2\",\n"
"      \"tags\": [\"cloud-run\"],\n"
"      \"edition\": \"2026-12-23-morning\"\n"
"    }\n"
"  ]\n"
"}\n";

static void test_ui_state_transitions_and_star_partial_refresh(void)
{
    digest_doc_t digest;
    digest_doc_init(&digest);
    layout_cache_t cache;
    layout_cache_init(&cache);
    device_state_t state;
    device_state_init_default(&state);
    epd_hal_t epd;
    font_renderer_t font;

    ASSERT_TRUE(epd_hal_init(&epd));
    font_renderer_init(&font, NULL, NULL);
    ASSERT_TRUE(storage_parse_digest_json(SAMPLE_DIGEST_JSON, strlen(SAMPLE_DIGEST_JSON),
                                          &digest, &cache));

    ui_ctx_t ui;
    ASSERT_TRUE(ui_init(&ui, &digest, &state, &epd, &font, &cache));
    ASSERT_EQ(ui.screen, UI_SCREEN_LIST);
    ASSERT_EQ(ui.selected_index, 0);
    ASSERT_EQ(epd.full_refresh_count, 1);

    /* Move selection down in List */
    ASSERT_TRUE(ui_handle_event(&ui, UI_EV_NEXT));
    ASSERT_EQ(ui.selected_index, 1);

    /* Star toggle in List -> immediate partial/region refresh, NO full refresh */
    uint32_t full_before = epd.full_refresh_count;
    uint32_t partial_before = epd.partial_refresh_count;
    ASSERT_TRUE(ui_handle_event(&ui, UI_EV_STAR));
    ASSERT_EQ(epd.full_refresh_count, full_before);
    ASSERT_EQ(epd.partial_refresh_count, partial_before + 1);
    ASSERT_TRUE(epd.last_partial_rect.w > 0 && epd.last_partial_rect.h > 0);
    ASSERT_EQ(epd.last_partial_rect.x % 8u, 0);
    ASSERT_TRUE(device_state_is_starred(&state, "news_0002"));
    ASSERT_TRUE(state.dirty);

    /* Open article in Reader -> marks read, paginates */
    ASSERT_TRUE(ui_handle_event(&ui, UI_EV_SELECT));
    ASSERT_EQ(ui.screen, UI_SCREEN_READER);
    ASSERT_TRUE(device_state_is_read(&state, "news_0002"));
    ASSERT_TRUE(cache.valid);
    ASSERT_EQ(cache.recompute_count, 1);

    /* Unstar in Reader -> immediate partial refresh, removes from starred_ids */
    partial_before = epd.partial_refresh_count;
    ASSERT_TRUE(ui_handle_event(&ui, UI_EV_STAR));
    ASSERT_EQ(epd.partial_refresh_count, partial_before + 1);
    ASSERT_TRUE(!device_state_is_starred(&state, "news_0002"));
    ASSERT_TRUE(state.dirty);

    /* Toggle orientation -> flips portrait->landscape, invalidates & recomputes layout */
    ASSERT_EQ(state.pref_orient, LAYOUT_ORIENT_PORTRAIT);
    ASSERT_TRUE(ui_handle_event(&ui, UI_EV_TOGGLE_ORIENT));
    ASSERT_EQ(state.pref_orient, LAYOUT_ORIENT_LANDSCAPE);
    ASSERT_EQ(cache.recompute_count, 2);

    /* Toggle font size -> flips 1->2, invalidates & recomputes layout */
    ASSERT_EQ(state.pref_font_scale, 1);
    ASSERT_TRUE(ui_handle_event(&ui, UI_EV_TOGGLE_FONT));
    ASSERT_EQ(state.pref_font_scale, 2);
    ASSERT_EQ(cache.recompute_count, 3);

    /* Back to List */
    ASSERT_TRUE(ui_handle_event(&ui, UI_EV_BACK));
    ASSERT_EQ(ui.screen, UI_SCREEN_LIST);

    digest_doc_free(&digest);
}

static void test_epd_auto_full_refresh_and_sleep(void)
{
    epd_hal_t epd;
    ASSERT_TRUE(epd_hal_init(&epd));
    ASSERT_TRUE(!epd.sleeping);
    ASSERT_EQ(epd.partials_since_full, 0);

    /* Initial full refresh */
    ASSERT_TRUE(epd_hal_flush(&epd, EPD_REFRESH_FULL));
    ASSERT_EQ(epd.full_refresh_count, 1);
    ASSERT_EQ(epd.partials_since_full, 0);

    /* 10 partial refreshes stay partial */
    epd_rect_t badge = { .x = 8, .y = 8, .w = 24, .h = 24 };
    for (uint32_t i = 0; i < EPD_FULL_REFRESH_INTERVAL; i++) {
        ASSERT_TRUE(epd_hal_flush_region(&epd, badge, false));
    }
    ASSERT_EQ(epd.partial_refresh_count, EPD_FULL_REFRESH_INTERVAL);
    ASSERT_EQ(epd.full_refresh_count, 1);
    ASSERT_EQ(epd.partials_since_full, EPD_FULL_REFRESH_INTERVAL);

    /* 11th partial auto-promotes to full refresh and resets counter */
    ASSERT_TRUE(epd_hal_flush_region(&epd, badge, false));
    ASSERT_EQ(epd.full_refresh_count, 2);
    ASSERT_EQ(epd.partial_refresh_count, EPD_FULL_REFRESH_INTERVAL);
    ASSERT_EQ(epd.partials_since_full, 0);

    /* Deep sleep & wake on next flush */
    epd_hal_sleep(&epd);
    ASSERT_TRUE(epd.sleeping);
    ASSERT_TRUE(epd_hal_flush(&epd, EPD_REFRESH_PARTIAL));
    ASSERT_TRUE(!epd.sleeping);
    ASSERT_EQ(epd.partials_since_full, 1);
}

static bool is_phys_pixel_black(const epd_hal_t *epd, uint16_t px, uint16_t py)
{
    const size_t byte_idx = (size_t)py * (EPD_PANEL_WIDTH_PX / 8u) + (px / 8u);
    const uint8_t mask = (uint8_t)(0x80u >> (px & 7u));
    return (epd->framebuffer[byte_idx] & mask) == 0;
}

static uint32_t count_black_pixels(const epd_hal_t *epd)
{
    uint32_t count = 0;
    for (size_t i = 0; i < sizeof(epd->framebuffer); i++) {
        uint8_t black_bits = (uint8_t)(~epd->framebuffer[i]);
        while (black_bits != 0) {
            count += (black_bits & 1u);
            black_bits >>= 1u;
        }
    }
    return count;
}

static void test_epd_coordinate_orientation_mapping(void)
{
    epd_hal_t epd;
    ASSERT_TRUE(epd_hal_init(&epd));

    /* Portrait (landscape = false): logical 480x800 -> phys_X = ly, phys_Y = lx */
    epd_hal_clear(&epd, true);
    epd_hal_set_pixel(&epd, 0, 0, true, false);
    ASSERT_TRUE(is_phys_pixel_black(&epd, 0, 0));
    ASSERT_EQ(count_black_pixels(&epd), 1);

    epd_hal_clear(&epd, true);
    epd_hal_set_pixel(&epd, 1, 0, true, false);
    ASSERT_TRUE(is_phys_pixel_black(&epd, 0, 1));
    ASSERT_EQ(count_black_pixels(&epd), 1);

    epd_hal_clear(&epd, true);
    epd_hal_set_pixel(&epd, 0, 1, true, false);
    ASSERT_TRUE(is_phys_pixel_black(&epd, 1, 0));
    ASSERT_EQ(count_black_pixels(&epd), 1);

    /* Portrait far corner & out-of-bounds */
    epd_hal_clear(&epd, true);
    epd_hal_set_pixel(&epd, EPD_PANEL_HEIGHT_PX - 1u, EPD_PANEL_WIDTH_PX - 1u, true, false);
    ASSERT_TRUE(is_phys_pixel_black(&epd, EPD_PANEL_WIDTH_PX - 1u, EPD_PANEL_HEIGHT_PX - 1u));
    ASSERT_EQ(count_black_pixels(&epd), 1);

    epd_hal_clear(&epd, true);
    epd_hal_set_pixel(&epd, EPD_PANEL_HEIGHT_PX, 0, true, false);
    epd_hal_set_pixel(&epd, 0, EPD_PANEL_WIDTH_PX, true, false);
    ASSERT_EQ(count_black_pixels(&epd), 0);

    /* Landscape (landscape = true): 90 deg CCW from portrait, non-mirrored:
     * phys_X = lx, phys_Y = EPD_PANEL_HEIGHT_PX - 1 - ly */
    epd_hal_clear(&epd, true);
    epd_hal_set_pixel(&epd, 0, 0, true, true);
    ASSERT_TRUE(is_phys_pixel_black(&epd, 0, EPD_PANEL_HEIGHT_PX - 1u));
    ASSERT_EQ(count_black_pixels(&epd), 1);

    epd_hal_clear(&epd, true);
    epd_hal_set_pixel(&epd, 1, 0, true, true);
    ASSERT_TRUE(is_phys_pixel_black(&epd, 1, EPD_PANEL_HEIGHT_PX - 1u));
    ASSERT_EQ(count_black_pixels(&epd), 1);

    epd_hal_clear(&epd, true);
    epd_hal_set_pixel(&epd, 0, 1, true, true);
    ASSERT_TRUE(is_phys_pixel_black(&epd, 0, EPD_PANEL_HEIGHT_PX - 2u));
    ASSERT_EQ(count_black_pixels(&epd), 1);

    /* Landscape far corner & out-of-bounds */
    epd_hal_clear(&epd, true);
    epd_hal_set_pixel(&epd, EPD_PANEL_WIDTH_PX - 1u, EPD_PANEL_HEIGHT_PX - 1u, true, true);
    ASSERT_TRUE(is_phys_pixel_black(&epd, EPD_PANEL_WIDTH_PX - 1u, 0));
    ASSERT_EQ(count_black_pixels(&epd), 1);

    epd_hal_clear(&epd, true);
    epd_hal_set_pixel(&epd, EPD_PANEL_WIDTH_PX, 0, true, true);
    epd_hal_set_pixel(&epd, 0, EPD_PANEL_HEIGHT_PX, true, true);
    ASSERT_EQ(count_black_pixels(&epd), 0);
}

static void test_ui_category_badge_mapping(void)
{
    ASSERT_STR_EQ(ui_category_badge("physics"), "[物理]");
    ASSERT_STR_EQ(ui_category_badge("maker"), "[工作]");
    ASSERT_STR_EQ(ui_category_badge("yokohama"), "[横浜]");
    ASSERT_STR_EQ(ui_category_badge("ai_google"), "[AI]");
    ASSERT_STR_EQ(ui_category_badge("watch"), "[追跡]");
    ASSERT_STR_EQ(ui_category_badge(""), "");
    ASSERT_STR_EQ(ui_category_badge("unknown"), "");
    ASSERT_STR_EQ(ui_category_badge(NULL), "");
}

static void test_ui_power_status_and_sleep_indicator(void)
{
    char buf[32];

    ui_power_status_t st = { .available = true, .battery_pct = 85, .charging = false, .mode = UI_POWER_ACTIVE };
    ASSERT_TRUE(ui_format_power_status(&st, buf, sizeof(buf)) > 0);
    ASSERT_STR_EQ(buf, "85%");

    st.charging = true;
    st.mode = UI_POWER_SLEEPING;
    ui_format_power_status(&st, buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "CHG 85% SLP");

    st.charging = false;
    st.mode = UI_POWER_SYNCING;
    ui_format_power_status(&st, buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "85% SYNC");

    st.available = false;
    st.battery_pct = -1;
    st.mode = UI_POWER_SLEEPING;
    ui_format_power_status(&st, buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "--% SLP");

    /* Verify header badge partial refresh and Reader non-overlap with Star badge */
    digest_doc_t digest;
    digest_doc_init(&digest);
    layout_cache_t cache;
    layout_cache_init(&cache);
    device_state_t state;
    device_state_init_default(&state);
    epd_hal_t epd;
    font_renderer_t font;
    ASSERT_TRUE(epd_hal_init(&epd));
    font_renderer_init(&font, NULL, NULL);
    ASSERT_TRUE(storage_parse_digest_json(SAMPLE_DIGEST_JSON, strlen(SAMPLE_DIGEST_JSON),
                                          &digest, &cache));

    ui_ctx_t ui;
    ASSERT_TRUE(ui_init(&ui, &digest, &state, &epd, &font, &cache));
    epd_rect_t list_pwr = ui_power_badge_rect(&ui);
    ASSERT_EQ(list_pwr.x % 8u, 0);

    ui_power_status_t live = { .available = true, .battery_pct = 72, .charging = false, .mode = UI_POWER_ACTIVE };
    ui_set_power_status(&ui, &live);
    uint32_t partials_before = epd.partial_refresh_count;
    ASSERT_TRUE(ui_show_sleep_indicator(&ui));
    ASSERT_EQ(ui.power.mode, UI_POWER_SLEEPING);
    ASSERT_EQ(epd.partial_refresh_count, partials_before + 1);
    ASSERT_EQ(epd.last_partial_rect.x % 8u, 0);

    /* Reader screen: power badge must not overlap Star badge */
    ASSERT_TRUE(ui_handle_event(&ui, UI_EV_SELECT));
    epd_rect_t reader_pwr = ui_power_badge_rect(&ui);
    epd_rect_t reader_star = ui_star_badge_rect(&ui);
    ASSERT_TRUE(reader_pwr.x + reader_pwr.w <= reader_star.x);
    ASSERT_EQ(reader_pwr.x % 8u, 0);

    digest_doc_free(&digest);
}

void run_ui_state_tests(void)
{
    RUN_TEST(test_ui_state_transitions_and_star_partial_refresh);
    RUN_TEST(test_ui_category_badge_mapping);
    RUN_TEST(test_ui_power_status_and_sleep_indicator);
    RUN_TEST(test_epd_auto_full_refresh_and_sleep);
    RUN_TEST(test_epd_coordinate_orientation_mapping);
}
