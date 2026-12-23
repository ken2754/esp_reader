#ifndef EPAPER_EPD_HAL_H
#define EPAPER_EPD_HAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "epd_pins.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Refresh mode for SSD1677 1bpp panel.
 * Strictly 1bpp Black/White only — no 2bpp/4-gray mode.
 */
typedef enum {
    EPD_REFRESH_FULL    = 0, /**< Full clean refresh (~3.5s, clears ghosting) */
    EPD_REFRESH_FAST    = 1, /**< Fast 1bpp refresh (~2.8s, page turns) */
    EPD_REFRESH_PARTIAL = 2  /**< Partial/region 1bpp refresh (~0.6s, Star toggle) */
} epd_refresh_mode_t;

typedef struct {
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
} epd_rect_t;

typedef struct {
    bool initialized;
    bool sleeping;                              /**< True while SSD1677 is in deep sleep (0x10 0x01) */
    uint8_t framebuffer[EPD_FRAMEBUFFER_BYTES]; /**< 1bpp MSB-first: 1 = white, 0 = black */
    /* Diagnostics / host-test observability */
    uint32_t full_refresh_count;
    uint32_t fast_refresh_count;
    uint32_t partial_refresh_count;
    uint32_t partials_since_full;               /**< Partial/fast refreshes since last full refresh */
    epd_rect_t last_partial_rect;
} epd_hal_t;

/**
 * Initialize EPD HAL, GPIO/SPI bus (on ESP_PLATFORM), and clear 1bpp framebuffer to white.
 */
bool epd_hal_init(epd_hal_t *epd);

/**
 * Clear 1bpp framebuffer (white = true -> 0xFF, black = false -> 0x00).
 */
void epd_hal_clear(epd_hal_t *epd, bool white);

/**
 * Set a single pixel in logical coordinates (1bpp: black=true sets bit to 0, white sets bit to 1).
 * `landscape == false` rotates logical 480x800 portrait coordinates onto the physical 800x480 panel.
 */
void epd_hal_set_pixel(epd_hal_t *epd, uint16_t x, uint16_t y, bool black, bool landscape);

/**
 * Draw a filled rectangle in logical coordinates.
 */
void epd_hal_fill_rect(epd_hal_t *epd, epd_rect_t rect, bool black, bool landscape);

/**
 * Blit a 1bpp row-major MSB-first glyph bitmap (bit=1 means ink/black) onto the framebuffer.
 * Signed logical coordinates allow negative glyph offsets to be clipped cleanly.
 */
void epd_hal_blit_1bpp(epd_hal_t *epd,
                       int32_t dst_x, int32_t dst_y,
                       const uint8_t *bitmap,
                       uint16_t bmp_w, uint16_t bmp_h,
                       uint16_t stride_bytes,
                       bool landscape);

/**
 * Push the full 1bpp framebuffer to the SSD1677 panel.
 */
bool epd_hal_flush(epd_hal_t *epd, epd_refresh_mode_t mode);

/**
 * Push a partial/region 1bpp update (e.g., Star icon toggle) to the SSD1677 panel.
 * Region coordinates are in logical viewport pixels and aligned to 8-pixel boundaries
 * as required by SSD1677 RAM windowing.
 */
bool epd_hal_flush_region(epd_hal_t *epd, epd_rect_t region, bool landscape);

/**
 * Enter SSD1677 deep sleep mode to minimize idle current draw.
 */
void epd_hal_sleep(epd_hal_t *epd);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_EPD_HAL_H */
