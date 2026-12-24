#include "test_harness.h"
#include "storage.h"

static void test_parse_schema_examples_and_cache_invalidation(void)
{
    /* Pre-populate a valid layout cache to verify digest load invalidates it */
    layout_cache_t cache;
    layout_cache_init(&cache);
    cache.valid = true;

    digest_doc_t digest;
    digest_doc_init(&digest);

    /* Load the real contract example created by @schemas-arch */
    ASSERT_TRUE(storage_load_digest_file(
        "../../schemas/examples/digest_latest.example.json", &digest, &cache));
    ASSERT_TRUE(!cache.valid); /* Must be invalidated on new digest load */
    ASSERT_EQ(digest.schema_version, 1);
    ASSERT_TRUE(digest.revision >= 1);
    ASSERT_TRUE(digest.article_count >= 1);
    ASSERT_TRUE(digest.articles[0].id[0] != '\0');
    ASSERT_TRUE(digest.articles[0].category[0] != '\0');
    ASSERT_TRUE(digest.articles[0].title != NULL);
    ASSERT_TRUE(digest.articles[0].paragraph_count >= 1);

    device_state_t st;
    device_state_init_default(&st);
    ASSERT_TRUE(storage_load_state_file(
        "../../schemas/examples/device_state.example.json", &st));
    ASSERT_EQ(st.schema_version, 1);
    ASSERT_TRUE(st.edition[0] != '\0');
    ASSERT_TRUE(st.pref_font_scale == 1 || st.pref_font_scale == 2);
    ASSERT_TRUE(!st.dirty);

    /* Mutate state (toggle star + flip orientation) and round-trip serialize -> parse */
    const char *first_id = digest.articles[0].id;
    bool was_starred = device_state_is_starred(&st, first_id);
    bool now_starred = device_state_toggle_star(&st, first_id);
    ASSERT_EQ(now_starred, !was_starred);
    ASSERT_TRUE(st.dirty);

    char out_json[8192];
    size_t written = storage_serialize_device_state_json(&st, out_json, sizeof(out_json));
    ASSERT_TRUE(written > 0);

    device_state_t roundtrip;
    device_state_init_default(&roundtrip);
    ASSERT_TRUE(storage_parse_device_state_json(out_json, written, &roundtrip));
    ASSERT_EQ(roundtrip.schema_version, st.schema_version);
    ASSERT_STR_EQ(roundtrip.edition, st.edition);
    ASSERT_EQ(roundtrip.device_revision, st.device_revision);
    ASSERT_EQ(roundtrip.base_revision, st.base_revision);
    ASSERT_EQ(roundtrip.starred_count, st.starred_count);
    ASSERT_EQ(roundtrip.read_count, st.read_count);
    ASSERT_EQ(roundtrip.pref_orient, st.pref_orient);
    ASSERT_EQ(roundtrip.pref_font_scale, st.pref_font_scale);
    ASSERT_EQ(device_state_is_starred(&roundtrip, first_id), now_starred);

    digest_doc_free(&digest);
}

static void test_parse_article_category_and_omitted_default(void)
{
    digest_doc_t digest;
    digest_doc_init(&digest);

    const char *json =
        "{\"schema_version\":1,\"edition\":\"2026-12-23-morning\","
        "\"generated_at\":\"2026-12-23T06:00:00Z\",\"revision\":2,"
        "\"articles\":["
        "{\"id\":\"art_phys\",\"channel\":\"news\",\"category\":\"physics\","
        "\"source\":\"S1\",\"title\":\"T1\",\"lead\":\"L1\",\"paragraphs\":[\"P1\"],"
        "\"url\":\"https://example.com/1\",\"tags\":[\"physics\"],\"edition\":\"2026-12-23-morning\"},"
        "{\"id\":\"art_legacy\",\"channel\":\"news\","
        "\"source\":\"S2\",\"title\":\"T2\",\"lead\":\"L2\",\"paragraphs\":[\"P2\"],"
        "\"url\":\"https://example.com/2\",\"tags\":[],\"edition\":\"2026-12-23-morning\"}"
        "]}";
    ASSERT_TRUE(storage_parse_digest_json(json, strlen(json), &digest, NULL));
    ASSERT_EQ(digest.article_count, 2);
    ASSERT_STR_EQ(digest.articles[0].category, "physics");
    ASSERT_STR_EQ(digest.articles[1].category, "");

    digest_doc_free(&digest);
}

