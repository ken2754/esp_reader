#include "test_harness.h"
#include "epd_pins.h"
#include "layout_engine.h"

static void test_layout_cache_invalidation_orient_and_font(void)
{
    layout_cache_t cache;
    layout_cache_init(&cache);

    const char *paras[] = {
        "エッジ側で日本語禁則処理とページ分割を行うことで、端末単体で縦横回転と文字サイズ切替が即座に完結します。",
        "ESP32-S3 with SSD1677 800x480 1bpp panel avoids cloud bitmap rendering and minimizes Wi-Fi airtime.",
        "第三段落：オフライン読書体験を最優先し、バッテリー消費を抑える設計です。"
    };
    layout_article_view_t art = {
        .article_id = "art_layout_001",
        .title = "オフライン電子ペーパーニュースリーダーの設計",
        .lead = "1bppモノクロ表示と端末内レイアウトキャッシュの検証。",
        .paragraphs = paras,
        .paragraph_count = 3,
    };

    layout_metrics_t metrics = layout_default_metrics(EPD_PANEL_SHORT_PX, EPD_PANEL_LONG_PX);

    /* 1. Initial portrait + small font -> miss (recompute 1) */
    ASSERT_TRUE(layout_paginate_article(&cache, &art, 1,
                                        LAYOUT_ORIENT_PORTRAIT, LAYOUT_FONT_SMALL, &metrics));
    ASSERT_EQ(cache.recompute_count, 1);
    ASSERT_EQ(cache.cache_hits, 0);
    ASSERT_EQ(cache.viewport_w_px, 480);
    ASSERT_EQ(cache.viewport_h_px, 800);
    const size_t small_portrait_lines = cache.line_count;
    ASSERT_TRUE(small_portrait_lines > 0);

    /* 2. Same parameters -> cache hit (no recompute) */
    ASSERT_TRUE(layout_paginate_article(&cache, &art, 1,
                                        LAYOUT_ORIENT_PORTRAIT, LAYOUT_FONT_SMALL, &metrics));
    ASSERT_EQ(cache.recompute_count, 1);
    ASSERT_EQ(cache.cache_hits, 1);

    /* 3. Switch orientation to LANDSCAPE -> invalidates cache & recomputes */
    ASSERT_TRUE(layout_paginate_article(&cache, &art, 1,
                                        LAYOUT_ORIENT_LANDSCAPE, LAYOUT_FONT_SMALL, &metrics));
    ASSERT_EQ(cache.recompute_count, 2);
    ASSERT_EQ(cache.viewport_w_px, 800);
    ASSERT_EQ(cache.viewport_h_px, 480);
    ASSERT_TRUE(cache.line_count <= small_portrait_lines); /* Wider viewport -> fewer/equal lines */

    /* 4. Switch font size to LARGE -> invalidates cache & recomputes */
    ASSERT_TRUE(layout_paginate_article(&cache, &art, 1,
                                        LAYOUT_ORIENT_LANDSCAPE, LAYOUT_FONT_LARGE, &metrics));
    ASSERT_EQ(cache.recompute_count, 3);
    ASSERT_TRUE(cache.line_count >= small_portrait_lines || cache.page_count >= 1);

    /* 5. Digest revision bump -> invalidates cache & recomputes */
    ASSERT_TRUE(layout_paginate_article(&cache, &art, 2,
                                        LAYOUT_ORIENT_LANDSCAPE, LAYOUT_FONT_LARGE, &metrics));
    ASSERT_EQ(cache.recompute_count, 4);

    /* 6. Explicit invalidation -> next call recomputes */
    layout_cache_invalidate(&cache);
    ASSERT_TRUE(!cache.valid);
    ASSERT_TRUE(layout_paginate_article(&cache, &art, 2,
                                        LAYOUT_ORIENT_LANDSCAPE, LAYOUT_FONT_LARGE, &metrics));
    ASSERT_EQ(cache.recompute_count, 5);
}

#include "font_renderer.h"

