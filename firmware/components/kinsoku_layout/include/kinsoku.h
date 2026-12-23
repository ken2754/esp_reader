#ifndef EPAPER_KINSOKU_H
#define EPAPER_KINSOKU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Callback returning the advance width (in pixels) of a Unicode code point
 * for the active font size.
 */
typedef uint16_t (*kinsoku_measure_fn)(uint32_t codepoint, void *ctx);

/**
 * Represents a single laid-out line as a byte slice into the original UTF-8
 * paragraph string (zero-copy).
 */
typedef struct {
    uint32_t byte_offset; /**< Start byte offset within the source string */
    uint16_t byte_len;    /**< Byte length of this line (excluding trailing \n) */
    uint16_t width_px;    /**< Rendered pixel width of this line */
} kinsoku_line_t;

/**
 * Line-breaking configuration.
 */
typedef struct {
    uint16_t max_width_px;      /**< Normal line width budget in pixels */
    uint16_t burasage_px;       /**< Extra right-margin budget for hanging 、。，． (0 = disable burasage, use oikomi) */
    kinsoku_measure_fn measure; /**< Glyph pixel advance callback */
    void *measure_ctx;          /**< Opaque user context passed to measure() */
} kinsoku_config_t;

/**
 * Decode a single UTF-8 code point from `s` (bounded by `max_len` bytes).
 * Returns the number of bytes consumed (>= 1 unless max_len == 0 or *s == '\0').
 * On malformed UTF-8, returns 1 and writes 0xFFFD to `*out_cp`.
 */
size_t utf8_decode(const char *s, size_t max_len, uint32_t *out_cp);

/**
 * Returns true if `cp` is prohibited at the start of a line (行頭禁則文字).
 */
bool kinsoku_is_gyoto_prohibited(uint32_t cp);

/**
 * Returns true if `cp` is prohibited at the end of a line (行末禁則文字).
 */
bool kinsoku_is_gyomatsu_prohibited(uint32_t cp);

/**
 * Returns true if `cp` is eligible for hanging punctuation (ぶら下げ: 、。，．).
 */
bool kinsoku_is_burasage_eligible(uint32_t cp);

/**
 * Returns true if `cp` is considered part of an ASCII word (for word-wrap).
 */
bool kinsoku_is_ascii_word_char(uint32_t cp);

/**
 * Returns true if `cp` is horizontal whitespace (ASCII space/tab or U+3000).
 */
bool kinsoku_is_whitespace(uint32_t cp);

/**
 * Default fallback monospace/CJK width estimator (useful for host tests):
 * ASCII (< 0x80) = font_px / 2, non-ASCII = font_px.
 */
uint16_t kinsoku_default_measure(uint32_t codepoint, void *ctx);

/**
 * Break a UTF-8 paragraph into visual lines using Japanese Kinsoku rules
 * (行頭禁則 / 行末禁則, burasage or oikomi) and ASCII word-wrap.
 *
 * @param text      UTF-8 NUL-terminated string (or bounded by `text_len`).
 * @param text_len  Length of `text` in bytes.
 * @param cfg       Line-breaking configuration.
 * @param out_lines Output array of line slices (may be NULL to count lines only).
 * @param max_lines Capacity of `out_lines` (ignored if `out_lines == NULL`).
 * @return Total number of lines produced (may exceed `max_lines` if truncated).
 */
size_t kinsoku_break_paragraph(const char *text,
                               size_t text_len,
                               const kinsoku_config_t *cfg,
                               kinsoku_line_t *out_lines,
                               size_t max_lines);

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_KINSOKU_H */