static void test_reject_invalid_digest_and_images(void)
{
    digest_doc_t digest;
    digest_doc_init(&digest);

    /* Reject image_url field (hard constraint: text-only, no images) */
    const char *with_image =
        "{\"schema_version\":1,\"edition\":\"2026-12-23-morning\","
        "\"generated_at\":\"2026-12-23T06:00:00Z\",\"revision\":1,"
        "\"articles\":[{\"id\":\"art_1234\",\"channel\":\"news\",\"category\":\"physics\",\"source\":\"S\","
        "\"title\":\"T\",\"lead\":\"L\",\"paragraphs\":[\"P\"],"
        "\"url\":\"https://example.com\",\"tags\":[\"t\"],\"edition\":\"2026-12-23-morning\","
        "\"image_url\":\"https://example.com/a.jpg\"}]}";
    ASSERT_TRUE(!storage_parse_digest_json(with_image, strlen(with_image), &digest, NULL));

    /* Reject unsupported schema_version */
    const char *bad_ver =
        "{\"schema_version\":99,\"edition\":\"2026-12-23-morning\","
        "\"generated_at\":\"2026-12-23T06:00:00Z\",\"revision\":1,\"articles\":[]}";
    ASSERT_TRUE(!storage_parse_digest_json(bad_ver, strlen(bad_ver), &digest, NULL));

    digest_doc_free(&digest);
}

static void test_parse_large_commute_digest(void)
{
    const size_t cap = 512u * 1024u;
    char *json = (char *)malloc(cap);
    ASSERT_TRUE(json != NULL);

    size_t pos = 0;
    pos += (size_t)snprintf(json + pos, cap - pos,
                            "{\"schema_version\":1,\"edition\":\"2026-12-24-morning\","
                            "\"generated_at\":\"2026-12-24T04:30:00Z\",\"revision\":42,\"articles\":[");

    const char *long_jp_para =
        "本記事は通勤時間中にじっくり読める深掘り解説のテストデータです。"
        "背景となる技術仕様、周辺環境の変化、今後の展望について多角的に整理しています。"
        "電子ペーパー端末で1bppモノクロ表示した際にも段落構造が明確に伝わるよう構成されています。"
        "さらに複数の視点からの分析と具体的な数値データを交えて詳細に検証します。";

    const int n_articles = 30;
    const int n_paras = 12;
    for (int a = 0; a < n_articles; a++) {
        if (a > 0) json[pos++] = ',';
        pos += (size_t)snprintf(
            json + pos, cap - pos,
            "{\"id\":\"deep_%04d\",\"channel\":\"news\",\"category\":\"ai_google\","
            "\"source\":\"Deep Test\",\"title\":\"深掘り記事タイトル %d\","
            "\"lead\":\"リード文 %d\","
            "\"url\":\"https://example.com/deep/%d\","
            "\"tags\":[\"deep\",\"jp\"],\"edition\":\"2026-12-24-morning\",\"paragraphs\":[",
            a, a, a, a);
        for (int p = 0; p < n_paras; p++) {
            if (p > 0) json[pos++] = ',';
            pos += (size_t)snprintf(json + pos, cap - pos, "\"[%d-%d] %s\"", a, p, long_jp_para);
        }
        pos += (size_t)snprintf(json + pos, cap - pos, "]}");
    }
    pos += (size_t)snprintf(json + pos, cap - pos, "]}");
    ASSERT_TRUE(pos > 150u * 1024u);

    digest_doc_t digest;
    digest_doc_init(&digest);
    ASSERT_TRUE(storage_parse_digest_json(json, pos, &digest, NULL));
    ASSERT_EQ(digest.article_count, n_articles);
    ASSERT_EQ(digest.articles[n_articles - 1].paragraph_count, n_paras);
    ASSERT_TRUE(digest.articles[0].paragraphs[0] != NULL);
    ASSERT_TRUE(strlen(digest.articles[0].paragraphs[0]) > 400u);

    digest_doc_free(&digest);
    free(json);
}

void run_storage_tests(void)
{
    RUN_TEST(test_parse_schema_examples_and_cache_invalidation);
    RUN_TEST(test_parse_article_category_and_omitted_default);
    RUN_TEST(test_parse_large_commute_digest);
    RUN_TEST(test_reject_invalid_digest_and_images);
}
