#include "font_renderer.h"
#include "kinsoku.h"

#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_partition.h"

static const char *TAG = "font_renderer";
#endif

void font_renderer_init(font_renderer_t *fr, font_provider_fn provider, void *provider_ctx)
{
    if (!fr) {
        return;
    }
    memset(fr, 0, sizeof(*fr));
    fr->font_px[FONT_ID_SMALL] = 16;
    fr->font_px[FONT_ID_LARGE] = 24;
    fr->font_names[FONT_ID_SMALL] = "jp_16_reg";
    fr->font_names[FONT_ID_LARGE] = "jp_24_reg";
    fr->provider = provider;
    fr->provider_ctx = provider_ctx;
}

bool font_renderer_init_from_partition(font_renderer_t *r, const char *partition_label)
{
    if (!r) {
        return false;
    }
    font_renderer_init(r, NULL, NULL);

#ifdef ESP_PLATFORM
    const char *label = (partition_label && partition_label[0] != '\0') ? partition_label : "fonts";
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, 0x40, label);
    if (!part) {
        ESP_LOGW(TAG, "Partition '%s' (subtype 0x40) not found; using placeholder glyphs", label);
        return false;
    }

    const void *ptr = NULL;
    esp_partition_mmap_handle_t handle = 0;
    esp_err_t err = esp_partition_mmap(part, 0, part->size,
                                       ESP_PARTITION_MMAP_DATA, &ptr, &handle);
    if (err != ESP_OK || !ptr) {
        ESP_LOGE(TAG, "esp_partition_mmap('%s') failed: %s", label, esp_err_to_name(err));
        return false;
    }

    if (!font_renderer_mount_epdf_buffer(r, (const uint8_t *)ptr, part->size)) {
        ESP_LOGW(TAG, "Invalid EPDF v1 image in partition '%s'; unmapping", label);
        esp_partition_munmap(handle);
        return false;
    }

    r->mmap_handle = handle;
    r->mmap_active = true;
    ESP_LOGI(TAG, "Mounted EPDF v1 fonts from partition '%s' (%lu bytes)",
             label, (unsigned long)part->size);
    return true;
#else
    (void)partition_label;
    return false;
#endif
}

void font_renderer_deinit(font_renderer_t *r)
{
    if (!r) {
        return;
    }
#ifdef ESP_PLATFORM
    if (r->mmap_active) {
        esp_partition_munmap(r->mmap_handle);
        r->mmap_handle = 0;
        r->mmap_active = false;
    }
#endif
    r->epdf_base = NULL;
    r->epdf_size = 0;
    r->entries[FONT_ID_SMALL] = NULL;
    r->entries[FONT_ID_LARGE] = NULL;
}

