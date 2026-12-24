#include "storage.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

static const char *TAG = "storage";
static sdmmc_card_t *s_sd_card = NULL;
static bool s_sd_spi_initialized = false;
static char s_mount_point[64] = STORAGE_DEFAULT_MOUNT_POINT;
#endif

/* -------------------------------------------------------------------------
 * PSRAM-preferred heap helpers (keeps internal DRAM free for Wi-Fi/TLS)
 * ------------------------------------------------------------------------- */

static void *storage_alloc(size_t n)
{
#ifdef ESP_PLATFORM
    size_t sz = (n == 0) ? 1u : n;
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) return p;
    return heap_caps_malloc(sz, MALLOC_CAP_8BIT);
#else
    return malloc(n);
#endif
}

static void *storage_calloc(size_t count, size_t size)
{
#ifdef ESP_PLATFORM
    void *p = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) return p;
    return heap_caps_calloc(count, size, MALLOC_CAP_8BIT);
#else
    return calloc(count, size);
#endif
}

static void *storage_realloc(void *ptr, size_t n)
{
#ifdef ESP_PLATFORM
    if (!ptr) return storage_alloc(n);
    size_t sz = (n == 0) ? 1u : n;
    void *p = heap_caps_realloc(ptr, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) return p;
    return heap_caps_realloc(ptr, sz, MALLOC_CAP_8BIT);
#else
    return realloc(ptr, n);
#endif
}

static void storage_free(void *ptr)
{
#ifdef ESP_PLATFORM
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

/* -------------------------------------------------------------------------
 * Model helpers
 * ------------------------------------------------------------------------- */

void digest_doc_init(digest_doc_t *doc)
{
    if (!doc) return;
    memset(doc, 0, sizeof(*doc));
}

static void digest_article_free(digest_article_t *a)
{
    if (!a) return;
    storage_free(a->source);
    storage_free(a->title);
    storage_free(a->lead);
    storage_free(a->url);
    if (a->paragraphs) {
        for (size_t i = 0; i < a->paragraph_count; i++) {
            storage_free(a->paragraphs[i]);
        }
        storage_free(a->paragraphs);
    }
    if (a->tags) {
        for (size_t i = 0; i < a->tag_count; i++) {
            storage_free(a->tags[i]);
        }
        storage_free(a->tags);
    }
    memset(a, 0, sizeof(*a));
}

void digest_doc_free(digest_doc_t *doc)
{
    if (!doc) return;
    if (doc->articles) {
        for (size_t i = 0; i < doc->article_count; i++) {
            digest_article_free(&doc->articles[i]);
        }
        storage_free(doc->articles);
    }
    memset(doc, 0, sizeof(*doc));
}

void device_state_init_default(device_state_t *st)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->schema_version = NEWS_SCHEMA_VERSION;
    strncpy(st->edition, "1970-01-01-morning", sizeof(st->edition) - 1);
    strncpy(st->updated_at, "1970-01-01T00:00:00Z", sizeof(st->updated_at) - 1);
    st->device_revision = 0;
    st->base_revision = 0;
    st->pref_orient = LAYOUT_ORIENT_PORTRAIT;
    st->pref_font_scale = 1;
    st->dirty = false;
}

bool device_state_is_starred(const device_state_t *st, const char *article_id)
{
    if (!st || !article_id || article_id[0] == '\0') return false;
    for (size_t i = 0; i < st->starred_count; i++) {
        if (strcmp(st->starred_ids[i], article_id) == 0) {
            return true;
        }
    }
    return false;
}

bool device_state_toggle_star(device_state_t *st, const char *article_id)
{
    if (!st || !article_id || article_id[0] == '\0') return false;

    for (size_t i = 0; i < st->starred_count; i++) {
        if (strcmp(st->starred_ids[i], article_id) == 0) {
            /* Unstar: remove and shift left */
            for (size_t j = i + 1; j < st->starred_count; j++) {
                memcpy(st->starred_ids[j - 1], st->starred_ids[j], NEWS_ID_MAX_LEN);
            }
            st->starred_count--;
            st->starred_ids[st->starred_count][0] = '\0';
            st->device_revision++;
            st->dirty = true;
            return false; /* now unstarred */
        }
    }

    /* Star: append if capacity allows */
    if (st->starred_count < STATE_MAX_STARRED_IDS) {
        strncpy(st->starred_ids[st->starred_count], article_id, NEWS_ID_MAX_LEN - 1);
        st->starred_ids[st->starred_count][NEWS_ID_MAX_LEN - 1] = '\0';
        st->starred_count++;
        st->device_revision++;
        st->dirty = true;
        return true; /* now starred */
    }
    return false;
}

