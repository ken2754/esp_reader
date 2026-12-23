#ifndef EPAPER_FONT_RENDERER_H
#define EPAPER_FONT_RENDERER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "epd_hal.h"
#include "layout_engine.h"

#ifdef ESP_PLATFORM
#include "esp_partition.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define FONT_MAX_GLYPH_BYTES 128u /* Up to 32x32 1bpp glyph */
#define EPDF_MAGIC           "EPDF"
#define EPDF_VERSION         1u
#define EPDF_MAX_FONTS       8u

/*
 * EPDF v1 Binary Format (aligned with ken2754/ESPresso main/epd_jp_font.c):
 *   - Stored in dedicated 2MB flash partition `fonts` (subtype 0x40, offset 0x310000),
 *     memory-mapped via esp_partition_mmap(..., ESP_PARTITION_MMAP_DATA, ...).
 *   - Little-endian, 4-byte aligned.
 *   - MVP 2 font sizes: "jp_16_reg" (scale 1) and "jp_24_reg" (scale 2).
 *
 * TODO(integrate-jp-fonts-bin):
 *   Generate or copy `jp_fonts.bin` (NotoSansCJK-Regular.ttc, EPDF v1) and flash it
 *   to the `fonts` partition via esptool_py_flash_to_partition(flash fonts ...).
 */
typedef struct __attribute__((packed)) {
    char magic[4];       /* "EPDF" */
    uint16_t version;    /* 1 */
    uint16_t font_count; /* <= EPDF_MAX_FONTS */
} epdf_header_t;

typedef struct __attribute__((packed)) {
    char name[16];          /* e.g. "jp_16_reg", "jp_24_reg" */
    uint8_t line_height;
    uint8_t ascent;
    uint8_t descent;
    uint8_t reserved;
    uint32_t glyph_count;
    uint32_t glyphs_offset; /* Byte offset from start of EPDF image */
    uint32_t bitmap_offset; /* Byte offset from start of EPDF image */
    uint32_t bitmap_size;
} epdf_font_entry_t;

typedef struct __attribute__((packed)) {
    uint32_t codepoint;     /* Sorted ascending for O(log N) bsearch */
    uint32_t bitmap_offset; /* Relative to font entry's bitmap_offset */
    uint8_t width;
    uint8_t height;
    int8_t x_offset;
    int8_t y_offset;
    uint8_t x_advance;
    uint8_t reserved[3];
} epdf_glyph_t;

typedef enum {
    FONT_ID_SMALL = 0, /**< Standard/compact Japanese + ASCII bitmap font ("jp_16_reg", 16px) */
    FONT_ID_LARGE = 1  /**< Large Japanese + ASCII bitmap font ("jp_24_reg", 24px) */
} font_id_t;

/**
 * 1bpp row-major MSB-first glyph bitmap (bit=1 means black ink).
 */
typedef struct {
    uint16_t width_px;
    uint16_t height_px;
    uint16_t advance_px;
    uint16_t stride_bytes;
    int8_t x_offset;
    int8_t y_offset;
    uint8_t bitmap[FONT_MAX_GLYPH_BYTES];
} glyph_bitmap_t;

/**
 * Optional external font backend callback.
 */
typedef bool (*font_provider_fn)(font_id_t font_id,
                                 uint32_t codepoint,
                                 glyph_bitmap_t *out,
                                 void *ctx);

typedef struct {
    uint16_t font_px[2];          /**< Pixel height for SMALL (16) and LARGE (24) */
    const char *font_names[2];    /**< EPDF v1 font names ("jp_16_reg", "jp_24_reg") */
    const uint8_t *epdf_base;     /**< Pointer to mmap'd EPDF v1 binary image (NULL if unmounted) */
    size_t epdf_size;             /**< Size of EPDF v1 binary image in bytes */
    const epdf_font_entry_t *entries[2]; /**< Resolved EPDF entries for SMALL & LARGE */
    font_provider_fn provider;    /**< Optional custom binary font provider */
    void *provider_ctx;
#ifdef ESP_PLATFORM
    esp_partition_mmap_handle_t mmap_handle; /**< Handle for releasing flash mmap */
    bool mmap_active;                        /**< True if mmap_handle is active */
#endif
} font_renderer_t;

/**
 * Initialize font renderer with 2-size defaults ("jp_16_reg" 16px, "jp_24_reg" 24px).
 */
void font_renderer_init(font_renderer_t *fr, font_provider_fn provider, void *provider_ctx);

/**
 * Initialize font renderer and memory-map an EPDF v1 binary image from a flash
 * data partition (subtype 0x40, default label "fonts" when partition_label is NULL).
 * On failure (or on Linux host builds), leaves `r` initialized with placeholder
 * fallback glyphs and returns false.
 */
bool font_renderer_init_from_partition(font_renderer_t *r, const char *partition_label);

/**
 * Release any flash mmap handle acquired by font_renderer_init_from_partition()
 * and unmount the EPDF buffer. Safe to call multiple times or on host builds.
 */
void font_renderer_deinit(font_renderer_t *r);

/**
 * Mount an in-memory or flash-mmap'd EPDF v1 binary font image (ESPresso format).
 * Validates magic/version and resolves "jp_16_reg" and "jp_24_reg" (or first 1-2 fonts).
 */
bool font_renderer_mount_epdf_buffer(font_renderer_t *fr,
                                     const uint8_t *data,
                                     size_t size);

/**
 * Look up a 1bpp glyph bitmap for `codepoint` at `font_id`.
 * Search order: custom provider -> mounted EPDF v1 binary (O(log N) bsearch, '?' fallback)
 * -> deterministic 1bpp placeholder box (for bring-up/host tests without font ROM).
 */
bool font_get_glyph(const font_renderer_t *fr,
                    font_id_t font_id,
                    uint32_t codepoint,
                    glyph_bitmap_t *out);

/**
 * Measure callback compatible with `kinsoku_measure_fn`.
 */
typedef struct {
    const font_renderer_t *fr;
    font_id_t font_id;
} font_measure_ctx_t;

uint16_t font_renderer_measure_cb(uint32_t codepoint, void *ctx);

/**
 * Draw a single UTF-8 slice onto the 1bpp EPD framebuffer at logical `(x, y)`.
 * Returns total horizontal advance in pixels.
 */
uint16_t font_renderer_draw_slice(const font_renderer_t *fr,
                                  epd_hal_t *epd,
                                  font_id_t font_id,
                                  uint16_t x, uint16_t y,
                                  const char *utf8, size_t byte_len,
                                  bool landscape);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_FONT_RENDERER_H */
