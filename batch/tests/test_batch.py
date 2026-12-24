"""Unit tests for the stateless Cloud Run Jobs v2 batch pipeline."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from collections import Counter
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import MagicMock

BATCH_ROOT = Path(__file__).resolve().parent.parent
REPO_ROOT = BATCH_ROOT.parent
SCHEMAS_DIR = REPO_ROOT / "schemas"
FIXTURES_DIR = Path(__file__).resolve().parent / "fixtures"

if str(BATCH_ROOT) not in sys.path:
    sys.path.insert(0, str(BATCH_ROOT))

from src.fetcher import (  # noqa: E402
    CATEGORY_AI_GOOGLE,
    CATEGORY_MAKER,
    CATEGORY_PHYSICS,
    CATEGORY_WATCH,
    CATEGORY_YOKOHAMA,
    CHANNEL_NEWS,
    DEFAULT_CATEGORY_QUOTAS,
    DEFAULT_DIRECT_RSS_FEEDS,
    DEFAULT_GOOGLE_NEWS_QUERIES,
    DEFAULT_MAX_ARTICLES,
    MIN_BODY_EXCERPT_CHARS,
    GoogleNewsQuery,
    GoogleNewsRSSSource,
    LocalFeedFileSource,
    LocalFeedSpec,
    RawItem,
    SourceRegistry,
    build_google_news_rss_url,
    build_watch_queries,
    deduplicate_items,
    enrich_items_with_excerpts,
    extract_article_text,
    fetch_article_excerpt,
    filter_items_by_min_body,
    parse_feed_xml,
    select_balanced_items,
    title_similarity,
)
from src.gcs_store import GCSStore, LocalDirectoryStore, StorageConflictError  # noqa: E402
from src.main import main as cli_main, run_batch  # noqa: E402
from src.summarizer import (  # noqa: E402
    GeminiSummarizer,
    HeuristicSummarizer,
    build_digest_document,
    deduplicate_candidates,
)
from src.topics import TopicLoopConfig, get_active_topic_slugs, update_topics_watch  # noqa: E402


def _validate_against_schema(schema_filename: str, payload: dict) -> None:
    """Validate a JSON payload using the canonical schemas/validate_schemas.py script."""
    with tempfile.NamedTemporaryFile("w", suffix=".json", encoding="utf-8", delete=False) as tmp:
        json.dump(payload, tmp, ensure_ascii=False, indent=2)
        tmp_path = Path(tmp.name)
    try:
        proc = subprocess.run(
            [
                sys.executable,
                str(SCHEMAS_DIR / "validate_schemas.py"),
                "--schema",
                str(SCHEMAS_DIR / schema_filename),
                str(tmp_path),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            raise AssertionError(
                f"Schema validation failed for {schema_filename}:\n"
                f"STDOUT: {proc.stdout}\nSTDERR: {proc.stderr}"
            )
    finally:
        tmp_path.unlink(missing_ok=True)


class FakeNotFound(Exception):
    code = 404


class FakePreconditionFailed(Exception):
    code = 412


class FakeGCSBlob:
    """In-memory mock of ``google.cloud.storage.Blob`` enforcing ``if_generation_match``."""

    def __init__(self, bucket: "FakeGCSBucket", name: str) -> None:
        self._bucket = bucket
        self.name = name
        self.generation: int | None = None
        self.etag: str | None = None

    def reload(self) -> None:
        record = self._bucket.objects.get(self.name)
        if record is None:
            raise FakeNotFound(f"404 No such object: {self.name}")
        self.generation = record["generation"]
        self.etag = record["etag"]

    def download_as_bytes(self) -> bytes:
        record = self._bucket.objects.get(self.name)
        if record is None:
            raise FakeNotFound(f"404 No such object: {self.name}")
        return record["data"]

    def upload_from_string(
        self,
        data: bytes | str,
        content_type: str | None = None,
        if_generation_match: int | None = None,
    ) -> None:
        raw = data.encode("utf-8") if isinstance(data, str) else data
        record = self._bucket.objects.get(self.name)
        current_gen = record["generation"] if record is not None else 0
        if if_generation_match is not None and current_gen != if_generation_match:
            raise FakePreconditionFailed(
                f"412 Precondition Failed: expected gen {if_generation_match}, actual {current_gen}"
            )
        next_gen = current_gen + 1
        next_etag = f"etag-{next_gen}"
        self._bucket.objects[self.name] = {
            "data": raw,
            "generation": next_gen,
            "etag": next_etag,
            "content_type": content_type,
        }
        self.generation = next_gen
        self.etag = next_etag


class FakeGCSBucket:
    def __init__(self) -> None:
        self.objects: dict[str, dict] = {}

    def blob(self, name: str) -> FakeGCSBlob:
        return FakeGCSBlob(self, name)


class FakeGCSClient:
    def __init__(self) -> None:
        self.buckets: dict[str, FakeGCSBucket] = {}

    def bucket(self, name: str) -> FakeGCSBucket:
        return self.buckets.setdefault(name, FakeGCSBucket())


def _make_gnews_xml(items: list[tuple[str, str, str, str]]) -> bytes:
    """Build a minimal Google News RSS XML document from (title, link, source, pubDate) tuples."""
    item_xml = []
    for title, link, source, pub_date in items:
        item_xml.append(
            f"<item>"
            f"<title>{title} - {source}</title>"
            f"<link>{link}</link>"
            f"<guid>{link}</guid>"
            f"<pubDate>{pub_date}</pubDate>"
            f"<description>{title}</description>"
            f"<source url=\"https://example.com\">{source}</source>"
            f"</item>"
        )
    return (
        '<?xml version="1.0" encoding="UTF-8"?>'
        "<rss version=\"2.0\"><channel><title>Google News</title>"
        + "".join(item_xml)
        + "</channel></rss>"
    ).encode("utf-8")


class TestGCSAndLocalStore(unittest.TestCase):
    def test_gcs_store_first_run_autocreate_and_generation_concurrency(self) -> None:
        client = FakeGCSClient()
        store = GCSStore(bucket_name="test-bucket", client=client)

        # Missing object on first run returns None cleanly
        self.assertIsNone(store.read_json("digest_latest.json"))
        self.assertIsNone(store.read_json("device_state.json"))
        self.assertIsNone(store.read_json("topics_watch.json"))

        # First write succeeds using if_generation_match=0
        doc1 = store.write_json("digest_latest.json", {"revision": 1, "articles": []})
        self.assertEqual(doc1.revision, 1)
        self.assertEqual(doc1.generation, 1)

        loaded = store.read_json("digest_latest.json")
        self.assertIsNotNone(loaded)
        assert loaded is not None
        self.assertEqual(loaded.generation, 1)
        self.assertEqual(loaded.revision, 1)

        # Second write with matching generation succeeds
        doc2 = store.write_json(
            "digest_latest.json",
            {"revision": 2, "articles": []},
            expected_etag=loaded.etag,
            expected_revision=1,
            expected_generation=1,
        )
        self.assertEqual(doc2.generation, 2)
        self.assertEqual(doc2.revision, 2)

        # Stale generation raises StorageConflictError
        with self.assertRaises(StorageConflictError):
            store.write_json(
                "digest_latest.json",
                {"revision": 3, "articles": []},
                expected_generation=1,
            )

        # Non-monotonic revision raises StorageConflictError
        with self.assertRaises(StorageConflictError):
            store.write_json(
                "digest_latest.json",
                {"revision": 2, "articles": []},
                expected_generation=2,
            )

    def test_gcs_store_handles_concurrent_412_race(self) -> None:
        client = FakeGCSClient()
        store = GCSStore(bucket_name="test-bucket", client=client)
        # Simulate race: read returns None, but another writer creates object before upload_from_string
        bucket = client.bucket("test-bucket")

        orig_read = store.read_json

        def racing_read(filename: str):
            res = orig_read(filename)
            # Another writer sneaks in after read_json
            bucket.blob(filename).upload_from_string(b'{"revision": 1}', if_generation_match=0)
            return res

        store.read_json = racing_read  # type: ignore[method-assign]
        with self.assertRaises(StorageConflictError):
            store.write_json("topics_watch.json", {"revision": 1})

    def test_local_store_etag_generation_and_revision_conflicts(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            store = LocalDirectoryStore(tmpdir)
            self.assertIsNone(store.read_json("topics_watch.json"))

            doc1 = store.write_json("topics_watch.json", {"revision": 1, "v": "a"})
            self.assertEqual(doc1.revision, 1)
            self.assertEqual(doc1.generation, 1)

            with self.assertRaises(StorageConflictError):
                store.write_json(
                    "topics_watch.json",
                    {"revision": 2, "v": "b"},
                    expected_etag="stale-etag",
                    expected_revision=1,
                )

            with self.assertRaises(StorageConflictError):
                store.write_json(
                    "topics_watch.json",
                    {"revision": 2, "v": "b"},
                    expected_generation=99,
                )

            with self.assertRaises(StorageConflictError):
                store.write_json(
                    "topics_watch.json",
                    {"revision": 1, "v": "b"},
                    expected_etag=doc1.etag,
                    expected_revision=1,
                )

            doc2 = store.write_json(
                "topics_watch.json",
                {"revision": 2, "v": "b"},
                expected_etag=doc1.etag,
                expected_revision=1,
                expected_generation=1,
            )
            self.assertEqual(doc2.revision, 2)
            self.assertEqual(doc2.generation, 2)
            self.assertNotEqual(doc1.etag, doc2.etag)


class TestGoogleNewsFetcher(unittest.TestCase):
    def test_google_news_rss_url_builder(self) -> None:
        ja_url = build_google_news_rss_url("横浜 イベント", lang="ja")
        self.assertIn("https://news.google.com/rss/search?q=", ja_url)
        self.assertTrue(ja_url.endswith("&hl=ja&gl=JP&ceid=JP:ja"))

        en_url = build_google_news_rss_url("quantum gravity", lang="en")
        self.assertIn("quantum+gravity", en_url)
        self.assertTrue(en_url.endswith("&hl=en-US&gl=US&ceid=US:en"))

    def test_parse_google_news_rss_extracts_source_and_strips_suffix(self) -> None:
        items = parse_feed_xml(
            (FIXTURES_DIR / "sample_google_news_rss.xml").read_bytes(),
            source_name="Google News",
            channel=CHANNEL_NEWS,
            category=CATEGORY_PHYSICS,
            language="en",
        )
        self.assertEqual(len(items), 2)
        self.assertEqual(items[0].source, "Quanta Magazine")
        self.assertEqual(
            items[0].title,
            "New Loop Quantum Gravity Model Bridges Black Hole Entropy Gap",
        )
        self.assertEqual(items[0].category, CATEGORY_PHYSICS)
        self.assertEqual(items[0].language, "en")
        self.assertEqual(items[1].source, "Physics World")

    def test_default_queries_cover_all_four_core_categories(self) -> None:
        cats = {q.category for q in DEFAULT_GOOGLE_NEWS_QUERIES}
        self.assertEqual(
            cats,
            {CATEGORY_PHYSICS, CATEGORY_MAKER, CATEGORY_YOKOHAMA, CATEGORY_AI_GOOGLE},
        )
        # Verify EN + JP coverage for physics, maker, ai_google and JP for yokohama
        by_cat: dict[str, set[str]] = {}
        for q in DEFAULT_GOOGLE_NEWS_QUERIES:
            by_cat.setdefault(q.category, set()).add(q.lang)
        self.assertEqual(by_cat[CATEGORY_PHYSICS], {"en", "ja"})
        self.assertEqual(by_cat[CATEGORY_MAKER], {"en", "ja"})
        self.assertEqual(by_cat[CATEGORY_YOKOHAMA], {"ja"})
        self.assertEqual(by_cat[CATEGORY_AI_GOOGLE], {"en", "ja"})

    def test_google_news_source_balances_categories_and_deduplicates(self) -> None:
        queries = [
            GoogleNewsQuery(category=CATEGORY_PHYSICS, query="physics", lang="en"),
            GoogleNewsQuery(category=CATEGORY_MAKER, query="esp32", lang="en"),
            GoogleNewsQuery(category=CATEGORY_YOKOHAMA, query="yokohama", lang="ja"),
            GoogleNewsQuery(category=CATEGORY_AI_GOOGLE, query="gemini", lang="en"),
        ]

        requested_urls: list[str] = []

        def fake_fetch(url: str) -> bytes:
            requested_urls.append(url)
            if "physics" in url:
                return _make_gnews_xml(
                    [
                        ("Quantum Gravity Paper 1", "https://ex.com/p1", "Quanta", "Wed, 23 Dec 2026 04:00:00 GMT"),
                        ("Quantum Gravity Paper 2", "https://ex.com/p2", "Nature", "Wed, 23 Dec 2026 03:00:00 GMT"),
                        ("Quantum Gravity Paper 3", "https://ex.com/p3", "ArXiv", "Wed, 23 Dec 2026 02:00:00 GMT"),
                        ("Quantum Gravity Paper 4", "https://ex.com/p4", "APS", "Wed, 23 Dec 2026 01:00:00 GMT"),
                    ]
                )
            if "esp32" in url:
                return _make_gnews_xml(
                    [
                        ("ZMK Split Keyboard Build", "https://ex.com/m1", "Hackaday", "Wed, 23 Dec 2026 04:00:00 GMT"),
                        ("ESP32-S3 E-Paper Guide", "https://ex.com/m2", "CNX", "Wed, 23 Dec 2026 03:00:00 GMT"),
                        ("ESP32-S3 E-Paper Guide!", "https://ex.com/m2-dup", "CNX Mirror", "Wed, 23 Dec 2026 02:30:00 GMT"),
                        ("DIY Low Power Board", "https://ex.com/m3", "Maker", "Wed, 23 Dec 2026 02:00:00 GMT"),
                    ]
                )
            if "yokohama" in url:
                return _make_gnews_xml(
                    [
                        ("横浜みなとみらい冬イベント", "https://ex.com/y1", "横浜経済新聞", "Wed, 23 Dec 2026 04:00:00 GMT"),
                        ("赤レンガ倉庫マーケット開催", "https://ex.com/y2", "神奈川新聞", "Wed, 23 Dec 2026 03:00:00 GMT"),
                        ("山下公園イルミネーション", "https://ex.com/y3", "ハマ経", "Wed, 23 Dec 2026 02:00:00 GMT"),
                    ]
                )
            if "gemini" in url:
                return _make_gnews_xml(
                    [
                        ("Google Gemini Update", "https://ex.com/a1", "Google Blog", "Wed, 23 Dec 2026 04:00:00 GMT"),
                        ("Google Antigravity Release", "https://ex.com/a2", "TechCrunch", "Wed, 23 Dec 2026 03:00:00 GMT"),
                        ("Gemini API New Features", "https://ex.com/a3", "InfoQ", "Wed, 23 Dec 2026 02:00:00 GMT"),
                    ]
                )
            # Dynamic watch topic query
            return _make_gnews_xml(
                [
                    ("Watch Topic Deep Dive 1", "https://ex.com/w1", "Wired", "Wed, 23 Dec 2026 04:00:00 GMT"),
                    ("Watch Topic Deep Dive 2", "https://ex.com/w2", "LWN", "Wed, 23 Dec 2026 03:00:00 GMT"),
                ]
            )

        src = GoogleNewsRSSSource(queries=queries, fetcher_fn=fake_fetch)
        items = src.fetch(topics=["e-paper"], max_items=14)

        # Dynamic watch queries must have been issued for active topic "e-paper"
        self.assertTrue(any("e+paper" in u for u in requested_urls))
        # Deduplication removed "ESP32-S3 E-Paper Guide!" (same normalized title)
        titles = [it.title for it in items]
        self.assertNotIn("ESP32-S3 E-Paper Guide!", titles)
        # Balanced across all 5 categories
        counts = Counter(it.category for it in items)
        self.assertEqual(
            set(counts.keys()),
            {CATEGORY_PHYSICS, CATEGORY_MAKER, CATEGORY_YOKOHAMA, CATEGORY_AI_GOOGLE, CATEGORY_WATCH},
        )
        self.assertEqual(len(items), 14)
        for cat in (CATEGORY_PHYSICS, CATEGORY_MAKER, CATEGORY_YOKOHAMA, CATEGORY_AI_GOOGLE):
            self.assertGreaterEqual(counts[cat], 2)
        self.assertGreaterEqual(counts[CATEGORY_WATCH], 2)


class TestSummarizer(unittest.TestCase):
    def _sample_en_item(self) -> RawItem:
        return RawItem(
            external_id="id-en-1",
            source="Quanta Magazine",
            channel=CHANNEL_NEWS,
            category=CATEGORY_PHYSICS,
            title="New Loop Quantum Gravity Model Bridges Black Hole Entropy Gap",
            summary="Physicists proposed a revised spin-foam calculation reconciling black hole entropy scaling.",
            url="https://news.google.com/rss/articles/CBMiQuantumGravity001",
            published_at="2026-12-23T01:00:00Z",
            raw_tags=("Quantum Gravity", "Physics"),
            language="en",
        )

    def test_gemini_summarizer_translates_to_japanese_with_category(self) -> None:
        mock_client = MagicMock()
        mock_client.interactions.create.return_value = SimpleNamespace(
            output_text=json.dumps(
                {
                    "title": "ループ量子重力理論の新モデル、ブラックホールエントロピーの謎に迫る",
                    "lead": "物理学研究チームがブラックホールのエントロピー計算の食い違いを解消する新手法を発表しました。",
                    "paragraphs": [
                        "量子重力理論における長年の課題であったブラックホールのエントロピー計算について、新たなスピンフォーム手法が提案されました。",
                        "今回の理論モデルは一般相対性理論と量子力学の整合性を高める一歩として注目されています。",
                    ],
                    "tags": ["quantum-gravity", "physics"],
                    "category": "physics",
                },
                ensure_ascii=False,
            )
        )
        summarizer = GeminiSummarizer(model="gemini-4-hydrogen", client=mock_client)
        article = summarizer.format_article(self._sample_en_item(), edition="2026-12-23-morning")

        call_kwargs = mock_client.interactions.create.call_args.kwargs
        self.assertEqual(call_kwargs["model"], "gemini-4-hydrogen")
        self.assertIn("natural Japanese", call_kwargs["input"])
        self.assertEqual(call_kwargs["response_format"]["mime_type"], "application/json")
        self.assertIn("category", call_kwargs["response_format"]["schema"]["properties"])
        self.assertEqual(article["category"], "physics")
        self.assertIn("ループ量子重力", article["title"])

        digest = build_digest_document("2026-12-23-morning", revision=1, articles=[article])
        _validate_against_schema("digest_latest.schema.json", digest)

    def test_heuristic_summarizer_conforms_to_v2_digest_schema(self) -> None:
        summarizer = HeuristicSummarizer()
        article = summarizer.format_article(
            self._sample_en_item(),
            edition="2026-12-23-morning",
            active_topics=["quantum-gravity"],
        )
        self.assertEqual(article["category"], CATEGORY_PHYSICS)
        digest = build_digest_document("2026-12-23-morning", revision=1, articles=[article])
        _validate_against_schema("digest_latest.schema.json", digest)


class TestTopicsAndWatchQueryLoop(unittest.TestCase):
    def _article_index(self) -> dict[str, dict]:
        return {
            "art_0001": {"id": "art_0001", "category": "maker", "tags": ["epaper", "esp32"]},
            "art_0002": {"id": "art_0002", "category": "maker", "tags": ["epaper", "zmk"]},
            "art_0003": {"id": "art_0003", "category": "physics", "tags": ["quantum_gravity", "lhc", "string_theory", "cosmology"]},
        }

    def test_star_promotion_to_watch_queries_and_immediate_unstar_removal(self) -> None:
        # Step 1: User stars art_0001 -> epaper & esp32 become active watch queries
        state1 = {
            "schema_version": 1,
            "edition": "2026-12-23-morning",
            "device_revision": 1,
            "base_revision": 0,
            "updated_at": "2026-12-23T01:00:00Z",
            "starred_ids": ["art_0001"],
            "read_ids": ["art_0001"],
            "pref_orient": "portrait",
            "pref_font_scale": 1,
        }
        watch1 = update_topics_watch(
            device_state=state1,
            prior_topics_watch=None,
            article_index=self._article_index(),
            now_iso="2026-12-23T04:00:00Z",
        )
        _validate_against_schema("topics_watch.schema.json", watch1)
        active1 = get_active_topic_slugs(watch1)
        self.assertEqual(set(active1), {"epaper", "esp32"})

        watch_queries1 = build_watch_queries(active1)
        self.assertTrue(all(q.category == CATEGORY_WATCH for q in watch_queries1))
        self.assertTrue(any("epaper" in q.query for q in watch_queries1))
        self.assertTrue(any("esp32" in q.query for q in watch_queries1))

        # Step 2: User unstars art_0001 -> topics immediately removed -> zero watch queries
        state2 = dict(state1, device_revision=2, starred_ids=[])
        watch2 = update_topics_watch(
            device_state=state2,
            prior_topics_watch=watch1,
            article_index=self._article_index(),
            now_iso="2026-12-24T04:00:00Z",
        )
        _validate_against_schema("topics_watch.schema.json", watch2)
        active2 = get_active_topic_slugs(watch2)
        self.assertEqual(active2, [])
        self.assertEqual(build_watch_queries(active2), [])
        for topic in watch2["topics"]:
            self.assertEqual(topic["status"], "removed")
            self.assertEqual(topic["weight"], 0.0)
            self.assertEqual(topic["source_article_ids"], [])

    def test_bounded_expansion_caps_active_topics(self) -> None:
        cfg = TopicLoopConfig(max_active_topics=2, max_new_per_run=2)
        state = {"device_revision": 1, "starred_ids": ["art_0003"]}
        watch = update_topics_watch(
            device_state=state,
            prior_topics_watch=None,
            article_index=self._article_index(),
            config=cfg,
            now_iso="2026-12-23T04:00:00Z",
        )
        _validate_against_schema("topics_watch.schema.json", watch)
        active = [t for t in watch["topics"] if t["status"] == "active"]
        self.assertEqual(len(active), 2)


class TestDryRunAndFirstRunEndToEnd(unittest.TestCase):
    def test_cli_dry_run_produces_schema_valid_v2_outputs(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            out_dir = Path(tmpdir)
            rc = cli_main(
                [
                    "--dry-run",
                    "--fixture-dir",
                    str(FIXTURES_DIR),
                    "--output-dir",
                    str(out_dir),
                    "--edition",
                    "2026-12-23-morning",
                    "--max-articles",
                    "14",
                ]
            )
            self.assertEqual(rc, 0)

            digest = json.loads((out_dir / "digest_latest.json").read_text(encoding="utf-8"))
            topics = json.loads((out_dir / "topics_watch.json").read_text(encoding="utf-8"))

            _validate_against_schema("digest_latest.schema.json", digest)
            _validate_against_schema("topics_watch.schema.json", topics)

            # Verify unstar removal & star promotion
            by_slug = {t["topic"]: t for t in topics["topics"]}
            self.assertEqual(by_slug["legacy_topic"]["status"], "removed")
            self.assertEqual(by_slug["legacy_topic"]["weight"], 0.0)
            self.assertEqual(by_slug["epaper"]["status"], "active")
            self.assertEqual(by_slug["esp32"]["status"], "active")

            # Digest revision incremented from fixture revision 3 -> 4, all articles have valid category
            self.assertEqual(digest["revision"], 4)
            self.assertGreaterEqual(len(digest["articles"]), 6)
            categories = {a["category"] for a in digest["articles"]}
            self.assertTrue({CATEGORY_PHYSICS, CATEGORY_YOKOHAMA, CATEGORY_MAKER}.issubset(categories))

    def test_first_run_on_empty_gcs_bucket_creates_objects_cleanly(self) -> None:
        client = FakeGCSClient()
        store = GCSStore(bucket_name="fresh-bucket", client=client)
        src = LocalFeedFileSource(
            [
                LocalFeedSpec("Google News", FIXTURES_DIR / "sample_google_news_rss.xml", CHANNEL_NEWS, CATEGORY_PHYSICS, "en"),
                LocalFeedSpec("NHK News", FIXTURES_DIR / "sample_rss.xml", CHANNEL_NEWS, CATEGORY_YOKOHAMA, "ja"),
            ]
        )
        summary = run_batch(
            store=store,
            registry=SourceRegistry([src]),
            summarizer=HeuristicSummarizer(),
            edition="2026-12-23-morning",
            max_articles=14,
            now_iso="2026-12-23T04:00:00Z",
        )
        self.assertEqual(summary["digest_revision"], 1)
        self.assertEqual(summary["topics_revision"], 1)
        self.assertEqual(summary["articles_count"], 4)

        digest_doc = store.read_json("digest_latest.json")
        topics_doc = store.read_json("topics_watch.json")
        self.assertIsNotNone(digest_doc)
        self.assertIsNotNone(topics_doc)
        assert digest_doc is not None and topics_doc is not None
        _validate_against_schema("digest_latest.schema.json", digest_doc.data)
        _validate_against_schema("topics_watch.schema.json", topics_doc.data)


class TestCommuteVolumeUpgrades(unittest.TestCase):
    def test_default_volume_and_category_quotas(self) -> None:
        self.assertEqual(DEFAULT_MAX_ARTICLES, 28)
        self.assertLessEqual(DEFAULT_MAX_ARTICLES, 50)
        self.assertEqual(
            DEFAULT_CATEGORY_QUOTAS,
            {
                CATEGORY_PHYSICS: 8,
                CATEGORY_MAKER: 8,
                CATEGORY_YOKOHAMA: 6,
                CATEGORY_AI_GOOGLE: 6,
            },
        )
        self.assertEqual(sum(DEFAULT_CATEGORY_QUOTAS.values()), DEFAULT_MAX_ARTICLES)

        # Build 12 items per core category + 5 watch items
        items: list[RawItem] = []
        for cat in (CATEGORY_PHYSICS, CATEGORY_MAKER, CATEGORY_YOKOHAMA, CATEGORY_AI_GOOGLE, CATEGORY_WATCH):
            count = 5 if cat == CATEGORY_WATCH else 12
            for i in range(count):
                items.append(
                    RawItem(
                        external_id=f"{cat}-{i}",
                        source=f"Source {cat}",
                        channel=CHANNEL_NEWS,
                        category=cat,
                        title=f"{cat} Article Title {i}",
                        summary=f"Summary text for {cat} article {i}.",
                        url=f"https://example.com/{cat}/{i}",
                        published_at=f"2026-12-24T{i:02d}:00:00Z",
                        language="en",
                    )
                )

        # Without watch items -> exact 8/8/6/6 = 28
        core_only = [it for it in items if it.category != CATEGORY_WATCH]
        selected_core = select_balanced_items(core_only, max_items=DEFAULT_MAX_ARTICLES)
        self.assertEqual(len(selected_core), 28)
        core_counts = Counter(it.category for it in selected_core)
        self.assertEqual(dict(core_counts), DEFAULT_CATEGORY_QUOTAS)

        # With watch items -> dynamic watch slots reserved, total capped at 28
        selected_with_watch = select_balanced_items(items, max_items=DEFAULT_MAX_ARTICLES)
        self.assertEqual(len(selected_with_watch), 28)
        watch_counts = Counter(it.category for it in selected_with_watch)
        self.assertGreaterEqual(watch_counts[CATEGORY_WATCH], 1)
        self.assertLessEqual(watch_counts[CATEGORY_WATCH], 4)

        # Hard schema cap at 50 even if caller asks for more
        selected_capped = select_balanced_items(items, max_items=100)
        self.assertEqual(len(selected_capped), 50)

    def test_maker_queries_cover_zmk_split_esp32_espidf_epaper_and_diy(self) -> None:
        maker_queries = [q for q in DEFAULT_GOOGLE_NEWS_QUERIES if q.category == CATEGORY_MAKER]
        en_blob = " ".join(q.query.lower() for q in maker_queries if q.lang == "en")
        ja_blob = " ".join(q.query.lower() for q in maker_queries if q.lang == "ja")
        for term in ("zmk", "split keyboard", "esp32-s3", "esp-idf", "e-paper", "diy hardware"):
            self.assertIn(term, en_blob)
        for term in ("zmk", "分割キーボード", "esp32-s3", "esp-idf", "電子ペーパー"):
            self.assertIn(term, ja_blob)

    def test_extract_article_text_strips_boilerplate_and_caps_length(self) -> None:
        sample_html = (
            "<html><head><style>.x{color:red}</style><script>alert(1)</script></head>"
            "<body>"
            "<nav><p>Navigation menu item should be skipped here completely.</p></nav>"
            "<article>"
            "<h1>Breakthrough in ESP32-S3 E-Paper Low Power Firmware</h1>"
            "<p>Researchers and DIY hardware builders have released an updated ESP-IDF driver targeting 1bpp monochrome panels.</p>"
            "<p>Researchers and DIY hardware builders have released an updated ESP-IDF driver targeting 1bpp monochrome panels.</p>"
            "<p>The revised partial refresh routine cuts wake time significantly during offline morning digest sync sessions.</p>"
            "</article>"
            "<footer><p>Copyright notice footer text should also be skipped.</p></footer>"
            "</body></html>"
        )
        text = extract_article_text(sample_html, max_chars=6000)
        self.assertIn("Breakthrough in ESP32-S3 E-Paper", text)
        self.assertIn("revised partial refresh routine", text)
        self.assertNotIn("alert(1)", text)
        self.assertNotIn("Navigation menu", text)
        self.assertNotIn("Copyright notice", text)
        # Adjacent duplicate paragraph should be deduplicated
        self.assertEqual(text.count("updated ESP-IDF driver"), 1)

        capped = extract_article_text(sample_html, max_chars=80)
        self.assertLessEqual(len(capped), 80)

    def test_fetch_article_excerpt_handles_errors_and_google_news_shell(self) -> None:
        def failing_fetch(_url: str) -> bytes:
            raise TimeoutError("simulated timeout")

        self.assertEqual(
            fetch_article_excerpt("https://example.com/blocked", fetcher_fn=failing_fetch),
            "",
        )

        # Google News JS redirect shell yields empty excerpt cleanly
        shell_html = (
            "<html><head><title>Google News</title></head>"
            "<body><c-wiz><script>window.location='https://example.com';</script></c-wiz></body></html>"
        ).encode("utf-8")
        self.assertEqual(
            fetch_article_excerpt(
                "https://news.google.com/rss/articles/CBMiOpaqueRedirect",
                fetcher_fn=lambda _u: shell_html,
            ),
            "",
        )

        # Valid HTML enriches items in parallel without modifying items that fail
        good_html = (
            "<html><body><article>"
            "<p>First substantial paragraph describing the new split wireless keyboard build using ZMK firmware on nRF52840 controllers.</p>"
            "<p>Second substantial paragraph detailing the battery life measurements and custom e-paper status display integration notes.</p>"
            "</article></body></html>"
        ).encode("utf-8")

        def mixed_fetch(url: str) -> bytes:
            if "good" in url:
                return good_html
            raise RuntimeError("403 forbidden")

        items = [
            RawItem(
                external_id="1",
                source="Hackaday",
                channel=CHANNEL_NEWS,
                category=CATEGORY_MAKER,
                title="ZMK Build",
                summary="Short",
                url="https://example.com/good",
                published_at="2026-12-24T01:00:00Z",
                language="en",
            ),
            RawItem(
                external_id="2",
                source="Paywall",
                channel=CHANNEL_NEWS,
                category=CATEGORY_PHYSICS,
                title="Paywalled",
                summary="Short",
                url="https://example.com/bad",
                published_at="2026-12-24T00:00:00Z",
                language="en",
            ),
        ]
        enriched = enrich_items_with_excerpts(items, max_workers=2, fetcher_fn=mixed_fetch)
        self.assertIn("split wireless keyboard", enriched[0].body_excerpt)
        self.assertEqual(enriched[1].body_excerpt, "")

    def test_gemini_deep_dive_prompt_and_12_paragraph_schema_validation(self) -> None:
        base_para = (
            "今回報じられた研究では、量子重力理論におけるブラックホールの情報問題に対して新たな数値的アプローチが提案された。"
            "一般的な背景として、一般相対性理論と量子力学を矛盾なく統合する試みは半世紀以上にわたり理論物理学の最大課題であり続けている。"
            "この手法は将来の観測データや理論的検証と照らし合わせることで、さらなる精緻化が期待される。"
        )
        paragraphs = [f"第{i + 1}段落。{base_para}" for i in range(12)]
        total_chars = sum(len(p) for p in paragraphs)
        self.assertGreaterEqual(total_chars, 1800)

        mock_client = MagicMock()
        mock_client.interactions.create.return_value = SimpleNamespace(
            output_text=json.dumps(
                {
                    "title": "量子重力理論の新手法、ブラックホール情報問題の解明に前進",
                    "lead": "研究チームが一般相対性理論と量子力学の整合性に迫る新しいアプローチを発表し、今後の検証が注目されています。",
                    "paragraphs": paragraphs,
                    "tags": ["quantum-gravity", "physics", "black-hole"],
                    "category": "physics",
                },
                ensure_ascii=False,
            )
        )
        item = RawItem(
            external_id="deep-1",
            source="Quanta Magazine",
            channel=CHANNEL_NEWS,
            category=CATEGORY_PHYSICS,
            title="New Quantum Gravity Approach",
            summary="A new approach tackles the black hole information paradox.",
            url="https://example.com/quantum-gravity",
            published_at="2026-12-24T01:00:00Z",
            raw_tags=("physics",),
            language="en",
            body_excerpt="Full fetched article text describing the revised calculation framework.",
        )
        summarizer = GeminiSummarizer(model="gemini-4-hydrogen", client=mock_client)
        article = summarizer.format_article(item, edition="2026-12-24-morning")

        prompt = mock_client.interactions.create.call_args.kwargs["input"]
        self.assertIn("10 to 14", prompt)
        self.assertIn("NEVER fabricate", prompt)
        self.assertIn("Full fetched article text describing the revised calculation framework.", prompt)
        self.assertEqual(len(article["paragraphs"]), 12)

        digest = build_digest_document("2026-12-24-morning", revision=1, articles=[article])
        _validate_against_schema("digest_latest.schema.json", digest)

    def test_concurrent_summarization_preserves_order_and_isolates_failure(self) -> None:
        client = FakeGCSClient()
        store = GCSStore(bucket_name="concurrent-bucket", client=client)
        src = LocalFeedFileSource(
            [
                LocalFeedSpec("Google News", FIXTURES_DIR / "sample_google_news_rss.xml", CHANNEL_NEWS, CATEGORY_PHYSICS, "en"),
                LocalFeedSpec("NHK News", FIXTURES_DIR / "sample_rss.xml", CHANNEL_NEWS, CATEGORY_YOKOHAMA, "ja"),
            ]
        )

        class SelectiveFailSummarizer:
            def format_article(self, item: RawItem, edition: str, active_topics=()):
                if item.category == CATEGORY_YOKOHAMA and "0" in item.external_id:
                    raise RuntimeError("transient LLM error")
                return {
                    "id": item.stable_id(edition),
                    "channel": item.channel,
                    "category": item.category,
                    "source": item.source,
                    "title": f"[JP] {item.title}",
                    "lead": item.summary[:120],
                    "paragraphs": [item.summary],
                    "url": item.url,
                    "tags": [item.category],
                    "edition": edition,
                }

        summary = run_batch(
            store=store,
            registry=SourceRegistry([src]),
            summarizer=SelectiveFailSummarizer(),  # type: ignore[arg-type]
            edition="2026-12-24-morning",
            max_articles=28,
            now_iso="2026-12-24T04:00:00Z",
            enrich_excerpts=False,
            summary_workers=4,
        )
        self.assertEqual(summary["articles_count"], 4)
        digest_doc = store.read_json("digest_latest.json")
        assert digest_doc is not None
        _validate_against_schema("digest_latest.schema.json", digest_doc.data)
        titles = [a["title"] for a in digest_doc.data["articles"]]
        self.assertTrue(any(t.startswith("[JP] ") for t in titles))


class TestV4QualityGatesAndDedup(unittest.TestCase):
    def test_default_direct_feeds_cover_all_core_categories(self) -> None:
        cats = {f.category for f in DEFAULT_DIRECT_RSS_FEEDS}
        self.assertEqual(cats, {CATEGORY_PHYSICS, CATEGORY_MAKER, CATEGORY_YOKOHAMA, CATEGORY_AI_GOOGLE})
        self.assertEqual(MIN_BODY_EXCERPT_CHARS, 300)

    def test_filter_items_by_min_body_drops_unfetchable_and_short_items(self) -> None:
        long_body = "A" * 350
        short_body = "B" * 120
        items = [
            RawItem("1", "S1", CHANNEL_NEWS, "Empty body item", "head", "https://example.com/1", "2026-12-24T01:00:00Z", CATEGORY_PHYSICS, body_excerpt=""),
            RawItem("2", "S2", CHANNEL_NEWS, "Short body item", "head", "https://example.com/2", "2026-12-24T01:00:00Z", CATEGORY_PHYSICS, body_excerpt=short_body),
            RawItem("3", "S3", CHANNEL_NEWS, "Rich body item", "head", "https://example.com/3", "2026-12-24T01:00:00Z", CATEGORY_PHYSICS, body_excerpt=long_body),
        ]
        kept, dropped = filter_items_by_min_body(items, min_body_chars=300)
        self.assertEqual(dropped, 2)
        self.assertEqual([i.external_id for i in kept], ["3"])

        # Disabled when min_body_chars <= 0 (used in offline --dry-run)
        kept_all, dropped_zero = filter_items_by_min_body(items, min_body_chars=0)
        self.assertEqual(len(kept_all), 3)
        self.assertEqual(dropped_zero, 0)

    def test_deterministic_similarity_dedup_en_and_jp_keeps_richest_excerpt(self) -> None:
        items = [
            RawItem(
                "en-thin",
                "Outlet A",
                CHANNEL_NEWS,
                "Google launches Gemini Helium AI model today",
                "short",
                "https://news.google.com/rss/articles/abc?oc=5",
                "2026-12-24T01:00:00Z",
                CATEGORY_AI_GOOGLE,
                language="en",
                body_excerpt="thin " * 20,
            ),
            RawItem(
                "en-rich",
                "Outlet B",
                CHANNEL_NEWS,
                "Google launches new Gemini Helium AI model",
                "rich",
                "https://example.com/gemini-helium?utm_source=rss",
                "2026-12-24T02:00:00Z",
                CATEGORY_AI_GOOGLE,
                language="en",
                body_excerpt="detailed factual coverage " * 40,
            ),
            RawItem(
                "jp-thin",
                "JP A",
                CHANNEL_NEWS,
                "横浜みなとみらいで冬イルミネーションイベント開催",
                "jp short",
                "https://example.jp/yokohama-1",
                "2026-12-24T01:00:00Z",
                CATEGORY_YOKOHAMA,
                language="ja",
                body_excerpt="短い本文" * 10,
            ),
            RawItem(
                "jp-rich",
                "JP B",
                CHANNEL_NEWS,
                "横浜・みなとみらいで冬のイルミネーションイベントが開催",
                "jp rich",
                "https://example.jp/yokohama-2",
                "2026-12-24T02:00:00Z",
                CATEGORY_YOKOHAMA,
                language="ja",
                body_excerpt="みなとみらい各施設で開催される詳細なイベント情報。" * 30,
            ),
            RawItem(
                "distinct",
                "Hackaday",
                CHANNEL_NEWS,
                "Custom Split Keyboard Powered by ZMK and ESP32-S3",
                "distinct maker build",
                "https://hackaday.com/2026/12/split-zmk/",
                "2026-12-24T03:00:00Z",
                CATEGORY_MAKER,
                language="en",
                body_excerpt="Maker build log " * 40,
            ),
        ]
        self.assertGreaterEqual(title_similarity(items[0].title, items[1].title), 0.45)
        self.assertGreaterEqual(title_similarity(items[2].title, items[3].title), 0.45)

        deduped = deduplicate_items(items)
        self.assertEqual([it.external_id for it in deduped], ["en-rich", "jp-rich", "distinct"])

    def test_llm_deduplicate_candidates_cross_language_and_fallback(self) -> None:
        candidates = [
            RawItem(
                "en",
                "Google AI Blog",
                CHANNEL_NEWS,
                "Google announces Gemini Helium model",
                "Official EN post",
                "https://blog.google/gemini-helium",
                "2026-12-24T01:00:00Z",
                CATEGORY_AI_GOOGLE,
                language="en",
                body_excerpt="Official technical details about Gemini Helium. " * 20,
            ),
            RawItem(
                "jp",
                "JP Tech News",
                CHANNEL_NEWS,
                "米グーグルが新AIモデルを発表、推論性能を強化",
                "JP coverage of same event",
                "https://example.jp/news/gemini-helium",
                "2026-12-24T02:00:00Z",
                CATEGORY_AI_GOOGLE,
                language="ja",
                body_excerpt="新モデル発表の概要。" * 15,
            ),
            RawItem(
                "maker",
                "Hackaday",
                CHANNEL_NEWS,
                "Low-Power ESP32-S3 E-Paper News Reader Build",
                "Distinct DIY article",
                "https://hackaday.com/epaper",
                "2026-12-24T03:00:00Z",
                CATEGORY_MAKER,
                language="en",
                body_excerpt="Deep sleep power measurements on ESP32-S3. " * 20,
            ),
        ]

        # 1. Mock structured JSON response keeping indices [0, 2] (drops cross-language dupe 1)
        mock_client = MagicMock()
        mock_client.interactions.create.return_value = SimpleNamespace(
            output_text=json.dumps(
                {
                    "keep_indices": [0, 2, 99, 0],  # includes out-of-bounds & duplicate to verify sanitization
                    "merged_notes": ["Merged EN/JP Gemini Helium coverage"],
                }
            )
        )
        summarizer = GeminiSummarizer(model="gemini-4-hydrogen", client=mock_client)
        kept = deduplicate_candidates(candidates, summarizer=summarizer)
        self.assertEqual([it.external_id for it in kept], ["en", "maker"])

        prompt = mock_client.interactions.create.call_args.kwargs["input"]
        self.assertIn("cross-language duplicates", prompt)
        self.assertIn("Google announces Gemini Helium model", prompt)
        self.assertIn("米グーグルが新AIモデルを発表", prompt)

        # 2. Fallback gracefully on LLM error
        err_client = MagicMock()
        err_client.interactions.create.side_effect = RuntimeError("429 quota")
        err_summarizer = GeminiSummarizer(model="gemini-4-hydrogen", client=err_client)
        fallback_kept = deduplicate_candidates(candidates, summarizer=err_summarizer)
        self.assertEqual(len(fallback_kept), 3)

        # 3. Non-Gemini summarizer passes through unchanged
        self.assertEqual(len(deduplicate_candidates(candidates, summarizer=HeuristicSummarizer())), 3)

    def test_run_batch_drops_unfetchable_items_when_min_body_chars_enforced(self) -> None:
        client = FakeGCSClient()
        store = GCSStore(bucket_name="gate-bucket", client=client)

        class StaticSource:
            channel = CHANNEL_NEWS

            def fetch(self, topics=(), max_items=DEFAULT_MAX_ARTICLES):
                return [
                    RawItem("good", "Quanta", CHANNEL_NEWS, "Valid Physics Discovery", "s", "https://example.com/good", "2026-12-24T01:00:00Z", CATEGORY_PHYSICS, body_excerpt="Detailed science report. " * 25),
                    RawItem("bad", "Paywall", CHANNEL_NEWS, "Headline Only Paywalled Item", "s", "https://example.com/bad", "2026-12-24T02:00:00Z", CATEGORY_PHYSICS, body_excerpt=""),
                ]

        summary = run_batch(
            store=store,
            registry=SourceRegistry([StaticSource()]),  # type: ignore[list-item]
            summarizer=HeuristicSummarizer(),
            edition="2026-12-24-morning",
            max_articles=28,
            now_iso="2026-12-24T05:00:00Z",
            enrich_excerpts=True,
            summary_workers=1,
            min_body_chars=300,
        )
        self.assertEqual(summary["articles_count"], 1)
        self.assertEqual(summary["dropped_unfetchable"], 1)
        digest_doc = store.read_json("digest_latest.json")
        assert digest_doc is not None
        self.assertEqual(digest_doc.data["articles"][0]["title"], "Valid Physics Discovery")


if __name__ == "__main__":
    unittest.main()