bool device_state_is_read(const device_state_t *st, const char *article_id)
{
    if (!st || !article_id || article_id[0] == '\0') return false;
    for (size_t i = 0; i < st->read_count; i++) {
        if (strcmp(st->read_ids[i], article_id) == 0) {
            return true;
        }
    }
    return false;
}

bool device_state_mark_read(device_state_t *st, const char *article_id)
{
    if (!st || !article_id || article_id[0] == '\0') return false;
    if (device_state_is_read(st, article_id)) {
        return true;
    }
    if (st->read_count >= STATE_MAX_READ_IDS) {
        return false;
    }
    strncpy(st->read_ids[st->read_count], article_id, NEWS_ID_MAX_LEN - 1);
    st->read_ids[st->read_count][NEWS_ID_MAX_LEN - 1] = '\0';
    st->read_count++;
    st->device_revision++;
    st->dirty = true;
    return true;
}

/* -------------------------------------------------------------------------
 * Minimal self-contained JSON scanner (zero external dependencies)
 * ------------------------------------------------------------------------- */

typedef struct {
    const char *src;
    size_t len;
    size_t pos;
} json_cursor_t;

static void jskip_ws(json_cursor_t *c)
{
    while (c->pos < c->len) {
        unsigned char ch = (unsigned char)c->src[c->pos];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            c->pos++;
        } else {
            break;
        }
    }
}

static bool jconsume(json_cursor_t *c, char expected)
{
    jskip_ws(c);
    if (c->pos < c->len && c->src[c->pos] == expected) {
        c->pos++;
        return true;
    }
    return false;
}