bool font_renderer_mount_epdf_buffer(font_renderer_t *fr,
                                     const uint8_t *data,
                                     size_t size)
{
    if (!fr || !data || size < sizeof(epdf_header_t)) {
        return false;
    }

    const epdf_header_t *hdr = (const epdf_header_t *)data;
    if (memcmp(hdr->magic, EPDF_MAGIC, 4) != 0 ||
        hdr->version != EPDF_VERSION ||
        hdr->font_count == 0 ||
        hdr->font_count > EPDF_MAX_FONTS) {
        return false;
    }

    const size_t table_end = sizeof(epdf_header_t) +
                             (size_t)hdr->font_count * sizeof(epdf_font_entry_t);
    if (table_end > size) {
        return false;
    }

    const epdf_font_entry_t *entries =
        (const epdf_font_entry_t *)(data + sizeof(epdf_header_t));

    fr->epdf_base = data;
    fr->epdf_size = size;
    fr->entries[FONT_ID_SMALL] = NULL;
    fr->entries[FONT_ID_LARGE] = NULL;

    for (uint16_t i = 0; i < hdr->font_count; i++) {
        if (strncmp(entries[i].name, fr->font_names[FONT_ID_SMALL], 16) == 0) {
            fr->entries[FONT_ID_SMALL] = &entries[i];
            if (entries[i].line_height > 0) {
                fr->font_px[FONT_ID_SMALL] = entries[i].line_height;
            }
        }
        if (strncmp(entries[i].name, fr->font_names[FONT_ID_LARGE], 16) == 0) {
            fr->entries[FONT_ID_LARGE] = &entries[i];
            if (entries[i].line_height > 0) {
                fr->font_px[FONT_ID_LARGE] = entries[i].line_height;
            }
        }
    }

    /* Fallback to first/last available entry if custom font names are packed */
    if (!fr->entries[FONT_ID_SMALL]) {
        fr->entries[FONT_ID_SMALL] = &entries[0];
        if (entries[0].line_height > 0) {
            fr->font_px[FONT_ID_SMALL] = entries[0].line_height;
        }
    }
    if (!fr->entries[FONT_ID_LARGE]) {
        fr->entries[FONT_ID_LARGE] = &entries[hdr->font_count - 1u];
        if (entries[hdr->font_count - 1u].line_height > 0) {
            fr->font_px[FONT_ID_LARGE] = entries[hdr->font_count - 1u].line_height;
        }
    }
    return true;
}

static const epdf_glyph_t *epdf_bsearch_glyph(const font_renderer_t *fr,
                                              const epdf_font_entry_t *entry,
                                              uint32_t codepoint)
{
    if (!fr->epdf_base || !entry || entry->glyph_count == 0) {
        return NULL;
    }
    const size_t glyphs_bytes = (size_t)entry->glyph_count * sizeof(epdf_glyph_t);
    if ((size_t)entry->glyphs_offset + glyphs_bytes > fr->epdf_size) {
        return NULL;
    }

    const epdf_glyph_t *glyphs =
        (const epdf_glyph_t *)(fr->epdf_base + entry->glyphs_offset);

    size_t lo = 0;
    size_t hi = entry->glyph_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (glyphs[mid].codepoint < codepoint) {
            lo = mid + 1u;
        } else if (glyphs[mid].codepoint > codepoint) {
            hi = mid;
        } else {
            return &glyphs[mid];
        }
    }
    return NULL;
}

