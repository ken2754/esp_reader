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

typedef enum {
    UI_SCREEN_LIST   = 0, /**< Fast triage article list */
    UI_SCREEN_READER = 1  /**< Paginated article reader */
} ui_screen_t;

typedef enum {
    UI_EV_NONE = 0,
    UI_EV_NEXT,          /**< Next item (List) or next page (Reader) */
    UI_EV_PREV,          /**< Previous item (List) or previous page (Reader) */
    UI_EV_SELECT,        /**< Open selected article in Reader */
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
    ui_screen_t screen;
    size_t selected_index;
    size_t current_page;

    const digest_doc_t *digest;
    device_state_t *state;
    epd_hal_t *epd;
    font_renderer_t *font;
    layout_cache_t *layout_cache;
    layout_metrics_t metrics;
    ui_power_status_t power;
} ui_ctx_t;

/**
 * Initialize UI state machine and perform initial list render.
 */
bool ui_init(ui_ctx_t *ui,
             const digest_doc_t *digest,
             device_state_t *state,
             epd_hal_t *epd,
             font_renderer_t *font,
             layout_cache_t *layout_cache);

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
 * current screen and orientation.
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
