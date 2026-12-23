#include "kinsoku.h"

#define KINSOKU_MAX_OIKOMI_STEPS 4u
#define KINSOKU_REPLACEMENT_CP   0xFFFDu

size_t utf8_decode(const char *s, size_t max_len, uint32_t *out_cp)
{
    if (!s || max_len == 0 || s[0] == '\0') {
        if (out_cp) {
            *out_cp = 0;
        }
        return 0;
    }

    const uint8_t b0 = (uint8_t)s[0];
    if (b0 < 0x80u) {
        if (out_cp) {
            *out_cp = b0;
        }
        return 1;
    }

    if ((b0 & 0xE0u) == 0xC0u) {
        if (max_len < 2) {
            if (out_cp) *out_cp = KINSOKU_REPLACEMENT_CP;
            return 1;
        }
        const uint8_t b1 = (uint8_t)s[1];
        if ((b1 & 0xC0u) != 0x80u) {
            if (out_cp) *out_cp = KINSOKU_REPLACEMENT_CP;
            return 1;
        }
        uint32_t cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(b1 & 0x3Fu);
        if (cp < 0x80u) {
            if (out_cp) *out_cp = KINSOKU_REPLACEMENT_CP;
            return 1;
        }
        if (out_cp) *out_cp = cp;
        return 2;
    }

    if ((b0 & 0xF0u) == 0xE0u) {
        if (max_len < 3) {
            if (out_cp) *out_cp = KINSOKU_REPLACEMENT_CP;
            return 1;
        }
        const uint8_t b1 = (uint8_t)s[1];
        const uint8_t b2 = (uint8_t)s[2];
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) {
            if (out_cp) *out_cp = KINSOKU_REPLACEMENT_CP;
            return 1;
        }
        uint32_t cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
                      ((uint32_t)(b1 & 0x3Fu) << 6) |
                      (uint32_t)(b2 & 0x3Fu);
        if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) {
            if (out_cp) *out_cp = KINSOKU_REPLACEMENT_CP;
            return 1;
        }
        if (out_cp) *out_cp = cp;
        return 3;
    }

    if ((b0 & 0xF8u) == 0xF0u) {
        if (max_len < 4) {
            if (out_cp) *out_cp = KINSOKU_REPLACEMENT_CP;
            return 1;
        }
        const uint8_t b1 = (uint8_t)s[1];
        const uint8_t b2 = (uint8_t)s[2];
        const uint8_t b3 = (uint8_t)s[3];
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
            if (out_cp) *out_cp = KINSOKU_REPLACEMENT_CP;
            return 1;
        }
        uint32_t cp = ((uint32_t)(b0 & 0x07u) << 18) |
                      ((uint32_t)(b1 & 0x3Fu) << 12) |
                      ((uint32_t)(b2 & 0x3Fu) << 6) |
                      (uint32_t)(b3 & 0x3Fu);
        if (cp < 0x10000u || cp > 0x10FFFFu) {
            if (out_cp) *out_cp = KINSOKU_REPLACEMENT_CP;
            return 1;
        }
        if (out_cp) *out_cp = cp;
        return 4;
    }

    if (out_cp) *out_cp = KINSOKU_REPLACEMENT_CP;
    return 1;
}