static bool epdf_lookup_glyph(const font_renderer_t *fr,
                              font_id_t font_id,
                              uint32_t codepoint,
                              glyph_bitmap_t *out)
{
    const int idx = (font_id == FONT_ID_LARGE) ? 1 : 0;
    const epdf_font_entry_t *entry = fr->entries[idx];
    if (!fr->epdf_base || !entry) {
        return false;
    }

    const epdf_glyph_t *g = epdf_bsearch_glyph(fr, entry, codepoint);
    if (!g && codepoint != '?') {
        g = epdf_bsearch_glyph(fr, entry, '?');
    }
    if (!g) {
        return false;
    }

    const uint16_t stride = (uint16_t)((g->width + 7u) / 8u);
    const size_t bmp_bytes = (size_t)stride * g->height;
    const size_t abs_off = (size_t)entry->bitmap_offset + g->bitmap_offset;

    if (bmp_bytes > FONT_MAX_GLYPH_BYTES || abs_off + bmp_bytes > fr->epdf_size) {
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->width_px = g->width;
    out->height_px = g->height;
    out->advance_px = g->x_advance;
    out->stride_bytes = stride;
    out->x_offset = g->x_offset;
    out->y_offset = g->y_offset;
    if (bmp_bytes > 0) {
        memcpy(out->bitmap, fr->epdf_base + abs_off, bmp_bytes);
    }
    return true;
}

bool font_get_glyph(const font_renderer_t *fr,
                    font_id_t font_id,
                    uint32_t codepoint,
                    glyph_bitmap_t *out)
{
    if (!fr || !out) {
        return false;
    }
    const int idx = (font_id == FONT_ID_LARGE) ? 1 : 0;

    if (fr->provider && fr->provider(font_id, codepoint, out, fr->provider_ctx)) {
        return true;
    }

    if (epdf_lookup_glyph(fr, font_id, codepoint, out)) {
        return true;
    }

    /*
     * TODO(integrate-jp-fonts-bin):
     *   On ESP32-S3, call esp_partition_mmap() on the 2MB `fonts` partition
     *   (subtype 0x40, offset 0x310000) and pass the mapped pointer to
     *   font_renderer_mount_epdf_buffer(). Below is the 1bpp placeholder
     *   fallback used when no EPDF binary is mounted.
     */
    memset(out, 0, sizeof(*out));
    const uint16_t h = fr->font_px[idx] ? fr->font_px[idx] : 16u;
    const uint16_t w = (codepoint < 0x80u) ? (uint16_t)(h / 2u) : h;
    const uint16_t stride = (uint16_t)((w + 7u) / 8u);

    out->width_px = w;
    out->height_px = h;
    out->advance_px = w;
    out->stride_bytes = stride;

    if (codepoint == ' ' || codepoint == '\t' || codepoint == 0x3000u) {
        return true; /* Blank glyph */
    }

    if ((size_t)h * stride <= FONT_MAX_GLYPH_BYTES) {
        for (uint16_t r = 1; r + 1 < h; r++) {
            uint8_t *row = out->bitmap + (size_t)r * stride;
            for (uint16_t c = 1; c + 1 < w; c++) {
                if (r == 1 || r + 2 == h || c == 1 || c + 2 == w) {
                    row[c >> 3] |= (uint8_t)(0x80u >> (c & 7u));
                }
            }
        }
    }
    return true;
}

uint16_t font_renderer_measure_cb(uint32_t codepoint, void *ctx)
{
    if (!ctx) {
        return kinsoku_default_measure(codepoint, NULL);
    }
    const font_measure_ctx_t *mctx = (const font_measure_ctx_t *)ctx;
    if (!mctx->fr) {
        return kinsoku_default_measure(codepoint, NULL);
    }
    if (codepoint == '\n' || codepoint == '\r') {
        return 0;
    }
    glyph_bitmap_t g;
    if (mctx->fr->provider &&
        mctx->fr->provider(mctx->font_id, codepoint, &g, mctx->fr->provider_ctx)) {
        return g.advance_px;
    }
    if (mctx->fr->epdf_base && epdf_lookup_glyph(mctx->fr, mctx->font_id, codepoint, &g)) {
        return g.advance_px;
    }
    uint16_t px = mctx->fr->font_px[(mctx->font_id == FONT_ID_LARGE) ? 1 : 0];
    return kinsoku_default_measure(codepoint, &px);
}

uint16_t font_renderer_draw_slice(const font_renderer_t *fr,
                                  epd_hal_t *epd,
                                  font_id_t font_id,
                                  uint16_t x, uint16_t y,
                                  const char *utf8, size_t byte_len,
                                  bool landscape)
{
    if (!fr || !epd || !utf8 || byte_len == 0) {
        return 0;
    }

    size_t pos = 0;
    uint16_t pen_x = x;
    glyph_bitmap_t g;

    while (pos < byte_len) {
        uint32_t cp = 0;
        size_t clen = utf8_decode(utf8 + pos, byte_len - pos, &cp);
        if (clen == 0) {
            break;
        }
        if (font_get_glyph(fr, font_id, cp, &g)) {
            if (g.width_px > 0 && g.height_px > 0) {
                epd_hal_blit_1bpp(epd,
                                  (int32_t)pen_x + (int32_t)g.x_offset,
                                  (int32_t)y + (int32_t)g.y_offset,
                                  g.bitmap, g.width_px, g.height_px,
                                  g.stride_bytes, landscape);
            }
            pen_x = (uint16_t)(pen_x + g.advance_px);
        }
        pos += clen;
    }
    return (uint16_t)(pen_x - x);
}