static void test_epdf_v1_font_lookup(void)
{
    /* Build a minimal valid EPDF v1 binary image in memory with 2 fonts: jp_16_reg & jp_24_reg */
    struct __attribute__((packed)) {
        epdf_header_t hdr;
        epdf_font_entry_t entries[2];
        epdf_glyph_t glyphs_16[2];
        epdf_glyph_t glyphs_24[1];
        uint8_t bmp_16[4];
        uint8_t bmp_24[4];
    } img;
    memset(&img, 0, sizeof(img));

    memcpy(img.hdr.magic, "EPDF", 4);
    img.hdr.version = 1;
    img.hdr.font_count = 2;

    strncpy(img.entries[0].name, "jp_16_reg", sizeof(img.entries[0].name) - 1);
    img.entries[0].line_height = 16;
    img.entries[0].glyph_count = 2;
    img.entries[0].glyphs_offset = (uint32_t)((const uint8_t *)img.glyphs_16 - (const uint8_t *)&img);
    img.entries[0].bitmap_offset = (uint32_t)(img.bmp_16 - (const uint8_t *)&img);
    img.entries[0].bitmap_size = sizeof(img.bmp_16);

    strncpy(img.entries[1].name, "jp_24_reg", sizeof(img.entries[1].name) - 1);
    img.entries[1].line_height = 24;
    img.entries[1].glyph_count = 1;
    img.entries[1].glyphs_offset = (uint32_t)((const uint8_t *)img.glyphs_24 - (const uint8_t *)&img);
    img.entries[1].bitmap_offset = (uint32_t)(img.bmp_24 - (const uint8_t *)&img);
    img.entries[1].bitmap_size = sizeof(img.bmp_24);

    /* Sorted ascending by codepoint: '?' (0x3F), 'あ' (0x3042) */
    img.glyphs_16[0].codepoint = '?';
    img.glyphs_16[0].bitmap_offset = 0;
    img.glyphs_16[0].width = 8;
    img.glyphs_16[0].height = 2;
    img.glyphs_16[0].x_advance = 9;
    img.bmp_16[0] = 0xAA;
    img.bmp_16[1] = 0x55;

    img.glyphs_16[1].codepoint = 0x3042u; /* あ */
    img.glyphs_16[1].bitmap_offset = 2;
    img.glyphs_16[1].width = 8;
    img.glyphs_16[1].height = 2;
    img.glyphs_16[1].x_advance = 16;
    img.bmp_16[2] = 0xF0;
    img.bmp_16[3] = 0x0F;

    img.glyphs_24[0].codepoint = 0x3042u;
    img.glyphs_24[0].bitmap_offset = 0;
    img.glyphs_24[0].width = 8;
    img.glyphs_24[0].height = 2;
    img.glyphs_24[0].x_advance = 24;
    img.bmp_24[0] = 0xFF;
    img.bmp_24[1] = 0x81;

    font_renderer_t fr;
    font_renderer_init(&fr, NULL, NULL);
    ASSERT_TRUE(font_renderer_mount_epdf_buffer(&fr, (const uint8_t *)&img, sizeof(img)));

    glyph_bitmap_t g;
    /* Exact lookup of 'あ' in jp_16_reg */
    ASSERT_TRUE(font_get_glyph(&fr, FONT_ID_SMALL, 0x3042u, &g));
    ASSERT_EQ(g.advance_px, 16);
    ASSERT_EQ(g.bitmap[0], 0xF0);
    ASSERT_EQ(g.bitmap[1], 0x0F);

    /* Missing glyph falls back to '?' in jp_16_reg */
    ASSERT_TRUE(font_get_glyph(&fr, FONT_ID_SMALL, 0x9999u, &g));
    ASSERT_EQ(g.advance_px, 9);
    ASSERT_EQ(g.bitmap[0], 0xAA);

    /* Exact lookup of 'あ' in jp_24_reg */
    ASSERT_TRUE(font_get_glyph(&fr, FONT_ID_LARGE, 0x3042u, &g));
    ASSERT_EQ(g.advance_px, 24);
    ASSERT_EQ(g.bitmap[0], 0xFF);
}

static void test_layout_deep_article_pagination(void)
{
    /* Static/heap cache to avoid blowing host stack */
    layout_cache_t *cache = (layout_cache_t *)calloc(1, sizeof(*cache));
    ASSERT_TRUE(cache != NULL);
    layout_cache_init(cache);

    const char *deep_para =
        "第一に、電子ペーパー端末における長文記事の読書体験は、通勤時間中のオフライン利用と視認性の高さによって決まります。"
        "第二に、ESP32-S3のPSRAMと静的BSSを活用してレイアウトキャッシュを保持することで、スタック消費を抑えながら16ページ以上の記事も滑らかに分割できます。"
        "第三に、日本語の禁則処理と適切な段落余白を組み合わせることで、新聞の解説記事に近い読みやすさを実現します。";

    const char *paras[24];
    for (int i = 0; i < 24; i++) {
        paras[i] = deep_para;
    }

    layout_article_view_t art = {
        .article_id = "art_deep_001",
        .title = "長文ニュース記事のページ分割テスト（通勤ボリューム検証）",
        .lead = "24段落の長文日本語記事が10ページ以上に欠損なく分割されることを検証します。",
        .paragraphs = paras,
        .paragraph_count = 24,
    };

    layout_metrics_t metrics = layout_default_metrics(EPD_PANEL_SHORT_PX, EPD_PANEL_LONG_PX);
    ASSERT_TRUE(layout_paginate_article(cache, &art, 10,
                                        LAYOUT_ORIENT_PORTRAIT, LAYOUT_FONT_LARGE, &metrics));
    ASSERT_TRUE(cache->valid);
    ASSERT_TRUE(cache->page_count >= 10u);
    ASSERT_TRUE(cache->page_count <= LAYOUT_MAX_PAGES);
    ASSERT_TRUE(cache->line_count <= LAYOUT_MAX_LINES);
    /* Verify the very last paragraph (index 23) was paginated without truncation */
    ASSERT_EQ(cache->lines[cache->line_count - 1u].kind, LAYOUT_BLOCK_PARAGRAPH);
    ASSERT_EQ(cache->lines[cache->line_count - 1u].paragraph_index, 23);

    free(cache);
}

void run_layout_tests(void)
{
    RUN_TEST(test_layout_cache_invalidation_orient_and_font);
    RUN_TEST(test_layout_deep_article_pagination);
    RUN_TEST(test_epdf_v1_font_lookup);
}
