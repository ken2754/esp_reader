#include "ui_state.h"

#include <stdio.h>
#include <string.h>

static bool is_landscape(const ui_ctx_t *ui)
{
    return ui && ui->state && ui->state->pref_orient == LAYOUT_ORIENT_LANDSCAPE;
}

static font_id_t active_font_id(const ui_ctx_t *ui)
{
    return (ui && ui->state && ui->state->pref_font_scale == 2) ? FONT_ID_LARGE : FONT_ID_SMALL;
}

static uint16_t viewport_w(const ui_ctx_t *ui)
{
    return is_landscape(ui) ? ui->metrics.panel_long_px : ui->metrics.panel_short_px;
}

static uint16_t viewport_h(const ui_ctx_t *ui)
{
    return is_landscape(ui) ? ui->metrics.panel_short_px : ui->metrics.panel_long_px;
}

static void draw_star_badge(ui_ctx_t *ui, epd_rect_t rect, bool starred)
{
    bool land = is_landscape(ui);
    /* Clear badge region to white first */
    epd_hal_fill_rect(ui->epd, rect, false, land);
    if (starred) {
        /* Filled 1bpp star badge */
        epd_rect_t inner = {
            (uint16_t)(rect.x + 2),
            (uint16_t)(rect.y + 2),
            (uint16_t)(rect.w > 4 ? rect.w - 4 : rect.w),
            (uint16_t)(rect.h > 4 ? rect.h - 4 : rect.h)
        };
        epd_hal_fill_rect(ui->epd, inner, true, land);
    } else {
        /* Hollow 1bpp outline badge */
        epd_rect_t top    = { rect.x, rect.y, rect.w, 2 };
        epd_rect_t bottom = { rect.x, (uint16_t)(rect.y + rect.h - 2), rect.w, 2 };
        epd_rect_t left   = { rect.x, rect.y, 2, rect.h };
        epd_rect_t right  = { (uint16_t)(rect.x + rect.w - 2), rect.y, 2, rect.h };
        epd_hal_fill_rect(ui->epd, top, true, land);
        epd_hal_fill_rect(ui->epd, bottom, true, land);
        epd_hal_fill_rect(ui->epd, left, true, land);
        epd_hal_fill_rect(ui->epd, right, true, land);
    }
}

static uint16_t list_row_height(const ui_ctx_t *ui)
{
    const font_id_t fid = active_font_id(ui);
    const uint16_t min_h = (fid == FONT_ID_LARGE) ? 56u : 44u;
    const uint16_t fpx = (ui && ui->font) ? ui->font->font_px[fid] : 0u;
    const uint16_t needed = (uint16_t)(fpx + 16u);
    return (needed > min_h) ? needed : min_h;
}

static void sync_font_metrics(const font_renderer_t *font, layout_metrics_t *metrics)
{
    if (!font || !metrics) {
        return;
    }
    if (font->font_px[FONT_ID_SMALL] > metrics->font_px[LAYOUT_FONT_SMALL]) {
        metrics->font_px[LAYOUT_FONT_SMALL] = font->font_px[FONT_ID_SMALL];
    }
    if (font->font_px[FONT_ID_LARGE] > metrics->font_px[LAYOUT_FONT_LARGE]) {
        metrics->font_px[LAYOUT_FONT_LARGE] = font->font_px[FONT_ID_LARGE];
    }
}

static const struct {
    const char *key;
    const char *badge;
    const char *label;
} k_known_categories[] = {
    { "physics",   "[物理]", "[物理] 理論・量子・素粒子" },
    { "maker",     "[工作]", "[工作] ZMK・ESP32" },
    { "yokohama",  "[横浜]", "[横浜] 観光・イベント" },
    { "ai_google", "[AI]",   "[AI] Gemini・Antigravity" },
    { "watch",     "[追跡]", "[追跡] スター連動" },
};

#define KNOWN_CATEGORY_COUNT (sizeof(k_known_categories) / sizeof(k_known_categories[0]))