bool kinsoku_is_gyoto_prohibited(uint32_t cp)
{
    switch (cp) {
    /* ASCII closing / punctuation */
    case ')': case ']': case '}': case ',': case '.':
    case '!': case '?': case ':': case ';':
    /* Japanese punctuation & closing brackets (JIS X 4051) */
    case 0x3001u: /* 、 */
    case 0x3002u: /* 。 */
    case 0xFF0Cu: /* ， */
    case 0xFF0Eu: /* ． */
    case 0x30FBu: /* ・ */
    case 0xFF1Au: /* ： */
    case 0xFF1Bu: /* ； */
    case 0xFF1Fu: /* ？ */
    case 0xFF01u: /* ！ */
    case 0xFF09u: /* ） */
    case 0x3015u: /* 〕 */
    case 0xFF3Du: /* ］ */
    case 0xFF5Du: /* ｝ */
    case 0x3009u: /* 〉 */
    case 0x300Bu: /* 》 */
    case 0x300Du: /* 」 */
    case 0x300Fu: /* 』 */
    case 0x3011u: /* 】 */
    case 0x3019u: /* 〙 */
    case 0x3017u: /* 〗 */
    case 0x301Fu: /* 〟 */
    case 0x2019u: /* ’ */
    case 0x201Du: /* ” */
    /* Prolonged sound, iteration, dashes & ellipsis */
    case 0x30FCu: /* ー */
    case 0x301Cu: /* 〜 */
    case 0xFF5Eu: /* ～ */
    case 0x3005u: /* 々 */
    case 0x309Du: /* ゝ */
    case 0x309Eu: /* ゞ */
    case 0x30FDu: /* ヽ */
    case 0x30FEu: /* ヾ */
    case 0x3003u: /* 〃 */
    case 0x2026u: /* … */
    case 0x2025u: /* ‥ */
    case 0x2010u: /* ‐ */
    case 0x2013u: /* – */
    case 0x2014u: /* — */
    /* Small Hiragana */
    case 0x3041u: case 0x3043u: case 0x3045u: case 0x3047u: case 0x3049u:
    case 0x3063u: case 0x3083u: case 0x3085u: case 0x3087u: case 0x308Eu:
    /* Small Katakana */
    case 0x30A1u: case 0x30A3u: case 0x30A5u: case 0x30A7u: case 0x30A9u:
    case 0x30C3u: case 0x30E3u: case 0x30E5u: case 0x30E7u: case 0x30EEu:
    case 0x30F5u: case 0x30F6u:
        return true;
    default:
        return false;
    }
}

bool kinsoku_is_gyomatsu_prohibited(uint32_t cp)
{
    switch (cp) {
    /* ASCII opening brackets & currency prefixes */
    case '(': case '[': case '{': case '$':
    /* Japanese opening brackets & prefixes (JIS X 4051) */
    case 0xFF08u: /* （ */
    case 0x3014u: /* 〔 */
    case 0xFF3Bu: /* ［ */
    case 0xFF5Bu: /* ｛ */
    case 0x3008u: /* 〈 */
    case 0x300Au: /* 《 */
    case 0x300Cu: /* 「 */
    case 0x300Eu: /* 『 */
    case 0x3010u: /* 【 */
    case 0x3018u: /* 〘 */
    case 0x3016u: /* 〖 */
    case 0x301Du: /* 〝 */
    case 0x2018u: /* ‘ */
    case 0x201Cu: /* “ */
    case 0xFFE5u: /* ￥ */
    case 0xFF04u: /* ＄ */
    case 0x00A5u: /* ¥ */
    case 0x00A3u: /* £ */
    case 0x20ACu: /* € */
    case 0x3012u: /* 〒 */
        return true;
    default:
        return false;
    }
}

bool kinsoku_is_burasage_eligible(uint32_t cp)
{
    switch (cp) {
    case 0x3001u: /* 、 */
    case 0x3002u: /* 。 */
    case 0xFF0Cu: /* ， */
    case 0xFF0Eu: /* ． */
        return true;
    default:
        return false;
    }
}

bool kinsoku_is_ascii_word_char(uint32_t cp)
{
    if (cp >= 'A' && cp <= 'Z') return true;
    if (cp >= 'a' && cp <= 'z') return true;
    if (cp >= '0' && cp <= '9') return true;
    if (cp == '_' || cp == '\'' || cp == '-' || cp == '/') return true;
    return false;
}

bool kinsoku_is_whitespace(uint32_t cp)
{
    return (cp == ' ' || cp == '\t' || cp == 0x3000u);
}

uint16_t kinsoku_default_measure(uint32_t codepoint, void *ctx)
{
    uint16_t font_px = ctx ? *(const uint16_t *)ctx : 16u;
    if (codepoint == '\n' || codepoint == '\r') {
        return 0;
    }
    if (codepoint < 0x80u) {
        return (uint16_t)(font_px / 2u);
    }
    return font_px;
}

typedef struct {
    uint32_t byte_pos;
    uint8_t byte_len;
    uint16_t width_px;
    uint32_t cp;
} char_info_t;

