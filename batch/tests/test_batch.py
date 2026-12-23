"""Unit tests for the stateless Cloud Run Jobs batch pipeline."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import MagicMock

BATCH_ROOT = Path(__file__).resolve().parent.parent
REPO_ROOT = BATCH_ROOT.parent
SCHEMAS_DIR = REPO_ROOT / "schemas"
FIXTURES_DIR = Path(__file__).resolve().parent / "fixtures"

if str(BATCH_ROOT) not in sys.path:
    sys.path.insert(0, str(BATCH_ROOT))

from src.drive_client import GoogleDriveStore, LocalDirectoryStore, StorageConflictError  # noqa: E402
from src.fetcher import (  # noqa: E402
    CHANNEL_NEWS,
    LocalFeedFileSource,
    RawItem,
    SourceRegistry,
    parse_feed_xml,
    prioritize_by_topics,
)
from src.main import main as cli_main  # noqa: E402
from src.summarizer import GeminiSummarizer, HeuristicSummarizer, build_digest_document  # noqa: E402
from src.topics import TopicLoopConfig, get_active_topic_slugs, index_articles_by_id, update_topics_watch  # noqa: E402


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


class TestFetcher(unittest.TestCase):
    def test_parse_rss_and_atom_fixtures(self) -> None:
        rss_items = parse_feed_xml(
            (FIXTURES_DIR / "sample_rss.xml").read_bytes(),
            source_name="NHK News",
            channel=CHANNEL_NEWS,
        )
        self.assertEqual(len(rss_items), 2)
        self.assertIn("電子ペーパー", rss_items[0].title)
        self.assertNotIn("<p>", rss_items[0].summary)
        self.assertEqual(rss_items[0].raw_tags, ("epaper", "embedded"))

        atom_items = parse_feed_xml(
            (FIXTURES_DIR / "sample_atom.xml").read_bytes(),
            source_name="Dev Digest",
            channel=CHANNEL_NEWS,
        )
        self.assertEqual(len(atom_items), 2)
        self.assertIn("ESP-IDF 5.4", atom_items[0].title)
        self.assertEqual(atom_items[0].raw_tags, ("esp32", "embedded"))

    def test_topic_prioritization_and_registry_dedup(self) -> None:
        src = LocalFeedFileSource(
            [
                ("NHK", FIXTURES_DIR / "sample_rss.xml", CHANNEL_NEWS),
                ("NHK-dup", FIXTURES_DIR / "sample_rss.xml", CHANNEL_NEWS),
            ]
        )
        reg = SourceRegistry([src])
        items = reg.fetch_all(topics=["mobility"], max_items_per_source=10, deduplicate=True)
        self.assertEqual(len(items), 2)
        self.assertIn("自動運転バス", items[0].title)


class TestSummarizer(unittest.TestCase):
    def _sample_item(self) -> RawItem:
        return RawItem(
            external_id="id-1",
            source="NHK News",
            channel=CHANNEL_NEWS,
            title="省電力電子ペーパーの新技術",
            summary="第1文です。第2文です。第3文です。",
            url="https://example.com/news/epaper-1",
            published_at="2026-12-23T01:00:00Z",
            raw_tags=("E-Paper", "Embedded/IoT"),
        )

    def test_gemini_summarizer_uses_interactions_structured_output(self) -> None:
        mock_client = MagicMock()
        mock_client.interactions.create.return_value = SimpleNamespace(
            output_text=json.dumps(
                {
                    "title": "省電力電子ペーパーの新技術",
                    "lead": "1bpp特化の省電力制御回路が発表されました。",
                    "paragraphs": [
                        "国内の研究グループが新型制御回路を発表しました。",
                        "部分書き換え時の消費電力を40%削減しています。",
                    ],
                    "tags": ["epaper", "esp32"],
                },
                ensure_ascii=False,
            )
        )
        summarizer = GeminiSummarizer(model="gemini-4-hydrogen", client=mock_client)
        article = summarizer.format_article(self._sample_item(), edition="2026-12-23-morning")

        call_kwargs = mock_client.interactions.create.call_args.kwargs
        self.assertEqual(call_kwargs["model"], "gemini-4-hydrogen")
        self.assertEqual(call_kwargs["response_format"]["mime_type"], "application/json")
        self.assertIn("schema", call_kwargs["response_format"])

        digest = build_digest_document("2026-12-23-morning", revision=1, articles=[article])
        _validate_against_schema("digest_latest.schema.json", digest)

    def test_heuristic_summarizer_conforms_to_digest_schema(self) -> None:
        summarizer = HeuristicSummarizer()
        article = summarizer.format_article(
            self._sample_item(),
            edition="2026-12-23-morning",
            active_topics=["epaper"],
        )
        digest = build_digest_document("2026-12-23-morning", revision=1, articles=[article])
        _validate_against_schema("digest_latest.schema.json", digest)


class TestTopicsLoop(unittest.TestCase):
    def _article_index(self) -> dict[str, dict]:
        return {
            "art_0001": {"id": "art_0001", "tags": ["epaper", "esp32"]},
            "art_0002": {"id": "art_0002", "tags": ["epaper", "rust"]},
            "art_0003": {"id": "art_0003", "tags": ["cloud_run", "python", "ai", "linux"]},
            "art_0004": {"id": "art_0004", "tags": ["battery", "solar"]},
        }

    def test_star_promotion_and_schema_validity(self) -> None:
        device_state = {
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
        watch = update_topics_watch(
            device_state=device_state,
            prior_topics_watch=None,
            article_index=self._article_index(),
            now_iso="2026-12-23T04:30:00Z",
        )
        _validate_against_schema("topics_watch.schema.json", watch)
        active = get_active_topic_slugs(watch)
        self.assertEqual(set(active), {"epaper", "esp32"})
        self.assertEqual(watch["revision"], 1)
        self.assertEqual(watch["last_device_revision"], 1)

    def test_immediate_unstar_removes_topic_and_zeroes_weight(self) -> None:
        # Run 1: star art_0001 -> promotes epaper & esp32
        state1 = {"device_revision": 1, "starred_ids": ["art_0001"]}
        watch1 = update_topics_watch(
            device_state=state1,
            prior_topics_watch=None,
            article_index=self._article_index(),
            now_iso="2026-12-23T04:30:00Z",
        )

        # Run 2: unstar art_0001 -> both epaper & esp32 must immediately stop boosting
        state2 = {"device_revision": 2, "starred_ids": []}
        watch2 = update_topics_watch(
            device_state=state2,
            prior_topics_watch=watch1,
            article_index=self._article_index(),
            now_iso="2026-12-24T04:30:00Z",
        )
        _validate_against_schema("topics_watch.schema.json", watch2)
        self.assertEqual(get_active_topic_slugs(watch2), [])
        for topic in watch2["topics"]:
            self.assertEqual(topic["status"], "removed")
            self.assertEqual(topic["weight"], 0.0)
            self.assertEqual(topic["source_article_ids"], [])
            self.assertEqual(topic["removed_at"], "2026-12-24T04:30:00Z")

    def test_partial_unstar_keeps_remaining_star_without_boosting(self) -> None:
        # Star both art_0001 and art_0002 (both tagged epaper)
        state1 = {"device_revision": 1, "starred_ids": ["art_0001", "art_0002"]}
        watch1 = update_topics_watch(
            device_state=state1,
            prior_topics_watch=None,
            article_index=self._article_index(),
            now_iso="2026-12-23T04:30:00Z",
        )
        epaper_before = next(t for t in watch1["topics"] if t["topic"] == "epaper")
        self.assertEqual(set(epaper_before["source_article_ids"]), {"art_0001", "art_0002"})

        # Unstar art_0001 only -> esp32 removed immediately, epaper stays active with lower weight
        state2 = {"device_revision": 2, "starred_ids": ["art_0002"]}
        watch2 = update_topics_watch(
            device_state=state2,
            prior_topics_watch=watch1,
            article_index=self._article_index(),
            now_iso="2026-12-24T04:30:00Z",
        )
        _validate_against_schema("topics_watch.schema.json", watch2)
        by_slug = {t["topic"]: t for t in watch2["topics"]}
        self.assertEqual(by_slug["esp32"]["status"], "removed")
        self.assertEqual(by_slug["esp32"]["weight"], 0.0)
        self.assertEqual(by_slug["epaper"]["source_article_ids"], ["art_0002"])
        self.assertLess(by_slug["epaper"]["weight"], epaper_before["weight"])

    def test_bounded_expansion_caps_max_new_and_max_active(self) -> None:
        cfg = TopicLoopConfig(max_active_topics=2, max_new_per_run=2)
        # art_0003 has 4 tags, but max_new_per_run=2 and max_active_topics=2
        state1 = {"device_revision": 1, "starred_ids": ["art_0003"]}
        watch1 = update_topics_watch(
            device_state=state1,
            prior_topics_watch=None,
            article_index=self._article_index(),
            config=cfg,
            now_iso="2026-12-23T04:30:00Z",
        )
        _validate_against_schema("topics_watch.schema.json", watch1)
        active1 = [t for t in watch1["topics"] if t["status"] == "active"]
        self.assertEqual(len(active1), 2)

        # Next run adds art_0004 (2 more tags) -> active count must NEVER exceed max_active_topics=2
        state2 = {"device_revision": 2, "starred_ids": ["art_0003", "art_0004"]}
        watch2 = update_topics_watch(
            device_state=state2,
            prior_topics_watch=watch1,
            article_index=self._article_index(),
            config=cfg,
            now_iso="2026-12-24T04:30:00Z",
        )
        _validate_against_schema("topics_watch.schema.json", watch2)
        active2 = [t for t in watch2["topics"] if t["status"] == "active"]
        self.assertLessEqual(len(active2), 2)

    def test_stale_topic_decays_to_decayed(self) -> None:
        cfg = TopicLoopConfig(
            initial_weight=0.40,
            decay_factor=0.40,
            min_active_weight=0.20,
        )
        state = {"device_revision": 1, "starred_ids": ["art_0001"]}
        watch1 = update_topics_watch(
            device_state=state,
            prior_topics_watch=None,
            article_index=self._article_index(),
            config=cfg,
            now_iso="2026-12-23T04:30:00Z",
        )
        # Run 2 with no new stars: 0.40 * 0.40 = 0.16 < 0.20 -> decayed
        watch2 = update_topics_watch(
            device_state=state,
            prior_topics_watch=watch1,
            article_index=self._article_index(),
            config=cfg,
            now_iso="2026-12-24T04:30:00Z",
        )
        _validate_against_schema("topics_watch.schema.json", watch2)
        for t in watch2["topics"]:
            self.assertEqual(t["status"], "decayed")
            self.assertIsNone(t["removed_at"])


class TestStorageConflicts(unittest.TestCase):
    def test_local_store_etag_and_revision_conflicts(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            store = LocalDirectoryStore(tmpdir)
            doc1 = store.write_json("topics_watch.json", {"revision": 1, "v": "a"})
            self.assertEqual(doc1.revision, 1)

            # Wrong ETag must raise StorageConflictError
            with self.assertRaises(StorageConflictError):
                store.write_json(
                    "topics_watch.json",
                    {"revision": 2, "v": "b"},
                    expected_etag="stale-etag",
                    expected_revision=1,
                )

            # Wrong expected_revision must raise StorageConflictError
            with self.assertRaises(StorageConflictError):
                store.write_json(
                    "topics_watch.json",
                    {"revision": 2, "v": "b"},
                    expected_etag=doc1.etag,
                    expected_revision=99,
                )

            # Non-monotonic revision (new <= current) must raise StorageConflictError
            with self.assertRaises(StorageConflictError):
                store.write_json(
                    "topics_watch.json",
                    {"revision": 1, "v": "b"},
                    expected_etag=doc1.etag,
                    expected_revision=1,
                )

            # Matching ETag + incremented revision succeeds
            doc2 = store.write_json(
                "topics_watch.json",
                {"revision": 2, "v": "b"},
                expected_etag=doc1.etag,
                expected_revision=1,
            )
            self.assertEqual(doc2.revision, 2)
            self.assertNotEqual(doc1.etag, doc2.etag)

    def test_google_drive_store_conflict_detection_with_mock_service(self) -> None:
        fake_service = MagicMock()
        fake_service.files().list().execute.return_value = {
            "files": [{"id": "file-123", "name": "topics_watch.json", "version": "7"}]
        }
        fake_service.files().get_media().execute.return_value = json.dumps(
            {"revision": 5}
        ).encode("utf-8")

        store = GoogleDriveStore(folder_id="folder-abc", service=fake_service)
        doc = store.read_json("topics_watch.json")
        self.assertIsNotNone(doc)
        assert doc is not None
        self.assertEqual(doc.etag, "7")
        self.assertEqual(doc.revision, 5)

        # Simulate stale ETag on write (without requiring googleapiclient installed)
        with unittest.mock.patch.dict(
            sys.modules,
            {"googleapiclient": MagicMock(), "googleapiclient.http": MagicMock()},
        ):
            with self.assertRaises(StorageConflictError):
                store.write_json(
                    "topics_watch.json",
                    {"revision": 6},
                    expected_etag="6",
                    expected_revision=5,
                )


class TestDryRunEndToEnd(unittest.TestCase):
    def test_cli_dry_run_produces_schema_valid_outputs(self) -> None:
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
                    "10",
                ]
            )
            self.assertEqual(rc, 0)

            digest = json.loads((out_dir / "digest_latest.json").read_text(encoding="utf-8"))
            topics = json.loads((out_dir / "topics_watch.json").read_text(encoding="utf-8"))

            _validate_against_schema("digest_latest.schema.json", digest)
            _validate_against_schema("topics_watch.schema.json", topics)

            # Verify fixture state transition:
            # art_prev_old_02 was unstarred -> legacy_topic must be removed with weight 0.0
            by_slug = {t["topic"]: t for t in topics["topics"]}
            self.assertEqual(by_slug["legacy_topic"]["status"], "removed")
            self.assertEqual(by_slug["legacy_topic"]["weight"], 0.0)
            self.assertEqual(by_slug["legacy_topic"]["source_article_ids"], [])
            # art_prev_epaper_01 was starred -> epaper & esp32 must be active
            self.assertEqual(by_slug["epaper"]["status"], "active")
            self.assertEqual(by_slug["esp32"]["status"], "active")
            # Digest revision incremented from fixture revision 3 -> 4
            self.assertEqual(digest["revision"], 4)
            self.assertGreaterEqual(len(digest["articles"]), 4)


if __name__ == "__main__":
    unittest.main()