static const char k_other_key[]   = "other";
static const char k_other_label[] = "[他] その他";

static const char *canonical_category_key(const char *raw_category)
{
    if (raw_category && raw_category[0] != '\0') {
        for (size_t i = 0; i < KNOWN_CATEGORY_COUNT; i++) {
            if (strcmp(raw_category, k_known_categories[i].key) == 0) {
                return k_known_categories[i].key;
            }
        }
    }
    return k_other_key;
}

static bool article_matches_category(const digest_article_t *art, const char *cat_key)
{
    if (!art || !cat_key) {
        return false;
    }
    return strcmp(canonical_category_key(art->category), cat_key) == 0;
}

static void rebuild_categories(ui_ctx_t *ui)
{
    if (!ui) {
        return;
    }
    ui->category_count = 0;
    if (!ui->digest || ui->digest->article_count == 0) {
        return;
    }

    for (size_t i = 0; i < KNOWN_CATEGORY_COUNT && ui->category_count < UI_MAX_CATEGORIES; i++) {
        size_t cnt = 0;
        for (size_t a = 0; a < ui->digest->article_count; a++) {
            if (article_matches_category(&ui->digest->articles[a], k_known_categories[i].key)) {
                cnt++;
            }
        }
        if (cnt > 0) {
            ui->categories[ui->category_count].key = k_known_categories[i].key;
            ui->categories[ui->category_count].label = k_known_categories[i].label;
            ui->categories[ui->category_count].article_count = cnt;
            ui->category_count++;
        }
    }

    /* Fallback bucket for articles with unknown or empty category */
    size_t other_cnt = 0;
    for (size_t a = 0; a < ui->digest->article_count; a++) {
        if (article_matches_category(&ui->digest->articles[a], k_other_key)) {
            other_cnt++;
        }
    }
    if (other_cnt > 0 && ui->category_count < UI_MAX_CATEGORIES) {
        ui->categories[ui->category_count].key = k_other_key;
        ui->categories[ui->category_count].label = k_other_label;
        ui->categories[ui->category_count].article_count = other_cnt;
        ui->category_count++;
    }
}

static bool resolve_category_article_index(const ui_ctx_t *ui,
                                           size_t cat_idx,
                                           size_t row_1based,
                                           size_t *out_article_idx)
{
    if (!ui || !ui->digest || cat_idx >= ui->category_count || row_1based == 0) {
        return false;
    }
    const char *key = ui->categories[cat_idx].key;
    size_t seen = 0;
    for (size_t a = 0; a < ui->digest->article_count; a++) {
        if (article_matches_category(&ui->digest->articles[a], key)) {
            seen++;
            if (seen == row_1based) {
                if (out_article_idx) {
                    *out_article_idx = a;
                }
                return true;
            }
        }
    }
    return false;
}

static void sync_selected_index(ui_ctx_t *ui)
{
    size_t resolved = 0;
    if (ui->selected_list_row > 0 &&
        resolve_category_article_index(ui, ui->selected_category, ui->selected_list_row, &resolved)) {
        ui->selected_index = resolved;
    } else if (ui->category_count > 0 &&
               resolve_category_article_index(ui, ui->selected_category, 1u, &resolved)) {
        ui->selected_index = resolved;
    } else {
        ui->selected_index = 0;
    }
}

size_t ui_category_starred_count(const ui_ctx_t *ui, size_t cat_idx)
{
    if (!ui || !ui->digest || !ui->state || cat_idx >= ui->category_count) {
        return 0;
    }
    const char *key = ui->categories[cat_idx].key;
    size_t starred = 0;
    for (size_t a = 0; a < ui->digest->article_count; a++) {
        const digest_article_t *art = &ui->digest->articles[a];
        if (article_matches_category(art, key) && device_state_is_starred(ui->state, art->id)) {
            starred++;
        }
    }
    return starred;
}