static int hex_val(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

static bool parse_hex4(json_cursor_t *c, uint32_t *out)
{
    if (c->pos + 4 > c->len) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hex_val(c->src[c->pos + (size_t)i]);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    c->pos += 4;
    *out = v;
    return true;
}

static bool buf_push(char **buf, size_t *cap, size_t *len, char ch)
{
    if (*len + 1 >= *cap) {
        size_t ncap = (*cap == 0) ? 64u : (*cap * 2u);
        char *nbuf = (char *)storage_realloc(*buf, ncap);
        if (!nbuf) return false;
        *buf = nbuf;
        *cap = ncap;
    }
    (*buf)[(*len)++] = ch;
    (*buf)[*len] = '\0';
    return true;
}

static bool buf_push_utf8(char **buf, size_t *cap, size_t *len, uint32_t cp)
{
    if (cp < 0x80u) {
        return buf_push(buf, cap, len, (char)cp);
    } else if (cp < 0x800u) {
        return buf_push(buf, cap, len, (char)(0xC0u | (cp >> 6))) &&
               buf_push(buf, cap, len, (char)(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        return buf_push(buf, cap, len, (char)(0xE0u | (cp >> 12))) &&
               buf_push(buf, cap, len, (char)(0x80u | ((cp >> 6) & 0x3Fu))) &&
               buf_push(buf, cap, len, (char)(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        return buf_push(buf, cap, len, (char)(0xF0u | (cp >> 18))) &&
               buf_push(buf, cap, len, (char)(0x80u | ((cp >> 12) & 0x3Fu))) &&
               buf_push(buf, cap, len, (char)(0x80u | ((cp >> 6) & 0x3Fu))) &&
               buf_push(buf, cap, len, (char)(0x80u | (cp & 0x3Fu)));
    }
    return false;
}

static char *jparse_string_alloc(json_cursor_t *c)
{
    if (!jconsume(c, '"')) return NULL;

    char *out = (char *)storage_alloc(32);
    if (!out) return NULL;
    size_t cap = 32;
    size_t len = 0;
    out[0] = '\0';

    while (c->pos < c->len) {
        char ch = c->src[c->pos++];
        if (ch == '"') {
            return out;
        }
        if ((unsigned char)ch < 0x20u) {
            storage_free(out);
            return NULL;
        }
        if (ch == '\\') {
            if (c->pos >= c->len) {
                storage_free(out);
                return NULL;
            }
            char esc = c->src[c->pos++];
            switch (esc) {
            case '"':  if (!buf_push(&out, &cap, &len, '"'))  { storage_free(out); return NULL; } break;
            case '\\': if (!buf_push(&out, &cap, &len, '\\')) { storage_free(out); return NULL; } break;
            case '/':  if (!buf_push(&out, &cap, &len, '/'))  { storage_free(out); return NULL; } break;
            case 'b':  if (!buf_push(&out, &cap, &len, '\b')) { storage_free(out); return NULL; } break;
            case 'f':  if (!buf_push(&out, &cap, &len, '\f')) { storage_free(out); return NULL; } break;
            case 'n':  if (!buf_push(&out, &cap, &len, '\n')) { storage_free(out); return NULL; } break;
            case 'r':  if (!buf_push(&out, &cap, &len, '\r')) { storage_free(out); return NULL; } break;
            case 't':  if (!buf_push(&out, &cap, &len, '\t')) { storage_free(out); return NULL; } break;
            case 'u': {
                uint32_t cp = 0;
                if (!parse_hex4(c, &cp)) { storage_free(out); return NULL; }
                /* Handle UTF-16 surrogate pair */
                if (cp >= 0xD800u && cp <= 0xDBFFu &&
                    c->pos + 2 <= c->len && c->src[c->pos] == '\\' && c->src[c->pos + 1] == 'u') {
                    c->pos += 2;
                    uint32_t low = 0;
                    if (!parse_hex4(c, &low) || low < 0xDC00u || low > 0xDFFFu) {
                        storage_free(out);
                        return NULL;
                    }
                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                }
                if (!buf_push_utf8(&out, &cap, &len, cp)) { storage_free(out); return NULL; }
                break;
            }
            default:
                storage_free(out);
                return NULL;
            }
        } else {
            if (!buf_push(&out, &cap, &len, ch)) {
                storage_free(out);
                return NULL;
            }
        }
    }

    storage_free(out);
    return NULL;
}

static bool jparse_string_buf(json_cursor_t *c, char *dst, size_t dst_cap)
{
    char *s = jparse_string_alloc(c);
    if (!s) return false;
    if (dst && dst_cap > 0) {
        strncpy(dst, s, dst_cap - 1);
        dst[dst_cap - 1] = '\0';
    }
    storage_free(s);
    return true;
}

static bool jparse_int64(json_cursor_t *c, int64_t *out)
{
    jskip_ws(c);
    if (c->pos >= c->len) return false;
    size_t start = c->pos;
    bool neg = false;
    if (c->src[c->pos] == '-') {
        neg = true;
        c->pos++;
    }
    if (c->pos >= c->len || !isdigit((unsigned char)c->src[c->pos])) {
        c->pos = start;
        return false;
    }
    int64_t val = 0;
    while (c->pos < c->len && isdigit((unsigned char)c->src[c->pos])) {
        val = val * 10 + (c->src[c->pos] - '0');
        c->pos++;
    }
    /* Reject fractional numbers when integer is required */
    if (c->pos < c->len && (c->src[c->pos] == '.' || c->src[c->pos] == 'e' || c->src[c->pos] == 'E')) {
        c->pos = start;
        return false;
    }
    *out = neg ? -val : val;
    return true;
}

static bool jskip_value(json_cursor_t *c);

static bool jskip_array(json_cursor_t *c)
{
    if (!jconsume(c, '[')) return false;
    if (jconsume(c, ']')) return true;
    for (;;) {
        if (!jskip_value(c)) return false;
        if (jconsume(c, ']')) return true;
        if (!jconsume(c, ',')) return false;
    }
}

static bool jskip_object(json_cursor_t *c)
{
    if (!jconsume(c, '{')) return false;
    if (jconsume(c, '}')) return true;
    for (;;) {
        char *k = jparse_string_alloc(c);
        if (!k) return false;
        storage_free(k);
        if (!jconsume(c, ':')) return false;
        if (!jskip_value(c)) return false;
        if (jconsume(c, '}')) return true;
        if (!jconsume(c, ',')) return false;
    }
}

static bool jskip_value(json_cursor_t *c)
{
    jskip_ws(c);
    if (c->pos >= c->len) return false;
    char ch = c->src[c->pos];
    if (ch == '"') {
        char *s = jparse_string_alloc(c);
        if (!s) return false;
        storage_free(s);
        return true;
    }
    if (ch == '{') return jskip_object(c);
    if (ch == '[') return jskip_array(c);
    if (ch == 't' && c->pos + 4 <= c->len && memcmp(c->src + c->pos, "true", 4) == 0) {
        c->pos += 4;
        return true;
    }
    if (ch == 'f' && c->pos + 5 <= c->len && memcmp(c->src + c->pos, "false", 5) == 0) {
        c->pos += 5;
        return true;
    }
    if (ch == 'n' && c->pos + 4 <= c->len && memcmp(c->src + c->pos, "null", 4) == 0) {
        c->pos += 4;
        return true;
    }
    if (ch == '-' || isdigit((unsigned char)ch)) {
        if (c->src[c->pos] == '-') c->pos++;
        if (c->pos >= c->len || !isdigit((unsigned char)c->src[c->pos])) return false;
        while (c->pos < c->len && isdigit((unsigned char)c->src[c->pos])) c->pos++;
        if (c->pos < c->len && c->src[c->pos] == '.') {
            c->pos++;
            while (c->pos < c->len && isdigit((unsigned char)c->src[c->pos])) c->pos++;
        }
        if (c->pos < c->len && (c->src[c->pos] == 'e' || c->src[c->pos] == 'E')) {
            c->pos++;
            if (c->pos < c->len && (c->src[c->pos] == '+' || c->src[c->pos] == '-')) c->pos++;
            while (c->pos < c->len && isdigit((unsigned char)c->src[c->pos])) c->pos++;
        }
        return true;
    }
    return false;
}

static bool jparse_string_array_alloc(json_cursor_t *c, char ***out_arr, size_t *out_count, size_t max_items)
{
    if (!jconsume(c, '[')) return false;
    *out_arr = NULL;
    *out_count = 0;
    if (jconsume(c, ']')) return true;

    size_t cap = 4;
    char **arr = (char **)storage_calloc(cap, sizeof(char *));
    if (!arr) return false;
    size_t count = 0;

    for (;;) {
        char *s = jparse_string_alloc(c);
        if (!s) goto fail;
        if (count < max_items) {
            if (count == cap) {
                size_t ncap = cap * 2u;
                char **narr = (char **)storage_realloc(arr, ncap * sizeof(char *));
                if (!narr) { storage_free(s); goto fail; }
                arr = narr;
                cap = ncap;
            }
            arr[count++] = s;
        } else {
            storage_free(s);
        }
        if (jconsume(c, ']')) break;
        if (!jconsume(c, ',')) goto fail;
    }

    *out_arr = arr;
    *out_count = count;
    return true;

fail:
    for (size_t i = 0; i < count; i++) storage_free(arr[i]);
    storage_free(arr);
    return false;
}

static bool jparse_article(json_cursor_t *c, digest_article_t *a)
{
    memset(a, 0, sizeof(*a));
    if (!jconsume(c, '{')) return false;
    if (jconsume(c, '}')) return false;

    for (;;) {
        char key[64];
        if (!jparse_string_buf(c, key, sizeof(key))) goto fail;
        if (!jconsume(c, ':')) goto fail;

        if (strcmp(key, "id") == 0) {
            if (!jparse_string_buf(c, a->id, sizeof(a->id))) goto fail;
        } else if (strcmp(key, "channel") == 0) {
            if (!jparse_string_buf(c, a->channel, sizeof(a->channel))) goto fail;
        } else if (strcmp(key, "category") == 0) {
            if (!jparse_string_buf(c, a->category, sizeof(a->category))) goto fail;
        } else if (strcmp(key, "edition") == 0) {
            if (!jparse_string_buf(c, a->edition, sizeof(a->edition))) goto fail;
        } else if (strcmp(key, "source") == 0) {
            storage_free(a->source);
            a->source = jparse_string_alloc(c);
            if (!a->source) goto fail;
        } else if (strcmp(key, "title") == 0) {
            storage_free(a->title);
            a->title = jparse_string_alloc(c);
            if (!a->title) goto fail;
        } else if (strcmp(key, "lead") == 0) {
            storage_free(a->lead);
            a->lead = jparse_string_alloc(c);
            if (!a->lead) goto fail;
        } else if (strcmp(key, "url") == 0) {
            storage_free(a->url);
            a->url = jparse_string_alloc(c);
            if (!a->url) goto fail;
        } else if (strcmp(key, "paragraphs") == 0) {
            if (a->paragraphs) {
                for (size_t i = 0; i < a->paragraph_count; i++) storage_free(a->paragraphs[i]);
                storage_free(a->paragraphs);
                a->paragraphs = NULL;
                a->paragraph_count = 0;
            }
            if (!jparse_string_array_alloc(c, &a->paragraphs, &a->paragraph_count, NEWS_MAX_PARAGRAPHS)) {
                goto fail;
            }
        } else if (strcmp(key, "tags") == 0) {
            if (a->tags) {
                for (size_t i = 0; i < a->tag_count; i++) storage_free(a->tags[i]);
                storage_free(a->tags);
                a->tags = NULL;
                a->tag_count = 0;
            }
            if (!jparse_string_array_alloc(c, &a->tags, &a->tag_count, NEWS_MAX_TAGS)) {
                goto fail;
            }
        } else {
            /* Strict contract: reject unknown fields or skip? Skip safely for forward-compat,
             * except reject image fields to enforce text-only invariant. */
            if (strcmp(key, "image") == 0 || strcmp(key, "images") == 0 || strcmp(key, "image_url") == 0) {
                goto fail;
            }
            if (!jskip_value(c)) goto fail;
        }

        if (jconsume(c, '}')) break;
        if (!jconsume(c, ',')) goto fail;
    }

    /* Validate required article fields per digest_latest.schema.json */
    if (a->id[0] == '\0' || a->channel[0] == '\0' || a->edition[0] == '\0' ||
        !a->source || !a->title || !a->lead || !a->url || a->paragraph_count == 0) {
        goto fail;
    }
    return true;

fail:
    digest_article_free(a);
    return false;
}

/* -------------------------------------------------------------------------
 * Public JSON parse / serialize API
 * ------------------------------------------------------------------------- */

bool storage_parse_digest_json(const char *json,
                               size_t len,
                               digest_doc_t *out,
                               layout_cache_t *cache_to_invalidate)
{
    if (!json || !out) return false;

    digest_doc_t *tmp = (digest_doc_t *)storage_calloc(1, sizeof(*tmp));
    if (!tmp) return false;
    digest_doc_init(tmp);
    digest_article_t *item = NULL;

    json_cursor_t c = { .src = json, .len = len, .pos = 0 };
    bool has_schema = false;
    bool has_revision = false;
    bool has_articles = false;

    if (!jconsume(&c, '{')) goto fail;
    if (jconsume(&c, '}')) goto fail;

    for (;;) {
        char key[64];
        if (!jparse_string_buf(&c, key, sizeof(key))) goto fail;
        if (!jconsume(&c, ':')) goto fail;

        if (strcmp(key, "schema_version") == 0) {
            int64_t v = 0;
            if (!jparse_int64(&c, &v)) goto fail;
            tmp->schema_version = (int)v;
            has_schema = true;
        } else if (strcmp(key, "edition") == 0) {
            if (!jparse_string_buf(&c, tmp->edition, sizeof(tmp->edition))) goto fail;
        } else if (strcmp(key, "generated_at") == 0) {
            if (!jparse_string_buf(&c, tmp->generated_at, sizeof(tmp->generated_at))) goto fail;
        } else if (strcmp(key, "revision") == 0) {
            int64_t v = 0;
            if (!jparse_int64(&c, &v) || v < 1) goto fail;
            tmp->revision = (uint32_t)v;
            has_revision = true;
        } else if (strcmp(key, "articles") == 0) {
            if (!jconsume(&c, '[')) goto fail;
            has_articles = true;
            if (!jconsume(&c, ']')) {
                size_t cap = 4;
                tmp->articles = (digest_article_t *)storage_calloc(cap, sizeof(digest_article_t));
                if (!tmp->articles) goto fail;
                item = (digest_article_t *)storage_calloc(1, sizeof(*item));
                if (!item) goto fail;
                for (;;) {
                    memset(item, 0, sizeof(*item));
                    if (!jparse_article(&c, item)) goto fail;
                    if (tmp->article_count < NEWS_MAX_ARTICLES) {
                        if (tmp->article_count == cap) {
                            size_t ncap = cap * 2u;
                            digest_article_t *narr = (digest_article_t *)storage_realloc(
                                tmp->articles, ncap * sizeof(digest_article_t));
                            if (!narr) { digest_article_free(item); goto fail; }
                            tmp->articles = narr;
                            cap = ncap;
                        }
                        tmp->articles[tmp->article_count++] = *item;
                    } else {
                        digest_article_free(item);
                    }
                    if (jconsume(&c, ']')) break;
                    if (!jconsume(&c, ',')) goto fail;
                }
                storage_free(item);
                item = NULL;
            }
        } else {
            if (!jskip_value(&c)) goto fail;
        }

        if (jconsume(&c, '}')) break;
        if (!jconsume(&c, ',')) goto fail;
    }

    if (!has_schema || tmp->schema_version != NEWS_SCHEMA_VERSION ||
        !has_revision || !has_articles ||
        tmp->edition[0] == '\0' || tmp->generated_at[0] == '\0') {
        goto fail;
    }

    digest_doc_free(out);
    *out = *tmp;
    storage_free(tmp);

    /* Invalidate layout cache whenever a new digest is loaded */
    if (cache_to_invalidate) {
        layout_cache_invalidate(cache_to_invalidate);
    }
    return true;

fail:
    storage_free(item);
    digest_doc_free(tmp);
    storage_free(tmp);
    return false;
}

static bool jparse_fixed_id_array(json_cursor_t *c,
                                  char out_ids[][NEWS_ID_MAX_LEN],
                                  size_t *out_count,
                                  size_t max_items)
{
    if (!jconsume(c, '[')) return false;
    *out_count = 0;
    if (jconsume(c, ']')) return true;

    for (;;) {
        char id_buf[NEWS_ID_MAX_LEN];
        if (!jparse_string_buf(c, id_buf, sizeof(id_buf))) return false;
        if (*out_count < max_items && id_buf[0] != '\0') {
            /* Enforce uniqueness */
            bool dup = false;
            for (size_t i = 0; i < *out_count; i++) {
                if (strcmp(out_ids[i], id_buf) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                memcpy(out_ids[*out_count], id_buf, NEWS_ID_MAX_LEN);
                (*out_count)++;
            }
        }
        if (jconsume(c, ']')) break;
        if (!jconsume(c, ',')) return false;
    }
    return true;
}

bool storage_parse_device_state_json(const char *json,
                                     size_t len,
                                     device_state_t *out)
{
    if (!json || !out) return false;

    device_state_t *tmp = (device_state_t *)storage_calloc(1, sizeof(*tmp));
    if (!tmp) return false;
    device_state_init_default(tmp);

    json_cursor_t c = { .src = json, .len = len, .pos = 0 };
    bool has_schema = false;
    bool has_edition = false;
    bool has_dev_rev = false;
    bool has_base_rev = false;
    bool has_updated = false;
    bool has_starred = false;
    bool has_read = false;
    bool has_orient = false;
    bool has_font = false;

    if (!jconsume(&c, '{')) goto fail;
    if (jconsume(&c, '}')) goto fail;

    for (;;) {
        char key[64];
        if (!jparse_string_buf(&c, key, sizeof(key))) goto fail;
        if (!jconsume(&c, ':')) goto fail;

        if (strcmp(key, "schema_version") == 0) {
            int64_t v = 0;
            if (!jparse_int64(&c, &v)) goto fail;
            tmp->schema_version = (int)v;
            has_schema = true;
        } else if (strcmp(key, "edition") == 0) {
            if (!jparse_string_buf(&c, tmp->edition, sizeof(tmp->edition))) goto fail;
            has_edition = (tmp->edition[0] != '\0');
        } else if (strcmp(key, "device_revision") == 0) {
            int64_t v = 0;
            if (!jparse_int64(&c, &v) || v < 0) goto fail;
            tmp->device_revision = (uint32_t)v;
            has_dev_rev = true;
        } else if (strcmp(key, "base_revision") == 0) {
            int64_t v = 0;
            if (!jparse_int64(&c, &v) || v < 0) goto fail;
            tmp->base_revision = (uint32_t)v;
            has_base_rev = true;
        } else if (strcmp(key, "updated_at") == 0) {
            if (!jparse_string_buf(&c, tmp->updated_at, sizeof(tmp->updated_at))) goto fail;
            has_updated = (tmp->updated_at[0] != '\0');
        } else if (strcmp(key, "starred_ids") == 0) {
            if (!jparse_fixed_id_array(&c, tmp->starred_ids, &tmp->starred_count, STATE_MAX_STARRED_IDS)) {
                goto fail;
            }
            has_starred = true;
        } else if (strcmp(key, "read_ids") == 0) {
            if (!jparse_fixed_id_array(&c, tmp->read_ids, &tmp->read_count, STATE_MAX_READ_IDS)) {
                goto fail;
            }
            has_read = true;
        } else if (strcmp(key, "pref_orient") == 0) {
            char orient[32];
            if (!jparse_string_buf(&c, orient, sizeof(orient))) goto fail;
            if (strcmp(orient, "portrait") == 0) {
                tmp->pref_orient = LAYOUT_ORIENT_PORTRAIT;
            } else if (strcmp(orient, "landscape") == 0) {
                tmp->pref_orient = LAYOUT_ORIENT_LANDSCAPE;
            } else {
                goto fail;
            }
            has_orient = true;
        } else if (strcmp(key, "pref_font_scale") == 0) {
            int64_t v = 0;
            if (!jparse_int64(&c, &v) || (v != 1 && v != 2)) goto fail;
            tmp->pref_font_scale = (int)v;
            has_font = true;
        } else {
            if (!jskip_value(&c)) goto fail;
        }

        if (jconsume(&c, '}')) break;
        if (!jconsume(&c, ',')) goto fail;
    }

    if (!has_schema || tmp->schema_version != NEWS_SCHEMA_VERSION ||
        !has_edition || !has_dev_rev || !has_base_rev || !has_updated ||
        !has_starred || !has_read || !has_orient || !has_font) {
        goto fail;
    }

    tmp->dirty = false;
    *out = *tmp;
    storage_free(tmp);
    return true;

fail:
    storage_free(tmp);
    return false;
}

typedef struct {
    char *buf;
    size_t cap;
    size_t pos;
    bool overflow;
} jwriter_t;

static void jw_puts(jwriter_t *w, const char *s)
{
    while (*s) {
        if (w->pos + 1 < w->cap) {
            w->buf[w->pos++] = *s++;
        } else {
            w->overflow = true;
            return;
        }
    }
    if (w->cap > 0) w->buf[w->pos] = '\0';
}

static void jw_put_escaped_str(jwriter_t *w, const char *s)
{
    jw_puts(w, "\"");
    for (; *s && !w->overflow; s++) {
        char ch = *s;
        if (ch == '"') jw_puts(w, "\\\"");
        else if (ch == '\\') jw_puts(w, "\\\\");
        else if (ch == '\n') jw_puts(w, "\\n");
        else if (ch == '\r') jw_puts(w, "\\r");
        else if (ch == '\t') jw_puts(w, "\\t");
        else {
            char tmp[2] = { ch, '\0' };
            jw_puts(w, tmp);
        }
    }
    jw_puts(w, "\"");
}

static void jw_put_u32(jwriter_t *w, uint32_t v)
{
    char tmp[16];
    snprintf(tmp, sizeof(tmp), "%u", (unsigned)v);
    jw_puts(w, tmp);
}

size_t storage_serialize_device_state_json(const device_state_t *st,
                                           char *out_buf,
                                           size_t out_cap)
{
    if (!st || !out_buf || out_cap < 2) return 0;

    jwriter_t w = { .buf = out_buf, .cap = out_cap, .pos = 0, .overflow = false };
    out_buf[0] = '\0';

    jw_puts(&w, "{\n");
    jw_puts(&w, "  \"schema_version\": ");
    jw_put_u32(&w, (uint32_t)st->schema_version);
    jw_puts(&w, ",\n  \"edition\": ");
    jw_put_escaped_str(&w, st->edition);
    jw_puts(&w, ",\n  \"device_revision\": ");
    jw_put_u32(&w, st->device_revision);
    jw_puts(&w, ",\n  \"base_revision\": ");
    jw_put_u32(&w, st->base_revision);
    jw_puts(&w, ",\n  \"updated_at\": ");
    jw_put_escaped_str(&w, st->updated_at);

    jw_puts(&w, ",\n  \"starred_ids\": [");
    for (size_t i = 0; i < st->starred_count; i++) {
        if (i > 0) jw_puts(&w, ", ");
        jw_put_escaped_str(&w, st->starred_ids[i]);
    }
    jw_puts(&w, "]");

    jw_puts(&w, ",\n  \"read_ids\": [");
    for (size_t i = 0; i < st->read_count; i++) {
        if (i > 0) jw_puts(&w, ", ");
        jw_put_escaped_str(&w, st->read_ids[i]);
    }
    jw_puts(&w, "]");

    jw_puts(&w, ",\n  \"pref_orient\": ");
    jw_put_escaped_str(&w, st->pref_orient == LAYOUT_ORIENT_LANDSCAPE ? "landscape" : "portrait");

    jw_puts(&w, ",\n  \"pref_font_scale\": ");
    jw_put_u32(&w, (st->pref_font_scale == 2) ? 2u : 1u);
    jw_puts(&w, "\n}\n");

    return w.overflow ? 0 : w.pos;
}

/* -------------------------------------------------------------------------
 * Filesystem / LittleFS / SD helpers
 * ------------------------------------------------------------------------- */

bool storage_mount(const char *mount_point)
{
#ifdef ESP_PLATFORM
    if (s_sd_card != NULL) {
        return true;
    }

    const char *mp = (mount_point && mount_point[0] != '\0')
                         ? mount_point
                         : STORAGE_DEFAULT_MOUNT_POINT;

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = STORAGE_SDSPI_MOSI_GPIO,
        .miso_io_num = STORAGE_SDSPI_MISO_GPIO,
        .sclk_io_num = STORAGE_SDSPI_CLK_GPIO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4000,
    };

    esp_err_t ret = spi_bus_initialize(SPI3_HOST, &bus_cfg, SDSPI_DEFAULT_DMA);
    if (ret == ESP_OK) {
        s_sd_spi_initialized = true;
    } else if (ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to initialize SPI3_HOST for SD card: %s", esp_err_to_name(ret));
        return false;
    }

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;

    sdspi_device_config_t dev_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    dev_config.gpio_cs = STORAGE_SDSPI_CS_GPIO;
    dev_config.host_id = SPI3_HOST;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };

    s_sd_card = NULL;
    ret = esp_vfs_fat_sdspi_mount(mp, &host, &dev_config, &mount_config, &s_sd_card);
    if (ret != ESP_OK) {
        s_sd_card = NULL;
        ESP_LOGE(TAG, "Failed to mount SD card at %s: %s", mp, esp_err_to_name(ret));
        if (s_sd_spi_initialized) {
            spi_bus_free(SPI3_HOST);
            s_sd_spi_initialized = false;
        }
        return false;
    }

    strncpy(s_mount_point, mp, sizeof(s_mount_point) - 1);
    s_mount_point[sizeof(s_mount_point) - 1] = '\0';
    ESP_LOGI(TAG, "SD card mounted at %s (SPI3_HOST MISO=%d CLK=%d MOSI=%d CS=%d)",
             s_mount_point,
             STORAGE_SDSPI_MISO_GPIO, STORAGE_SDSPI_CLK_GPIO,
             STORAGE_SDSPI_MOSI_GPIO, STORAGE_SDSPI_CS_GPIO);
    sdmmc_card_print_info(stdout, s_sd_card);
    return true;
#else
    (void)mount_point;
    return true;
#endif
}

void storage_unmount(void)
{
#ifdef ESP_PLATFORM
    if (s_sd_card != NULL) {
        esp_err_t err = esp_vfs_fat_sdcard_unmount(s_mount_point, s_sd_card);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to unmount SD card at %s: %s",
                     s_mount_point, esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "SD card unmounted cleanly from %s", s_mount_point);
        }
        s_sd_card = NULL;
    }
    if (s_sd_spi_initialized) {
        esp_err_t err = spi_bus_free(SPI3_HOST);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to free SPI3_HOST: %s", esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "SPI3_HOST freed cleanly");
        }
        s_sd_spi_initialized = false;
    }
#endif
}

static char *read_entire_file(const char *path, size_t *out_len)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0) {
        fclose(fp);
        return NULL;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    char *buf = (char *)storage_alloc((size_t)sz + 1u);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t nread = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[nread] = '\0';
    if (out_len) *out_len = nread;
    return buf;
}