static uint16_t measure_cp(const kinsoku_config_t *cfg, uint32_t cp)
{
    if (cfg->measure) {
        return cfg->measure(cp, cfg->measure_ctx);
    }
    return kinsoku_default_measure(cp, cfg->measure_ctx);
}

/* Decode previous UTF-8 codepoint immediately ending at `end_pos` within [start_pos, end_pos). */
static bool prev_char(const char *text, size_t start_pos, size_t end_pos,
                      const kinsoku_config_t *cfg, char_info_t *out)
{
    if (end_pos <= start_pos) {
        return false;
    }
    size_t p = end_pos - 1;
    while (p > start_pos && (((uint8_t)text[p] & 0xC0u) == 0x80u)) {
        p--;
    }
    uint32_t cp = 0;
    size_t len = utf8_decode(text + p, end_pos - p, &cp);
    if (len == 0) {
        return false;
    }
    out->byte_pos = (uint32_t)p;
    out->byte_len = (uint8_t)len;
    out->cp = cp;
    out->width_px = measure_cp(cfg, cp);
    return true;
}

static void emit_line(kinsoku_line_t *out_lines, size_t max_lines, size_t *line_count,
                      uint32_t offset, uint16_t len, uint16_t width)
{
    if (out_lines && *line_count < max_lines) {
        out_lines[*line_count].byte_offset = offset;
        out_lines[*line_count].byte_len = len;
        out_lines[*line_count].width_px = width;
    }
    (*line_count)++;
}

