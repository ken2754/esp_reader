#include "layout_engine.h"

#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

static void *layout_calloc(size_t count, size_t size)
{
#ifdef ESP_PLATFORM
    void *p = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) {
        return p;
    }
    return heap_caps_calloc(count, size, MALLOC_CAP_8BIT);
#else
    return calloc(count, size);
#endif
}

static void layout_free(void *ptr)
{
#ifdef ESP_PLATFORM
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

void layout_cache_init(layout_cache_t *cache)
{
    if (!cache) {
        return;
    }
    memset(cache, 0, sizeof(*cache));
}

void layout_cache_invalidate(layout_cache_t *cache)
{
    if (!cache) {
        return;
    }
    cache->valid = false;
    cache->line_count = 0;
    cache->page_count = 0;
}

layout_metrics_t layout_default_metrics(uint16_t panel_short_px, uint16_t panel_long_px)
{
    layout_metrics_t m;
    memset(&m, 0, sizeof(m));
    m.panel_short_px = panel_short_px;
    m.panel_long_px = panel_long_px;
    m.margin_x_px = 16;
    m.header_h_px = 36;
    m.footer_h_px = 32;
    m.font_px[LAYOUT_FONT_SMALL] = 16;
    m.font_px[LAYOUT_FONT_LARGE] = 24;
    m.line_gap_px[LAYOUT_FONT_SMALL] = 6;
    m.line_gap_px[LAYOUT_FONT_LARGE] = 8;
    m.para_gap_px[LAYOUT_FONT_SMALL] = 12;
    m.para_gap_px[LAYOUT_FONT_LARGE] = 16;
    m.burasage_px = 0; /* Default to oikomi; callers may set to font_px for hanging punctuation */
    m.measure = NULL;
    m.measure_ctx = NULL;
    return m;
}

bool layout_cache_matches(const layout_cache_t *cache,
                          const char *article_id,
                          uint32_t digest_revision,
                          layout_orientation_t orientation,
                          layout_font_scale_t font_scale)
{
    if (!cache || !cache->valid || !article_id) {
        return false;
    }
    return cache->digest_revision == digest_revision &&
           cache->orientation == orientation &&
           cache->font_scale == font_scale &&
           strncmp(cache->article_id, article_id, LAYOUT_MAX_ARTICLE_ID) == 0;
}

static void append_block(layout_cache_t *cache,
                         layout_block_kind_t kind,
                         uint16_t para_index,
                         const char *text,
                         const kinsoku_config_t *kcfg,
                         uint16_t line_height_px,
                         uint16_t para_gap_px,
                         uint16_t *cur_y,
                         bool *page_started,
                         kinsoku_line_t *tmp)
{
    if (!text || text[0] == '\0' || !tmp) {
        return;
    }
    size_t text_len = strlen(text);
    size_t n = kinsoku_break_paragraph(text, text_len, kcfg, tmp, LAYOUT_MAX_LINES);
    if (n > LAYOUT_MAX_LINES) {
        n = LAYOUT_MAX_LINES;
    }

    for (size_t i = 0; i < n; i++) {
        if (cache->line_count >= LAYOUT_MAX_LINES) {
            break;
        }

        /* Start new page if needed */
        if (!*page_started || (*cur_y + line_height_px > cache->content_h_px &&
                               cache->pages[cache->page_count - 1].line_count > 0)) {
            if (cache->page_count >= LAYOUT_MAX_PAGES) {
                break;
            }
            cache->pages[cache->page_count].first_line = (uint16_t)cache->line_count;
            cache->pages[cache->page_count].line_count = 0;
            cache->page_count++;
            *cur_y = 0;
            *page_started = true;
        }

        layout_line_t *dst = &cache->lines[cache->line_count];
        dst->kind = kind;
        dst->paragraph_index = para_index;
        dst->byte_offset = tmp[i].byte_offset;
        dst->byte_len = tmp[i].byte_len;
        dst->y_px = *cur_y;
        dst->height_px = line_height_px;
        dst->width_px = tmp[i].width_px;

        cache->line_count++;
        cache->pages[cache->page_count - 1].line_count++;
        *cur_y = (uint16_t)(*cur_y + line_height_px);
    }

    /* Add paragraph gap if it still fits on current page; otherwise next block flips page */
    if (*page_started && *cur_y > 0) {
        *cur_y = (uint16_t)(*cur_y + para_gap_px);
    }
}

bool layout_paginate_article(layout_cache_t *cache,
                             const layout_article_view_t *article,
                             uint32_t digest_revision,
                             layout_orientation_t orientation,
                             layout_font_scale_t font_scale,
                             const layout_metrics_t *metrics)
{
    if (!cache || !article || !article->article_id || !metrics) {
        return false;
    }

    if (layout_cache_matches(cache, article->article_id, digest_revision, orientation, font_scale)) {
        cache->cache_hits++;
        return true;
    }

    /* Cache miss: recompute */
    const uint32_t prev_hits = cache->cache_hits;
    const uint32_t prev_recomputes = cache->recompute_count;

    cache->valid = false;
    cache->line_count = 0;
    cache->page_count = 0;

    const int fidx = (font_scale == LAYOUT_FONT_LARGE) ? 1 : 0;
    uint16_t font_px = metrics->font_px[fidx];
    if (font_px == 0) {
        font_px = (fidx == 1) ? 24u : 16u;
    }
    const uint16_t line_height_px = (uint16_t)(font_px + metrics->line_gap_px[fidx]);
    const uint16_t para_gap_px = metrics->para_gap_px[fidx];

    if (orientation == LAYOUT_ORIENT_LANDSCAPE) {
        cache->viewport_w_px = metrics->panel_long_px;
        cache->viewport_h_px = metrics->panel_short_px;
    } else {
        cache->viewport_w_px = metrics->panel_short_px;
        cache->viewport_h_px = metrics->panel_long_px;
    }

    if (cache->viewport_w_px <= (uint16_t)(2u * metrics->margin_x_px) ||
        cache->viewport_h_px <= (uint16_t)(metrics->header_h_px + metrics->footer_h_px)) {
        return false;
    }

    cache->content_w_px = (uint16_t)(cache->viewport_w_px - 2u * metrics->margin_x_px);
    cache->content_h_px = (uint16_t)(cache->viewport_h_px - metrics->header_h_px - metrics->footer_h_px);

    kinsoku_config_t kcfg;
    kcfg.max_width_px = cache->content_w_px;
    kcfg.burasage_px = metrics->burasage_px;
    if (metrics->measure) {
        kcfg.measure = metrics->measure;
        kcfg.measure_ctx = metrics->measure_ctx;
    } else {
        kcfg.measure = kinsoku_default_measure;
        kcfg.measure_ctx = &font_px;
    }

    kinsoku_line_t *tmp_lines = (kinsoku_line_t *)layout_calloc(LAYOUT_MAX_LINES, sizeof(*tmp_lines));
    if (!tmp_lines) {
        return false;
    }

    uint16_t cur_y = 0;
    bool page_started = false;

    append_block(cache, LAYOUT_BLOCK_TITLE, 0, article->title,
                 &kcfg, line_height_px, para_gap_px, &cur_y, &page_started, tmp_lines);
    append_block(cache, LAYOUT_BLOCK_LEAD, 0, article->lead,
                 &kcfg, line_height_px, para_gap_px, &cur_y, &page_started, tmp_lines);

    for (size_t p = 0; p < article->paragraph_count; p++) {
        append_block(cache, LAYOUT_BLOCK_PARAGRAPH, (uint16_t)p,
                     article->paragraphs ? article->paragraphs[p] : NULL,
                     &kcfg, line_height_px, para_gap_px, &cur_y, &page_started, tmp_lines);
    }

    layout_free(tmp_lines);

    /* Guarantee at least 1 empty page for empty articles */
    if (cache->page_count == 0) {
        cache->pages[0].first_line = 0;
        cache->pages[0].line_count = 0;
        cache->page_count = 1;
    }

    strncpy(cache->article_id, article->article_id, LAYOUT_MAX_ARTICLE_ID - 1);
    cache->article_id[LAYOUT_MAX_ARTICLE_ID - 1] = '\0';
    cache->digest_revision = digest_revision;
    cache->orientation = orientation;
    cache->font_scale = font_scale;
    cache->valid = true;
    cache->cache_hits = prev_hits;
    cache->recompute_count = prev_recomputes + 1u;
    return true;
}
