#include "test_harness.h"
#include "kinsoku.h"

static void extract_line(const char *src, const kinsoku_line_t *ln, char *buf, size_t cap)
{
    size_t n = ln->byte_len < cap - 1 ? ln->byte_len : cap - 1;
    memcpy(buf, src + ln->byte_offset, n);
    buf[n] = '\0';
}

static void test_utf8_decode_basic_and_malformed(void)
{
    uint32_t cp = 0;
    /* ASCII */
    ASSERT_EQ(utf8_decode("A", 1, &cp), 1);
    ASSERT_EQ(cp, 'A');
    /* 3-byte Japanese 'あ' (U+3042) */
    const char *jp = "あ。";
    ASSERT_EQ(utf8_decode(jp, strlen(jp), &cp), 3);
    ASSERT_EQ(cp, 0x3042u);
    ASSERT_EQ(utf8_decode(jp + 3, strlen(jp) - 3, &cp), 3);
    ASSERT_EQ(cp, 0x3002u);
    /* 4-byte U+1F4F0 (newspaper emoji) */
    const char *emoji = "\xF0\x9F\x93\xB0";
    ASSERT_EQ(utf8_decode(emoji, 4, &cp), 4);
    ASSERT_EQ(cp, 0x1F4F0u);
    /* Malformed lead byte -> replacement U+FFFD, consumes 1 byte */
    const char bad[2] = { (char)0xFF, 'X' };
    ASSERT_EQ(utf8_decode(bad, 2, &cp), 1);
    ASSERT_EQ(cp, 0xFFFDu);
}

static void test_kinsoku_gyoto_oikomi(void)
{
    /* 5 CJK chars = 80px at 16px font. Without kinsoku, "。" would start line 2. */
    const char *text = "あいうえお。かきくけこ";
    uint16_t font_px = 16;
    kinsoku_config_t cfg = {
        .max_width_px = 80,
        .burasage_px = 0, /* oikomi mode */
        .measure = kinsoku_default_measure,
        .measure_ctx = &font_px,
    };
    kinsoku_line_t lines[16];
    size_t n = kinsoku_break_paragraph(text, strlen(text), &cfg, lines, 16);
    ASSERT_EQ(n, 3);

    char b0[64], b1[64], b2[64];
    extract_line(text, &lines[0], b0, sizeof(b0));
    extract_line(text, &lines[1], b1, sizeof(b1));
    extract_line(text, &lines[2], b2, sizeof(b2));
    ASSERT_STR_EQ(b0, "あいうえ");
    ASSERT_STR_EQ(b1, "お。かきく");
    ASSERT_STR_EQ(b2, "けこ");
}

static void test_kinsoku_gyoto_burasage(void)
{
    /* With burasage_px = 16, "。" hangs at end of line 1 instead of pulling "お" down. */
    const char *text = "あいうえお。かきく";
    uint16_t font_px = 16;
    kinsoku_config_t cfg = {
        .max_width_px = 80,
        .burasage_px = 16,
        .measure = kinsoku_default_measure,
        .measure_ctx = &font_px,
    };
    kinsoku_line_t lines[16];
    size_t n = kinsoku_break_paragraph(text, strlen(text), &cfg, lines, 16);
    ASSERT_EQ(n, 2);

    char b0[64], b1[64];
    extract_line(text, &lines[0], b0, sizeof(b0));
    extract_line(text, &lines[1], b1, sizeof(b1));
    ASSERT_STR_EQ(b0, "あいうえお。");
    ASSERT_STR_EQ(b1, "かきく");
}

static void test_kinsoku_gyomatsu(void)
{
    /* 5 CJK chars = 80px. "「" at char 5 must NOT remain at end of line 1. */
    const char *text = "あいうえ「かきくけこ」";
    uint16_t font_px = 16;
    kinsoku_config_t cfg = {
        .max_width_px = 80,
        .burasage_px = 0,
        .measure = kinsoku_default_measure,
        .measure_ctx = &font_px,
    };
    kinsoku_line_t lines[16];
    size_t n = kinsoku_break_paragraph(text, strlen(text), &cfg, lines, 16);
    ASSERT_EQ(n, 3);

    char b0[64], b1[64], b2[64];
    extract_line(text, &lines[0], b0, sizeof(b0));
    extract_line(text, &lines[1], b1, sizeof(b1));
    extract_line(text, &lines[2], b2, sizeof(b2));
    ASSERT_STR_EQ(b0, "あいうえ");
    ASSERT_STR_EQ(b1, "「かきくけ");
    ASSERT_STR_EQ(b2, "こ」");
}

static void test_kinsoku_mixed_jp_en_word_wrap(void)
{
    /* ASCII char = 8px, JP char = 16px. Max width = 128px.
     * "新しい " = 48+8=56px, "firmware" = 64px (total 120px),
     * " update" would overflow 128px -> "update" wraps intact onto line 2. */
    const char *text = "新しい firmware update をテストします。";
    uint16_t font_px = 16;
    kinsoku_config_t cfg = {
        .max_width_px = 128,
        .burasage_px = 0,
        .measure = kinsoku_default_measure,
        .measure_ctx = &font_px,
    };
    kinsoku_line_t lines[16];
    size_t n = kinsoku_break_paragraph(text, strlen(text), &cfg, lines, 16);
    ASSERT_TRUE(n >= 2);

    char b0[64], b1[64];
    extract_line(text, &lines[0], b0, sizeof(b0));
    extract_line(text, &lines[1], b1, sizeof(b1));
    ASSERT_STR_EQ(b0, "新しい firmware");
    ASSERT_TRUE(strncmp(b1, "update", 6) == 0);
}

static void test_kinsoku_long_ascii_word_and_pathological_run(void)
{
    uint16_t font_px = 16;
    kinsoku_config_t cfg = {
        .max_width_px = 80, /* 10 ASCII chars per line */
        .burasage_px = 0,
        .measure = kinsoku_default_measure,
        .measure_ctx = &font_px,
    };
    const char *long_word = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    kinsoku_line_t lines[16];
    size_t n = kinsoku_break_paragraph(long_word, strlen(long_word), &cfg, lines, 16);
    ASSERT_EQ(n, 3);
    ASSERT_EQ(lines[0].byte_len, 10);
    ASSERT_EQ(lines[1].byte_len, 10);
    ASSERT_EQ(lines[2].byte_len, 6);

    /* Pathological run of gyoto-prohibited characters must terminate cleanly */
    const char *dots = "。。。。。。。。。。。。";
    size_t dn = kinsoku_break_paragraph(dots, strlen(dots), &cfg, lines, 16);
    ASSERT_TRUE(dn >= 2 && dn <= 16);
}

void run_kinsoku_tests(void)
{
    RUN_TEST(test_utf8_decode_basic_and_malformed);
    RUN_TEST(test_kinsoku_gyoto_oikomi);
    RUN_TEST(test_kinsoku_gyoto_burasage);
    RUN_TEST(test_kinsoku_gyomatsu);
    RUN_TEST(test_kinsoku_mixed_jp_en_word_wrap);
    RUN_TEST(test_kinsoku_long_ascii_word_and_pathological_run);
}