size_t kinsoku_break_paragraph(const char *text,
                               size_t text_len,
                               const kinsoku_config_t *cfg,
                               kinsoku_line_t *out_lines,
                               size_t max_lines)
{
    if (!text || !cfg || cfg->max_width_px == 0) {
        return 0;
    }

    size_t line_count = 0;
    if (text_len == 0) {
        emit_line(out_lines, max_lines, &line_count, 0, 0, 0);
        return line_count;
    }

    size_t pos = 0;
    while (pos < text_len) {
        /* Handle explicit empty line on '\n' */
        if (text[pos] == '\n') {
            emit_line(out_lines, max_lines, &line_count, (uint32_t)pos, 0, 0);
            pos++;
            continue;
        }
        if (text[pos] == '\r') {
            pos++;
            continue;
        }

        const size_t line_start = pos;
        size_t cur = pos;
        uint16_t cur_width = 0;
        size_t chars_on_line = 0;
        bool hit_newline = false;

        /* 1. Greedily pack characters up to max_width_px */
        while (cur < text_len) {
            if (text[cur] == '\n') {
                hit_newline = true;
                break;
            }
            if (text[cur] == '\r') {
                break;
            }

            uint32_t cp = 0;
            size_t clen = utf8_decode(text + cur, text_len - cur, &cp);
            if (clen == 0) {
                break;
            }
            uint16_t cw = measure_cp(cfg, cp);

            if (cur_width + cw > cfg->max_width_px) {
                /* Always accept at least 1 character per line to guarantee progress */
                if (chars_on_line == 0) {
                    cur += clen;
                    cur_width = (uint16_t)(cur_width + cw);
                    chars_on_line++;
                }
                break;
            }
            cur += clen;
            cur_width = (uint16_t)(cur_width + cw);
            chars_on_line++;
        }

        size_t line_end = cur;

        /* If we didn't reach end of text or explicit newline, apply wrapping & Kinsoku */
        if (!hit_newline && line_end < text_len && text[line_end] != '\r' && text[line_end] != '\n') {
            uint32_t next_cp = 0;
            size_t next_len = utf8_decode(text + line_end, text_len - line_end, &next_cp);

            /* 2a. ASCII word-wrap: if breaking mid-ASCII-word, backtrack to last word boundary */
            char_info_t last_ch;
            if (prev_char(text, line_start, line_end, cfg, &last_ch) &&
                kinsoku_is_ascii_word_char(last_ch.cp) &&
                kinsoku_is_ascii_word_char(next_cp)) {

                size_t scan = line_end;
                uint16_t scan_width = cur_width;
                char_info_t ch;
                while (scan > line_start && prev_char(text, line_start, scan, cfg, &ch)) {
                    if (!kinsoku_is_ascii_word_char(ch.cp)) {
                        /* Found a break opportunity right after `ch` */
                        line_end = scan;
                        cur_width = scan_width;
                        break;
                    }
                    scan = ch.byte_pos;
                    scan_width = (uint16_t)(scan_width - ch.width_px);
                }
                /* If scan reached line_start, the ASCII word is wider than max_width_px:
                 * keep the forced break at `line_end` (no infinite loop). */
            }

            /* Refresh next_cp after potential ASCII backtrack */
            if (line_end < text_len) {
                next_len = utf8_decode(text + line_end, text_len - line_end, &next_cp);
            } else {
                next_cp = 0;
                next_len = 0;
            }

            /* 2b. 行頭禁則 (Gyoto-prohibited character at start of next line) */
            if (next_len > 0 && kinsoku_is_gyoto_prohibited(next_cp)) {
                uint16_t next_w = measure_cp(cfg, next_cp);
                /* Prefer burasage (hanging punctuation) for 、。，． if configured & fits */
                if (cfg->burasage_px > 0 &&
                    kinsoku_is_burasage_eligible(next_cp) &&
                    cur_width + next_w <= (uint32_t)cfg->max_width_px + cfg->burasage_px) {
                    line_end += next_len;
                    cur_width = (uint16_t)(cur_width + next_w);
                } else {
                    /* Oikomi (追い込み): pull preceding char(s) onto the next line,
                     * bounded so we never empty the current line or loop on long runs. */
                    size_t candidate_end = line_end;
                    uint16_t candidate_width = cur_width;
                    uint32_t steps = 0;
                    bool found_safe_break = false;

                    while (steps < KINSOKU_MAX_OIKOMI_STEPS && candidate_end > line_start) {
                        char_info_t pulled;
                        if (!prev_char(text, line_start, candidate_end, cfg, &pulled)) {
                            break;
                        }
                        if (pulled.byte_pos == line_start) {
                            /* Cannot empty the line */
                            break;
                        }
                        candidate_end = pulled.byte_pos;
                        candidate_width = (uint16_t)(candidate_width - pulled.width_px);
                        steps++;

                        /* Safe if the newly-first char of next line (`pulled`) is NOT gyoto-prohibited */
                        if (!kinsoku_is_gyoto_prohibited(pulled.cp)) {
                            found_safe_break = true;
                            break;
                        }
                    }

                    if (found_safe_break && candidate_end > line_start) {
                        line_end = candidate_end;
                        cur_width = candidate_width;
                    }
                }
            }

            /* 2c. 行末禁則 (Gyomatsu-prohibited character at end of current line) */
            {
                uint32_t steps = 0;
                char_info_t tail;
                while (steps < KINSOKU_MAX_OIKOMI_STEPS &&
                       line_end > line_start &&
                       prev_char(text, line_start, line_end, cfg, &tail) &&
                       kinsoku_is_gyomatsu_prohibited(tail.cp)) {
                    if (tail.byte_pos == line_start) {
                        break;
                    }
                    line_end = tail.byte_pos;
                    cur_width = (uint16_t)(cur_width - tail.width_px);
                    steps++;
                }
            }
        }

        /* Trim trailing ASCII space on wrapped lines for clean display, but advance past it */
        size_t visible_end = line_end;
        uint16_t visible_width = cur_width;
        if (!hit_newline && line_end < text_len) {
            char_info_t tail;
            while (visible_end > line_start &&
                   prev_char(text, line_start, visible_end, cfg, &tail) &&
                   tail.cp == ' ') {
                visible_end = tail.byte_pos;
                visible_width = (uint16_t)(visible_width - tail.width_px);
            }
        }

        emit_line(out_lines, max_lines, &line_count,
                  (uint32_t)line_start,
                  (uint16_t)(visible_end - line_start),
                  visible_width);

        /* Advance `pos` to start of next line */
        pos = line_end;
        if (pos < text_len && text[pos] == '\r') {
            pos++;
        }
        if (pos < text_len && text[pos] == '\n') {
            pos++;
        } else {
            /* Skip leading ASCII spaces at start of a soft-wrapped line */
            while (pos < text_len && text[pos] == ' ') {
                pos++;
            }
        }
    }

    return line_count;
}