size_t ui_format_category_row(const ui_ctx_t *ui, size_t cat_idx, char *out, size_t out_cap)
{
    if (!out || out_cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (!ui || cat_idx >= ui->category_count) {
        return 0;
    }
    const ui_category_entry_t *cat = &ui->categories[cat_idx];
    const size_t starred = ui_category_starred_count(ui, cat_idx);
    int n = 0;
    if (starred > 0) {
        n = snprintf(out, out_cap, "%s (%u) ★%u",
                     cat->label,
                     (unsigned)cat->article_count,
                     (unsigned)starred);
    } else {
        n = snprintf(out, out_cap, "%s (%u)",
                     cat->label,
                     (unsigned)cat->article_count);
    }
    if (n < 0) {
        out[0] = '\0';
        return 0;
    }
    if ((size_t)n >= out_cap) {
        return out_cap - 1u;
    }
    return (size_t)n;
}

epd_rect_t ui_star_badge_rect(const ui_ctx_t *ui)
{
    epd_rect_t empty = { 0, 0, 0, 0 };
    if (!ui) {
        return empty;
    }
    const uint16_t vw = viewport_w(ui);
    if (ui->screen == UI_SCREEN_READER) {
        /* Top-right header star badge, 8-pixel aligned for SSD1677 partial refresh */
        epd_rect_t r = {
            (uint16_t)((vw - 40u) & ~7u),
            6u,
            24u,
            24u
        };
        return r;
    }
    if (ui->screen == UI_SCREEN_LIST && ui->selected_list_row > 0) {
        /* List screen: star badge on the currently selected article row */
        const uint16_t row_h = list_row_height(ui);
        const uint16_t header_h = ui->metrics.header_h_px;
        const uint16_t max_rows = (uint16_t)((viewport_h(ui) - header_h - ui->metrics.footer_h_px) / row_h);
        const size_t visible_row = (max_rows > 0) ? (ui->selected_list_row % max_rows) : 0;
        epd_rect_t r = {
            (uint16_t)((vw - 40u) & ~7u),
            (uint16_t)(header_h + visible_row * row_h + 8u),
            24u,
            24u
        };
        return r;
    }

    return empty;
}

size_t ui_format_power_status(const ui_power_status_t *st, char *out, size_t out_cap)
{
    if (!out || out_cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (!st) {
        return 0;
    }

    const char *chg = st->charging ? "CHG " : "";
    const char *mode_suffix = "";
    if (st->mode == UI_POWER_SYNCING) {
        mode_suffix = " SYNC";
    } else if (st->mode == UI_POWER_SLEEPING) {
        mode_suffix = " SLP";
    }

    int n = 0;
    if (st->available && st->battery_pct >= 0 && st->battery_pct <= 100) {
        n = snprintf(out, out_cap, "%s%d%%%s", chg, st->battery_pct, mode_suffix);
    } else {
        n = snprintf(out, out_cap, "%s--%%%s", chg, mode_suffix);
    }

    if (n < 0) {
        out[0] = '\0';
        return 0;
    }
    if ((size_t)n >= out_cap) {
        return out_cap - 1u;
    }
    return (size_t)n;
}

epd_rect_t ui_power_badge_rect(const ui_ctx_t *ui)
{
    epd_rect_t r = { 0, 4u, 144u, 26u };
    if (!ui) {
        return r;
    }
    const uint16_t vw = viewport_w(ui);
    const uint16_t w = 144u; /* Fits "CHG 100% SYNC" cleanly at 16px */

    uint16_t right_edge = (uint16_t)(vw > ui->metrics.margin_x_px
                                         ? vw - ui->metrics.margin_x_px
                                         : vw);
    if (ui->screen == UI_SCREEN_READER) {
        epd_rect_t star = ui_star_badge_rect(ui);
        right_edge = (star.x > 8u) ? (uint16_t)(star.x - 8u) : 0u;
    }

    uint16_t x = (right_edge > w) ? (uint16_t)(right_edge - w) : 0u;
    x = (uint16_t)(x & ~7u); /* 8-pixel aligned for SSD1677 partial refresh */

    r.x = x;
    r.y = 4u;
    r.w = w;
    r.h = 26u;
    return r;
}

static void draw_power_badge(ui_ctx_t *ui)
{
    if (!ui || !ui->epd || !ui->font) {
        return;
    }
    const bool land = is_landscape(ui);
    epd_rect_t rect = ui_power_badge_rect(ui);
    epd_hal_fill_rect(ui->epd, rect, false, land);

    char label[24];
    size_t len = ui_format_power_status(&ui->power, label, sizeof(label));
    if (len == 0) {
        return;
    }

    /* Right-align label inside the power badge rectangle */
    uint16_t text_w = 0;
    const uint8_t *p = (const uint8_t *)label;
    for (size_t i = 0; i < len; i++) {
        glyph_bitmap_t g;
        if (font_get_glyph(ui->font, FONT_ID_SMALL, p[i], &g)) {
            text_w = (uint16_t)(text_w + g.advance_px);
        }
    }
    uint16_t draw_x = (rect.w > text_w)
                          ? (uint16_t)(rect.x + rect.w - text_w - 2u)
                          : rect.x;
    font_renderer_draw_slice(ui->font, ui->epd, FONT_ID_SMALL,
                             draw_x, 6u, label, len, land);
}

void ui_set_power_status(ui_ctx_t *ui, const ui_power_status_t *st)
{
    if (!ui || !st) {
        return;
    }
    ui->power = *st;
}

bool ui_refresh_power_badge(ui_ctx_t *ui)
{
    if (!ui || !ui->epd || !ui->font) {
        return false;
    }
    draw_power_badge(ui);
    return epd_hal_flush_region(ui->epd, ui_power_badge_rect(ui), is_landscape(ui));
}

bool ui_show_sleep_indicator(ui_ctx_t *ui)
{
    if (!ui || !ui->epd || !ui->font) {
        return false;
    }
    ui->power.mode = UI_POWER_SLEEPING;
    return ui_refresh_power_badge(ui);
}

static bool ensure_reader_layout(ui_ctx_t *ui)
{
    if (!ui->digest || ui->digest->article_count == 0 ||
        ui->selected_index >= ui->digest->article_count) {
        return false;
    }

    const digest_article_t *art = &ui->digest->articles[ui->selected_index];
    layout_article_view_t view = {
        .article_id = art->id,
        .title = art->title,
        .lead = art->lead,
        .paragraphs = (const char *const *)art->paragraphs,
        .paragraph_count = art->paragraph_count,
    };

    font_measure_ctx_t mctx = {
        .fr = ui->font,
        .font_id = active_font_id(ui),
    };
    layout_metrics_t metrics = ui->metrics;
    sync_font_metrics(ui->font, &metrics);
    metrics.measure = font_renderer_measure_cb;
    metrics.measure_ctx = &mctx;

    bool ok = layout_paginate_article(ui->layout_cache,
                                      &view,
                                      ui->digest->revision,
                                      ui->state->pref_orient,
                                      device_state_layout_font(ui->state),
                                      &metrics);
    if (ok && ui->current_page >= ui->layout_cache->page_count) {
        ui->current_page = ui->layout_cache->page_count - 1u;
    }
    return ok;
}

const char *ui_category_badge(const char *category)
{
    if (!category || category[0] == '\0') {
        return "";
    }
    for (size_t i = 0; i < KNOWN_CATEGORY_COUNT; i++) {
        if (strcmp(category, k_known_categories[i].key) == 0) {
            return k_known_categories[i].badge;
        }
    }
    return "";
}

static void render_categories_screen(ui_ctx_t *ui)
{
    const bool land = is_landscape(ui);
    const font_id_t fid = active_font_id(ui);
    const uint16_t vw = viewport_w(ui);
    const uint16_t vh = viewport_h(ui);

    epd_hal_clear(ui->epd, true);

    /* Header bar */
    const char *edition = (ui->digest && ui->digest->edition[0]) ? ui->digest->edition : "NO DIGEST";
    font_renderer_draw_slice(ui->font, ui->epd, FONT_ID_SMALL,
                             ui->metrics.margin_x_px, 6, edition, strlen(edition), land);
    draw_power_badge(ui);
    epd_rect_t sep = { 0, (uint16_t)(ui->metrics.header_h_px - 2u), vw, 2 };
    epd_hal_fill_rect(ui->epd, sep, true, land);

    if (ui->category_count == 0) {
        const char *empty_msg = "記事がありません";
        font_renderer_draw_slice(ui->font, ui->epd, fid,
                                 ui->metrics.margin_x_px,
                                 (uint16_t)(ui->metrics.header_h_px + 12u),
                                 empty_msg, strlen(empty_msg), land);
        return;
    }

    const uint16_t row_h = list_row_height(ui);
    const uint16_t avail_h = (uint16_t)(vh - ui->metrics.header_h_px - ui->metrics.footer_h_px);
    const size_t per_page = (row_h > 0) ? (size_t)(avail_h / row_h) : 1u;
    const size_t page_start = (per_page > 0) ? ((ui->selected_category / per_page) * per_page) : 0;

    for (size_t r = 0; r < per_page && (page_start + r) < ui->category_count; r++) {
        const size_t cat_idx = page_start + r;
        const uint16_t row_y = (uint16_t)(ui->metrics.header_h_px + r * row_h);

        if (cat_idx == ui->selected_category) {
            epd_rect_t cursor = { 4, (uint16_t)(row_y + 6), 6, (uint16_t)(row_h - 12) };
            epd_hal_fill_rect(ui->epd, cursor, true, land);
        }

        char row_buf[128];
        size_t len = ui_format_category_row(ui, cat_idx, row_buf, sizeof(row_buf));
        if (len > 0) {
            font_renderer_draw_slice(ui->font, ui->epd, fid,
                                     ui->metrics.margin_x_px, (uint16_t)(row_y + 8),
                                     row_buf, len, land);
        }
    }
}

static void render_list_screen(ui_ctx_t *ui)
{
    const bool land = is_landscape(ui);
    const font_id_t fid = active_font_id(ui);
    const uint16_t vw = viewport_w(ui);
    const uint16_t vh = viewport_h(ui);

    epd_hal_clear(ui->epd, true);

    /* Header bar: active category label */
    const char *hdr = "NO DIGEST";
    if (ui->category_count > 0 && ui->selected_category < ui->category_count) {
        hdr = ui->categories[ui->selected_category].label;
    } else if (ui->digest && ui->digest->edition[0]) {
        hdr = ui->digest->edition;
    }
    font_renderer_draw_slice(ui->font, ui->epd, FONT_ID_SMALL,
                             ui->metrics.margin_x_px, 6, hdr, strlen(hdr), land);
    draw_power_badge(ui);
    epd_rect_t sep = { 0, (uint16_t)(ui->metrics.header_h_px - 2u), vw, 2 };
    epd_hal_fill_rect(ui->epd, sep, true, land);

    const size_t cat_count = (ui->category_count > 0 && ui->selected_category < ui->category_count)
                                 ? ui->categories[ui->selected_category].article_count
                                 : 0u;
    const size_t total_rows = 1u + cat_count; /* Row 0 is ALWAYS ".." */

    const uint16_t row_h = list_row_height(ui);
    const uint16_t avail_h = (uint16_t)(vh - ui->metrics.header_h_px - ui->metrics.footer_h_px);
    const size_t per_page = (row_h > 0) ? (size_t)(avail_h / row_h) : 1u;
    const size_t page_start = (per_page > 0) ? ((ui->selected_list_row / per_page) * per_page) : 0;

    for (size_t r = 0; r < per_page && (page_start + r) < total_rows; r++) {
        const size_t row_idx = page_start + r;
        const uint16_t row_y = (uint16_t)(ui->metrics.header_h_px + r * row_h);

        /* Selection indicator bar on left */
        if (row_idx == ui->selected_list_row) {
            epd_rect_t cursor = { 4, (uint16_t)(row_y + 6), 6, (uint16_t)(row_h - 12) };
            epd_hal_fill_rect(ui->epd, cursor, true, land);
        }

        if (row_idx == 0) {
            const char *back_label = "..  (カテゴリ一覧へ戻る)";
            font_renderer_draw_slice(ui->font, ui->epd, fid,
                                     ui->metrics.margin_x_px, (uint16_t)(row_y + 8),
                                     back_label, strlen(back_label), land);
            continue;
        }

        size_t art_idx = 0;
        if (!resolve_category_article_index(ui, ui->selected_category, row_idx, &art_idx)) {
            continue;
        }
        const digest_article_t *art = &ui->digest->articles[art_idx];
        const bool starred = device_state_is_starred(ui->state, art->id);

        uint16_t text_x = ui->metrics.margin_x_px;
        const char *star_glyph = starred ? "★ " : "☆ ";
        uint16_t adv = font_renderer_draw_slice(
            ui->font, ui->epd, fid,
            text_x, (uint16_t)(row_y + 8),
            star_glyph, strlen(star_glyph), land);
        text_x = (uint16_t)(text_x + adv + 4u);

        if (art->title) {
            font_renderer_draw_slice(ui->font, ui->epd, fid,
                                     text_x, (uint16_t)(row_y + 8),
                                     art->title, strlen(art->title), land);
        }

        epd_rect_t badge = { (uint16_t)((vw - 40u) & ~7u), (uint16_t)(row_y + 8u), 24u, 24u };
        draw_star_badge(ui, badge, starred);
    }
}

static void render_reader_screen(ui_ctx_t *ui)
{
    const bool land = is_landscape(ui);
    const font_id_t fid = active_font_id(ui);
    const uint16_t vw = viewport_w(ui);
    const uint16_t vh = viewport_h(ui);

    epd_hal_clear(ui->epd, true);

    if (!ensure_reader_layout(ui)) {
        return;
    }

    const digest_article_t *art = &ui->digest->articles[ui->selected_index];

    /* Header: category badge + source + Star badge */
    uint16_t hdr_x = ui->metrics.margin_x_px;
    const char *cat_badge = ui_category_badge(art->category);
    if (cat_badge[0] != '\0') {
        uint16_t adv = font_renderer_draw_slice(
            ui->font, ui->epd, FONT_ID_SMALL,
            hdr_x, 6, cat_badge, strlen(cat_badge), land);
        hdr_x = (uint16_t)(hdr_x + adv + 6u);
    }
    if (art->source) {
        font_renderer_draw_slice(ui->font, ui->epd, FONT_ID_SMALL,
                                 hdr_x, 6,
                                 art->source, strlen(art->source), land);
    }
    draw_power_badge(ui);
    draw_star_badge(ui, ui_star_badge_rect(ui), device_state_is_starred(ui->state, art->id));
    epd_rect_t sep = { 0, (uint16_t)(ui->metrics.header_h_px - 2u), vw, 2 };
    epd_hal_fill_rect(ui->epd, sep, true, land);

    /* Render paginated lines for current_page */
    const layout_page_t *page = &ui->layout_cache->pages[ui->current_page];
    for (uint16_t i = 0; i < page->line_count; i++) {
        const layout_line_t *ln = &ui->layout_cache->lines[page->first_line + i];
        const char *src_text = NULL;
        if (ln->kind == LAYOUT_BLOCK_TITLE) {
            src_text = art->title;
        } else if (ln->kind == LAYOUT_BLOCK_LEAD) {
            src_text = art->lead;
        } else if (ln->kind == LAYOUT_BLOCK_PARAGRAPH && ln->paragraph_index < art->paragraph_count) {
            src_text = art->paragraphs[ln->paragraph_index];
        }
        if (src_text && ln->byte_len > 0) {
            font_renderer_draw_slice(ui->font, ui->epd, fid,
                                     ui->metrics.margin_x_px,
                                     (uint16_t)(ui->metrics.header_h_px + ln->y_px),
                                     src_text + ln->byte_offset, ln->byte_len, land);
        }
    }

    /* Footer: page indicator */
    char footer[32];
    snprintf(footer, sizeof(footer), "%u/%u",
             (unsigned)(ui->current_page + 1u),
             (unsigned)ui->layout_cache->page_count);
    font_renderer_draw_slice(ui->font, ui->epd, FONT_ID_SMALL,
                             ui->metrics.margin_x_px,
                             (uint16_t)(vh - ui->metrics.footer_h_px + 4u),
                             footer, strlen(footer), land);
}

bool ui_render(ui_ctx_t *ui, epd_refresh_mode_t mode)
{
    if (!ui || !ui->epd || !ui->state || !ui->font || !ui->layout_cache) {
        return false;
    }
    if (ui->screen == UI_SCREEN_READER) {
        render_reader_screen(ui);
    } else if (ui->screen == UI_SCREEN_LIST) {
        render_list_screen(ui);
    } else {
        render_categories_screen(ui);
    }
    return epd_hal_flush(ui->epd, mode);
}

bool ui_handle_digest_reloaded(ui_ctx_t *ui)
{
    if (!ui || !ui->state || !ui->epd || !ui->font || !ui->layout_cache) {
        return false;
    }
    rebuild_categories(ui);
    ui->screen = UI_SCREEN_CATEGORIES;
    if (ui->category_count == 0) {
        ui->selected_category = 0;
    } else if (ui->selected_category >= ui->category_count) {
        ui->selected_category = ui->category_count - 1u;
    }
    ui->selected_list_row = 0;
    ui->current_page = 0;
    sync_selected_index(ui);
    return ui_render(ui, EPD_REFRESH_FULL);
}

bool ui_init(ui_ctx_t *ui,
             const digest_doc_t *digest,
             device_state_t *state,
             epd_hal_t *epd,
             font_renderer_t *font,
             layout_cache_t *layout_cache)
{
    if (!ui || !state || !epd || !font || !layout_cache) {
        return false;
    }
    memset(ui, 0, sizeof(*ui));
    ui->screen = UI_SCREEN_CATEGORIES;
    ui->selected_category = 0;
    ui->selected_list_row = 0;
    ui->selected_index = 0;
    ui->current_page = 0;
    ui->digest = digest;
    ui->state = state;
    ui->epd = epd;
    ui->font = font;
    ui->layout_cache = layout_cache;
    ui->metrics = layout_default_metrics(EPD_PANEL_SHORT_PX, EPD_PANEL_LONG_PX);
    ui->power.available = false;
    ui->power.battery_pct = -1;
    ui->power.charging = false;
    ui->power.mode = UI_POWER_ACTIVE;
    sync_font_metrics(font, &ui->metrics);
    rebuild_categories(ui);
    sync_selected_index(ui);

    return ui_render(ui, EPD_REFRESH_FULL);
}

bool ui_handle_event(ui_ctx_t *ui, ui_event_t ev)
{
    if (!ui || !ui->state || !ui->epd || !ui->layout_cache) {
        return false;
    }

    switch (ev) {
    case UI_EV_NEXT:
        if (ui->screen == UI_SCREEN_CATEGORIES) {
            if (ui->category_count == 0 || ui->selected_category + 1u >= ui->category_count) {
                return false;
            }
            ui->selected_category++;
            return ui_render(ui, EPD_REFRESH_FAST);
        } else if (ui->screen == UI_SCREEN_LIST) {
            const size_t cat_count = (ui->category_count > 0 && ui->selected_category < ui->category_count)
                                         ? ui->categories[ui->selected_category].article_count
                                         : 0u;
            const size_t total_rows = 1u + cat_count;
            if (ui->selected_list_row + 1u >= total_rows) {
                return false;
            }
            ui->selected_list_row++;
            sync_selected_index(ui);
            return ui_render(ui, EPD_REFRESH_FAST);
        } else {
            if (!ensure_reader_layout(ui) || ui->current_page + 1u >= ui->layout_cache->page_count) {
                return false;
            }
            ui->current_page++;
            return ui_render(ui, EPD_REFRESH_FAST);
        }

    case UI_EV_PREV:
        if (ui->screen == UI_SCREEN_CATEGORIES) {
            if (ui->selected_category == 0) {
                return false;
            }
            ui->selected_category--;
            return ui_render(ui, EPD_REFRESH_FAST);
        } else if (ui->screen == UI_SCREEN_LIST) {
            if (ui->selected_list_row == 0) {
                return false;
            }
            ui->selected_list_row--;
            sync_selected_index(ui);
            return ui_render(ui, EPD_REFRESH_FAST);
        } else {
            if (ui->current_page == 0) {
                return false;
            }
            ui->current_page--;
            return ui_render(ui, EPD_REFRESH_FAST);
        }

    case UI_EV_SELECT:
        if (ui->screen == UI_SCREEN_CATEGORIES) {
            if (ui->category_count == 0 || ui->selected_category >= ui->category_count) {
                return false;
            }
            ui->screen = UI_SCREEN_LIST;
            ui->selected_list_row = (ui->categories[ui->selected_category].article_count > 0) ? 1u : 0u;
            sync_selected_index(ui);
            return ui_render(ui, EPD_REFRESH_FAST);
        } else if (ui->screen == UI_SCREEN_LIST) {
            if (ui->selected_list_row == 0) {
                /* Uniform confirm on ".." returns to Category List, preserving selected_category */
                ui->screen = UI_SCREEN_CATEGORIES;
                return ui_render(ui, EPD_REFRESH_FAST);
            }
            size_t art_idx = 0;
            if (!resolve_category_article_index(ui, ui->selected_category, ui->selected_list_row, &art_idx)) {
                return false;
            }
            ui->selected_index = art_idx;
            ui->screen = UI_SCREEN_READER;
            ui->current_page = 0;
            device_state_mark_read(ui->state, ui->digest->articles[art_idx].id);
            return ui_render(ui, EPD_REFRESH_FAST);
        }
        return false;

    case UI_EV_BACK:
        if (ui->screen == UI_SCREEN_READER) {
            ui->screen = UI_SCREEN_LIST;
            return ui_render(ui, EPD_REFRESH_FAST);
        }
        return false;

    case UI_EV_STAR:
        if (ui->screen == UI_SCREEN_CATEGORIES) {
            return false;
        }
        if (ui->screen == UI_SCREEN_LIST && ui->selected_list_row == 0) {
            return false;
        }
        if (ui->digest && ui->digest->article_count > 0 && ui->selected_index < ui->digest->article_count) {
            const char *art_id = ui->digest->articles[ui->selected_index].id;
            bool now_starred = device_state_toggle_star(ui->state, art_id);
            /* Immediate local partial/region refresh (~0.6s) — no full screen flash! */
            epd_rect_t badge = ui_star_badge_rect(ui);
            draw_star_badge(ui, badge, now_starred);
            return epd_hal_flush_region(ui->epd, badge, is_landscape(ui));
        }
        return false;

    case UI_EV_TOGGLE_ORIENT:
        ui->state->pref_orient = (ui->state->pref_orient == LAYOUT_ORIENT_PORTRAIT)
                                     ? LAYOUT_ORIENT_LANDSCAPE
                                     : LAYOUT_ORIENT_PORTRAIT;
        ui->state->device_revision++;
        ui->state->dirty = true;
        layout_cache_invalidate(ui->layout_cache);
        return ui_render(ui, EPD_REFRESH_FULL);

    case UI_EV_TOGGLE_FONT:
        ui->state->pref_font_scale = (ui->state->pref_font_scale == 2) ? 1 : 2;
        ui->state->device_revision++;
        ui->state->dirty = true;
        layout_cache_invalidate(ui->layout_cache);
        return ui_render(ui, EPD_REFRESH_FAST);

    case UI_EV_NONE:
    default:
        return false;
    }
}
