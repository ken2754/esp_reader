#ifndef EPAPER_UI_STATE_H
#define EPAPER_UI_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "epd_hal.h"
#include "font_renderer.h"
#include "layout_engine.h"
#include "news_models.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UI_MAX_CATEGORIES 8u /**< 5 known categories + fallback "other" (+ headroom) */

typedef enum {
    UI_SCREEN_CATEGORIES = 0, /**< Top-level category list (default initial screen) */
    UI_SCREEN_LIST       = 1, /**< Articles within selected category (row 0 is "..") */
    UI_SCREEN_READER     = 2  /**< Paginated article reader */
} ui_screen_t;

typedef enum {
    UI_EV_NONE = 0,
    UI_EV_NEXT,          /**< Next category (Categories), row (List), or page (Reader) */
    UI_EV_PREV,          /**< Previous category (Categories), row (List), or page (Reader) */
    UI_EV_SELECT,        /**< Enter category (Categories), or ".." back / open article (List) */
    UI_EV_BACK,          /**< Return from Reader to List */
    UI_EV_STAR,          /**< Toggle Star with immediate partial/region EPD feedback */
    UI_EV_TOGGLE_ORIENT, /**< Toggle Portrait <-> Landscape (invalidates layout cache) */
    UI_EV_TOGGLE_FONT    /**< Toggle Font Scale 1 <-> 2 (invalidates layout cache) */
} ui_event_t;

typedef enum {
    UI_POWER_ACTIVE   = 0, /**< Awake and ready for reading */
    UI_POWER_SYNCING  = 1, /**< Wi-Fi / Sync API active */
    UI_POWER_SLEEPING = 2  /**< Entering deep sleep ("SLP" visible on EPD) */
} ui_power_mode_t;

typedef struct {
    bool available;         /**< True if PMIC battery reading is valid */
    int battery_pct;        /**< 0..100, or <0 if unavailable */
    bool charging;          /**< True if charging / VBUS present and not discharging */
    ui_power_mode_t mode;   /**< Current power/sync/sleep mode */
} ui_power_status_t;

typedef struct {
    const char *key;      /**< Canonical key ("physics", "maker", "yokohama", "ai_google", "watch", "other") */
    const char *label;    /**< Concise Japanese category label */
    size_t article_count; /**< Number of articles belonging to this category (>= 1) */
} ui_category_entry_t;

typedef struct {
    ui_screen_t screen;
    size_t selected_category; /**< Cursor index into categories[0..category_count-1] */
    size_t selected_list_row; /**< Cursor in UI_SCREEN_LIST: 0 = "..", 1..cat_count = articles */
    size_t selected_index;    /**< Underlying digest->articles[] index for active article */
    size_t current_page;

    ui_category_entry_t categories[UI_MAX_CATEGORIES];
    size_t category_count;

    const digest_doc_t *digest;
    device_state_t *state;
    epd_hal_t *epd;
    font_renderer_t *font;
    layout_cache_t *layout_cache;
    layout_metrics_t metrics;
    ui_power_status_t power;
} ui_ctx_t;

/**
 * Initialize UI state machine, build the category tree, and perform the
 * initial render of UI_SCREEN_CATEGORIES.
 */
bool ui_init(ui_ctx_t *ui,
             const digest_doc_t *digest,
             device_state_t *state,
             epd_hal_t *epd,
             font_renderer_t *font,
             layout_cache_t *layout_cache);

/**
 * Rebuild the category tree after digest_latest.json is reloaded (e.g. timer
 * or manual Wi-Fi sync), clamp any stale indices safely, switch to
 * UI_SCREEN_CATEGORIES, and perform a full EPD refresh. Preserves `ui->power`.
 */
bool ui_handle_digest_reloaded(ui_ctx_t *ui);

/**
 * Update the cached battery/power indicator state stored in `ui->power`.
 * Does not trigger an EPD flush on its own; call ui_render() or
 * ui_refresh_power_badge() to display it.
 */
void ui_set_power_status(ui_ctx_t *ui, const ui_power_status_t *st);

/**
 * Format a concise ASCII-only status badge for the top-right header bar
 * (e.g. "85%", "CHG 85% SLP", "85% SYNC", "--% SLP").
 * Returns length written (excluding NUL), or 0 on invalid arguments.
 */
size_t ui_format_power_status(const ui_power_status_t *st, char *out, size_t out_cap);

/**
 * Return the number of currently starred articles in category `cat_idx`.
 */
size_t ui_category_starred_count(const ui_ctx_t *ui, size_t cat_idx);

/**
 * Format a category row string (e.g. "[物理] 理論・量子・素粒子 (8) ★1").
 * Returns length written (excluding NUL), or 0 on invalid arguments.
 */
size_t ui_format_category_row(const ui_ctx_t *ui, size_t cat_idx, char *out, size_t out_cap);

/**
 * Compute the 8-pixel-aligned header power badge rectangle for the current
 * screen and orientation (placed left of the Star badge on Reader screen).
 */
epd_rect_t ui_power_badge_rect(const ui_ctx_t *ui);

/**
 * Redraw and partially flush only the header power status badge region.
 */
bool ui_refresh_power_badge(ui_ctx_t *ui);

/**
 * Set power mode to UI_POWER_SLEEPING, draw "SLP" into the header bar, and
 * trigger a partial EPD flush so the user sees the panel is sleeping.
 */
bool ui_show_sleep_indicator(ui_ctx_t *ui);

/**
 * Process a logical user input event.
 * Returns true if the event caused a state/UI update.
 */
bool ui_handle_event(ui_ctx_t *ui, ui_event_t ev);

/**
 * Render the active screen into the 1bpp framebuffer and flush the EPD.
 */
bool ui_render(ui_ctx_t *ui, epd_refresh_mode_t mode);

/**
 * Compute the Star icon badge rectangle for partial/region refresh in the
 * current screen and orientation. Returns {0,0,0,0} on UI_SCREEN_CATEGORIES
 * or row 0 ("..") of UI_SCREEN_LIST.
 */
epd_rect_t ui_star_badge_rect(const ui_ctx_t *ui);

/**
 * Map a digest article `category` string ("physics", "maker", "yokohama",
 * "ai_google", "watch") to a concise Japanese badge (e.g. "[物理]", "[工作]",
 * "[横浜]", "[AI]", "[追跡]"). Returns "" if category is NULL or unknown.
 */
const char *ui_category_badge(const char *category);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_UI_STATE_H */
