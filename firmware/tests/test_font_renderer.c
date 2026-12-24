#include "test_harness.h"
#include "epd_hal.h"
#include "font_renderer.h"
#include "layout_engine.h"
#include "storage.h"
#include "ui_state.h"

static bool is_logical_pixel_black(const epd_hal_t *epd, uint16_t lx, uint16_t ly, bool landscape)
{
    uint16_t px = 0;
    uint16_t py = 0;
    if (landscape) {
        if (lx >= EPD_PANEL_WIDTH_PX || ly >= EPD_PANEL_HEIGHT_PX) {
            return false;
        }
        px = lx;
        py = (uint16_t)(EPD_PANEL_HEIGHT_PX - 1u - ly);
    } else {
        if (lx >= EPD_PANEL_HEIGHT_PX || ly >= EPD_PANEL_WIDTH_PX) {
            return false;
        }
        px = ly;
        py = lx;
    }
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

static void test_font_renderer_draw_slice_offsets(void)
{
    /* Build EPDF v1 image with space (empty), 'a' (y_offset=10), and '。' (y_offset=15) */
    struct __attribute__((packed)) {
        epdf_header_t hdr;
        epdf_font_entry_t entries[1];
        epdf_glyph_t glyphs[3];
        uint8_t bmp[4];
    } img;
    memset(&img, 0, sizeof(img));

    memcpy(img.hdr.magic, "EPDF", 4);
    img.hdr.version = 1;
    img.hdr.font_count = 1;

    strncpy(img.entries[0].name, "jp_16_reg", sizeof(img.entries[0].name) - 1);
    img.entries[0].line_height = 24;
    img.entries[0].ascent = 19;
    img.entries[0].descent = 5;
    img.entries[0].glyph_count = 3;
    img.entries[0].glyphs_offset = (uint32_t)((const uint8_t *)img.glyphs - (const uint8_t *)&img);
    img.entries[0].bitmap_offset = (uint32_t)(img.bmp - (const uint8_t *)&img);
    img.entries[0].bitmap_size = sizeof(img.bmp);

    /* Sorted ascending: ' ' (0x20), 'a' (0x61), '。' (0x3002) */
    img.glyphs[0].codepoint = 0x20u;
    img.glyphs[0].bitmap_offset = 0;
    img.glyphs[0].width = 0;
    img.glyphs[0].height = 0;
    img.glyphs[0].x_offset = 0;
    img.glyphs[0].y_offset = 0;
    img.glyphs[0].x_advance = 6;

    img.glyphs[1].codepoint = 'a';
    img.glyphs[1].bitmap_offset = 0;
    img.glyphs[1].width = 2;
    img.glyphs[1].height = 2;
    img.glyphs[1].x_offset = 1;
    img.glyphs[1].y_offset = 10;
    img.glyphs[1].x_advance = 8;
    img.bmp[0] = 0xC0u; /* 1100 0000 */
    img.bmp[1] = 0xC0u;

    img.glyphs[2].codepoint = 0x3002u; /* '。' */
    img.glyphs[2].bitmap_offset = 2;
    img.glyphs[2].width = 2;
    img.glyphs[2].height = 2;
    img.glyphs[2].x_offset = 2;
    img.glyphs[2].y_offset = 15;
    img.glyphs[2].x_advance = 16;
    img.bmp[2] = 0xC0u;
    img.bmp[3] = 0xC0u;

    font_renderer_t fr;
    font_renderer_init(&fr, NULL, NULL);
    ASSERT_TRUE(font_renderer_mount_epdf_buffer(&fr, (const uint8_t *)&img, sizeof(img)));
    ASSERT_EQ(fr.font_px[FONT_ID_SMALL], 24);

    epd_hal_t epd;
    ASSERT_TRUE(epd_hal_init(&epd));

    const char *text = "a \xE3\x80\x82"; /* "a 。" */
    for (int mode = 0; mode < 2; mode++) {
        const bool landscape = (mode == 1);
        epd_hal_clear(&epd, true);

        uint16_t adv = font_renderer_draw_slice(&fr, &epd, FONT_ID_SMALL,
                                                10, 20, text, strlen(text), landscape);
        ASSERT_EQ(adv, 30); /* 8 + 6 + 16 */
        ASSERT_EQ(count_black_pixels(&epd), 8);

        /* 'a' must NOT be slammed to (10, 20); it must be at (10+1, 20+10) = (11, 30) */
        ASSERT_TRUE(!is_logical_pixel_black(&epd, 10, 20, landscape));
        ASSERT_TRUE(!is_logical_pixel_black(&epd, 11, 20, landscape));
        ASSERT_TRUE(is_logical_pixel_black(&epd, 11, 30, landscape));
        ASSERT_TRUE(is_logical_pixel_black(&epd, 12, 30, landscape));
        ASSERT_TRUE(is_logical_pixel_black(&epd, 11, 31, landscape));
        ASSERT_TRUE(is_logical_pixel_black(&epd, 12, 31, landscape));

        /* '。' starts at pen_x = 10 + 8 + 6 = 24; placed at (24+2, 20+15) = (26, 35) */
        ASSERT_TRUE(!is_logical_pixel_black(&epd, 24, 20, landscape));
        ASSERT_TRUE(is_logical_pixel_black(&epd, 26, 35, landscape));
        ASSERT_TRUE(is_logical_pixel_black(&epd, 27, 35, landscape));
        ASSERT_TRUE(is_logical_pixel_black(&epd, 26, 36, landscape));
        ASSERT_TRUE(is_logical_pixel_black(&epd, 27, 36, landscape));
    }
}

static void test_font_renderer_draw_slice_negative_offset_clipping(void)
{
    /* Glyph with negative x_offset=-2, y_offset=-1, 4x3 solid block */
    struct __attribute__((packed)) {
        epdf_header_t hdr;
        epdf_font_entry_t entries[1];
        epdf_glyph_t glyphs[1];
        uint8_t bmp[3];
    } img;
    memset(&img, 0, sizeof(img));

    memcpy(img.hdr.magic, "EPDF", 4);
    img.hdr.version = 1;
    img.hdr.font_count = 1;

    strncpy(img.entries[0].name, "jp_16_reg", sizeof(img.entries[0].name) - 1);
    img.entries[0].line_height = 24;
    img.entries[0].glyph_count = 1;
    img.entries[0].glyphs_offset = (uint32_t)((const uint8_t *)img.glyphs - (const uint8_t *)&img);
    img.entries[0].bitmap_offset = (uint32_t)(img.bmp - (const uint8_t *)&img);
    img.entries[0].bitmap_size = sizeof(img.bmp);

    img.glyphs[0].codepoint = 'g';
    img.glyphs[0].bitmap_offset = 0;
    img.glyphs[0].width = 4;
    img.glyphs[0].height = 3;
    img.glyphs[0].x_offset = -2;
    img.glyphs[0].y_offset = -1;
    img.glyphs[0].x_advance = 8;
    img.bmp[0] = 0xF0u; /* 1111 0000 */
    img.bmp[1] = 0xF0u;
    img.bmp[2] = 0xF0u;

    font_renderer_t fr;
    font_renderer_init(&fr, NULL, NULL);
    ASSERT_TRUE(font_renderer_mount_epdf_buffer(&fr, (const uint8_t *)&img, sizeof(img)));

    epd_hal_t epd;
    ASSERT_TRUE(epd_hal_init(&epd));

    for (int mode = 0; mode < 2; mode++) {
        const bool landscape = (mode == 1);
        epd_hal_clear(&epd, true);

        /* Draw at (0, 0) -> dst=(-2, -1), only (0..1, 0..1) = 4 pixels survive clipping */
        uint16_t adv = font_renderer_draw_slice(&fr, &epd, FONT_ID_SMALL,
                                                0, 0, "g", 1, landscape);
        ASSERT_EQ(adv, 8);
        ASSERT_EQ(count_black_pixels(&epd), 4);
        ASSERT_TRUE(is_logical_pixel_black(&epd, 0, 0, landscape));
        ASSERT_TRUE(is_logical_pixel_black(&epd, 1, 0, landscape));
        ASSERT_TRUE(is_logical_pixel_black(&epd, 0, 1, landscape));
        ASSERT_TRUE(is_logical_pixel_black(&epd, 1, 1, landscape));
        ASSERT_TRUE(!is_logical_pixel_black(&epd, 2, 0, landscape));
        ASSERT_TRUE(!is_logical_pixel_black(&epd, 0, 2, landscape));
    }

    /* Direct epd_hal_blit_1bpp completely offscreen negative -> 0 pixels, no wraparound */
    epd_hal_clear(&epd, true);
    const uint8_t solid[2] = { 0xFFu, 0xFFu };
    epd_hal_blit_1bpp(&epd, -10, -10, solid, 4, 2, 1, false);
    ASSERT_EQ(count_black_pixels(&epd), 0);
}

static void test_ui_reader_line_spacing_with_epdf_metrics(void)
{
    /* EPDF v1 with real NotoSansCJK line heights: jp_16_reg=24, jp_24_reg=35 */
    struct __attribute__((packed)) {
        epdf_header_t hdr;
        epdf_font_entry_t entries[2];
        epdf_glyph_t glyphs_16[1];
        epdf_glyph_t glyphs_24[1];
        uint8_t bmp_16[2];
        uint8_t bmp_24[2];
    } img;
    memset(&img, 0, sizeof(img));

    memcpy(img.hdr.magic, "EPDF", 4);
    img.hdr.version = 1;
    img.hdr.font_count = 2;

    strncpy(img.entries[0].name, "jp_16_reg", sizeof(img.entries[0].name) - 1);
    img.entries[0].line_height = 24;
    img.entries[0].ascent = 19;
    img.entries[0].descent = 5;
    img.entries[0].glyph_count = 1;
    img.entries[0].glyphs_offset = (uint32_t)((const uint8_t *)img.glyphs_16 - (const uint8_t *)&img);
    img.entries[0].bitmap_offset = (uint32_t)(img.bmp_16 - (const uint8_t *)&img);
    img.entries[0].bitmap_size = sizeof(img.bmp_16);

    strncpy(img.entries[1].name, "jp_24_reg", sizeof(img.entries[1].name) - 1);
    img.entries[1].line_height = 35;
    img.entries[1].ascent = 28;
    img.entries[1].descent = 7;
    img.entries[1].glyph_count = 1;
    img.entries[1].glyphs_offset = (uint32_t)((const uint8_t *)img.glyphs_24 - (const uint8_t *)&img);
    img.entries[1].bitmap_offset = (uint32_t)(img.bmp_24 - (const uint8_t *)&img);
    img.entries[1].bitmap_size = sizeof(img.bmp_24);

    img.glyphs_16[0].codepoint = '?';
    img.glyphs_16[0].width = 8;
    img.glyphs_16[0].height = 2;
    img.glyphs_16[0].x_advance = 10;
    img.bmp_16[0] = 0xAAu;

    img.glyphs_24[0].codepoint = '?';
    img.glyphs_24[0].width = 8;
    img.glyphs_24[0].height = 2;
    img.glyphs_24[0].x_advance = 14;
    img.bmp_24[0] = 0xAAu;

    static const char *json =
        "{\"schema_version\":1,\"edition\":\"2026-12-23\",\"generated_at\":\"2026-12-23T06:00:00Z\",\"revision\":1,"
        "\"articles\":[{\"id\":\"a1\",\"channel\":\"news\",\"category\":\"maker\",\"source\":\"Test\","
        "\"title\":\"Title line\",\"lead\":\"Lead line\","
        "\"paragraphs\":[\"Body paragraph line.\"],"
        "\"url\":\"https://example.com/a1\",\"tags\":[\"test\"],\"edition\":\"2026-12-23\"}]}";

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
    ASSERT_TRUE(font_renderer_mount_epdf_buffer(&font, (const uint8_t *)&img, sizeof(img)));
    ASSERT_TRUE(storage_parse_digest_json(json, strlen(json), &digest, &cache));

    ui_ctx_t ui;
    ASSERT_TRUE(ui_init(&ui, &digest, &state, &epd, &font, &cache));
    ASSERT_EQ(ui.metrics.font_px[LAYOUT_FONT_SMALL], 24);
    ASSERT_EQ(ui.metrics.font_px[LAYOUT_FONT_LARGE], 35);

    /* Enter category List (cursor lands on row 1 = first article), then open Reader */
    ASSERT_TRUE(ui_handle_event(&ui, UI_EV_SELECT));
    ASSERT_EQ(ui.screen, UI_SCREEN_LIST);
    ASSERT_TRUE(ui_handle_event(&ui, UI_EV_SELECT));
    ASSERT_EQ(ui.screen, UI_SCREEN_READER);
    ASSERT_TRUE(cache.valid && cache.line_count > 0);
    ASSERT_EQ(cache.lines[0].height_px, 30);

    /* Switch to LARGE font: line_height_px = 35 + 8 = 43 (>= 35) */
    ASSERT_TRUE(ui_handle_event(&ui, UI_EV_TOGGLE_FONT));
    ASSERT_TRUE(cache.valid && cache.line_count > 0);
    ASSERT_EQ(cache.lines[0].height_px, 43);

    digest_doc_free(&digest);
}

void run_font_renderer_tests(void)
{
    RUN_TEST(test_font_renderer_draw_slice_offsets);
    RUN_TEST(test_font_renderer_draw_slice_negative_offset_clipping);
    RUN_TEST(test_ui_reader_line_spacing_with_epdf_metrics);
}
