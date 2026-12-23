#ifndef EPAPER_NEWS_MODELS_H
#define EPAPER_NEWS_MODELS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "layout_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NEWS_SCHEMA_VERSION     1
#define NEWS_MAX_ARTICLES       50u
#define NEWS_MAX_PARAGRAPHS     30u
#define NEWS_MAX_TAGS           16u
#define NEWS_ID_MAX_LEN         65u
#define NEWS_SHORT_STR_MAX      64u
#define NEWS_TIMESTAMP_MAX      40u

#define STATE_MAX_STARRED_IDS   200u
#define STATE_MAX_READ_IDS      500u

typedef struct {
    char id[NEWS_ID_MAX_LEN];
    char channel[NEWS_SHORT_STR_MAX]; /* "news" | "dev_changelog" | "longform" | "field_notes" */
    char category[24];                /* "physics" | "maker" | "yokohama" | "ai_google" | "watch" */
    char edition[NEWS_SHORT_STR_MAX];
    char *source;
    char *title;
    char *lead;
    char *url;
    char **paragraphs;
    size_t paragraph_count;
    char **tags;
    size_t tag_count;
} digest_article_t;

typedef struct {
    int schema_version;
    char edition[NEWS_SHORT_STR_MAX];
    char generated_at[NEWS_TIMESTAMP_MAX];
    uint32_t revision;
    digest_article_t *articles;
    size_t article_count;
} digest_doc_t;

typedef struct {
    int schema_version;
    char edition[NEWS_SHORT_STR_MAX];
    uint32_t device_revision;
    uint32_t base_revision;
    char updated_at[NEWS_TIMESTAMP_MAX];
    char starred_ids[STATE_MAX_STARRED_IDS][NEWS_ID_MAX_LEN];
    size_t starred_count;
    char read_ids[STATE_MAX_READ_IDS][NEWS_ID_MAX_LEN];
    size_t read_count;
    layout_orientation_t pref_orient; /* serialized as "portrait" | "landscape" */
    int pref_font_scale;              /* 1 (standard/compact) | 2 (large) */

    /* Runtime-only flag (not serialized to device_state.json) */
    bool dirty;
} device_state_t;

void digest_doc_init(digest_doc_t *doc);
void digest_doc_free(digest_doc_t *doc);

void device_state_init_default(device_state_t *st);
bool device_state_is_starred(const device_state_t *st, const char *article_id);
bool device_state_toggle_star(device_state_t *st, const char *article_id);
bool device_state_is_read(const device_state_t *st, const char *article_id);
bool device_state_mark_read(device_state_t *st, const char *article_id);

static inline layout_font_scale_t device_state_layout_font(const device_state_t *st)
{
    return (st && st->pref_font_scale == 2) ? LAYOUT_FONT_LARGE : LAYOUT_FONT_SMALL;
}

#ifdef __cplusplus
}
#endif

#endif /* EPAPER_NEWS_MODELS_H */
