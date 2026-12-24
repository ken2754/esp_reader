#ifndef EPAPER_LAYOUT_ENGINE_H
#define EPAPER_LAYOUT_ENGINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "kinsoku.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LAYOUT_MAX_LINES        1024u
#define LAYOUT_MAX_PAGES        64u
#define LAYOUT_MAX_ARTICLE_ID   64u

typedef enum {
    LAYOUT_ORIENT_PORTRAIT  = 0,
    LAYOUT_ORIENT_LANDSCAPE = 1
} layout_orientation_t;

typedef enum {
    LAYOUT_FONT_SMALL = 0,
    LAYOUT_FONT_LARGE = 1
} layout_font_scale_t;

typedef enum {
    LAYOUT_BLOCK_TITLE     = 0,
    LAYOUT_BLOCK_LEAD      = 1,
    LAYOUT_BLOCK_PARAGRAPH = 2
} layout_block_kind_t;

typedef struct {
    layout_block_kind_t kind;
    uint16_t paragraph_index; /**< Valid when kind == LAYOUT_BLOCK_PARAGRAPH */
    uint32_t byte_offset;     /**< Offset within the referenced block text */
    uint16_t byte_len;        /**< Byte length of the line */
    uint16_t y_px;            /**< Y coordinate relative to page content top */
    uint16_t height_px;       /**< Line height in pixels */
    uint16_t width_px;        /**< Rendered width in pixels */
} layout_line_t;

typedef struct {
    uint16_t first_line; /**< Index into layout_cache_t.lines[] */
    uint16_t line_count; /**< Number of lines on this page */
} layout_page_t;

typedef struct {
    const char *article_id;
    const char *title;
    const char *lead;
    const char *const *paragraphs;
    size_t paragraph_count;
} layout_article_view_t;

typedef struct {
    uint16_t panel_short_px;   /**< Narrow panel dimension in px (e.g. 480) */
    uint16_t panel_long_px;    /**< Long panel dimension in px (e.g. 800) */
    uint16_t margin_x_px;      /**< Left/right margin in px */
    uint16_t header_h_px;      /**< Top status/header bar height in px */
    uint16_t footer_h_px;      /**< Bottom page-indicator bar height in px */
    uint16_t font_px[2];       /**< Pixel heights for SMALL and LARGE */
    uint16_t line_gap_px[2];   /**< Extra vertical line spacing for SMALL and LARGE */
    uint16_t para_gap_px[2];   /**< Extra vertical paragraph spacing for SMALL and LARGE */
    uint16_t burasage_px;      /**< Extra right-margin allowance for hanging 、。 */
    kinsoku_measure_fn measure;
    void *measure_ctx;
} layout_metrics_t;

typedef struct {
    /* Cache key */
    bool valid;
    char article_id[LAYOUT_MAX_ARTICLE_ID];
    uint32_t digest_revision;
    layout_orientation_t orientation;
    layout_font_scale_t font_scale;

    /* Computed geometry */
    uint16_t viewport_w_px;
    uint16_t viewport_h_px;
    uint16_t content_w_px;
    uint16_t content_h_px;

    /* Paginated output */
    layout_line_t lines[LAYOUT_MAX_LINES];
    size_t line_count;
    layout_page_t pages[LAYOUT_MAX_PAGES];
    size_t page_count;

    /* Diagnostics for cache verification */
    uint32_t cache_hits;
    uint32_t recompute_count;
} layout_cache_t;

/**
 * Initialize a layout cache to an invalid/empty state.
 */
void layout_cache_init(layout_cache_t *cache);

/**
 * Explicitly invalidate the layout cache (e.g., after loading a new digest).
 */
void layout_cache_invalidate(layout_cache_t *cache);

/**
 * Return default layout metrics for a given panel size (short x long).
 */
layout_metrics_t layout_default_metrics(uint16_t panel_short_px, uint16_t panel_long_px);

/**
 * Check if the cache already matches the requested (article_id, digest_revision,
 * orientation, font_scale).
 */
bool layout_cache_matches(const layout_cache_t *cache,
                          const char *article_id,
                          uint32_t digest_revision,
                          layout_orientation_t orientation,
                          layout_font_scale_t font_scale);

/**
 * Ensure the layout cache holds paginated lines for `article` under the given
 * orientation, font scale, and digest revision.
 * - On cache hit: increments `cache->cache_hits` and returns true immediately.
 * - On cache miss: recomputes pagination using `kinsoku_break_paragraph`,
 *   updates cache key, increments `cache->recompute_count`, and returns true.
 */
bool layout_paginate_article(layout_cache_t *cache,
                             const layout_article_view_t *article,
                             uint32_t digest_revision,
                             layout_orientation_t orientation,
                             layout_font_scale_t font_scale,
                             const layout_metrics_t *metrics);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_LAYOUT_ENGINE_H */