bool storage_load_digest_file(const char *path,
                              digest_doc_t *out,
                              layout_cache_t *cache_to_invalidate)
{
    size_t len = 0;
    char *buf = read_entire_file(path, &len);
    if (!buf) return false;
    bool ok = storage_parse_digest_json(buf, len, out, cache_to_invalidate);
    storage_free(buf);
    return ok;
}

bool storage_load_state_file(const char *path, device_state_t *out)
{
    size_t len = 0;
    char *buf = read_entire_file(path, &len);
    if (!buf) return false;
    bool ok = storage_parse_device_state_json(buf, len, out);
    storage_free(buf);
    return ok;
}

bool storage_save_state_file(const char *path, const device_state_t *st)
{
    if (!path || !st) return false;

    const size_t cap = 65536u;
    char *buf = (char *)storage_alloc(cap);
    if (!buf) return false;

    size_t written = storage_serialize_device_state_json(st, buf, cap);
    if (written == 0) {
        storage_free(buf);
        return false;
    }

    char tmp_path[256];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);

    FILE *fp = fopen(tmp_path, "wb");
    if (!fp) {
        storage_free(buf);
        return false;
    }
    bool ok = (fwrite(buf, 1, written, fp) == written);
    if (fclose(fp) != 0) ok = false;
    storage_free(buf);

    if (!ok) {
        remove(tmp_path);
        return false;
    }
    if (rename(tmp_path, path) != 0) {
        remove(tmp_path);
        return false;
    }
    return true;
}
