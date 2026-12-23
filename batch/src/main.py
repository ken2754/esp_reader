"""Stateless Cloud Run Jobs entrypoint for the e-paper news reader batch pipeline.

Usage (offline dry-run without live API keys or GCP credentials):
    python3 -m src.main --dry-run --fixture-dir ./tests/fixtures --output-dir /tmp/epaper-out

Usage (Cloud Run Jobs production):
    python3 -m src.main
"""

from __future__ import annotations

import argparse
import json
import logging
import os
import shutil
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Sequence

from src.drive_client import GoogleDriveStore, LocalDirectoryStore, StateStore
from src.fetcher import (
    CHANNEL_NEWS,
    DEFAULT_MVP_FEEDS,
    FeedConfig,
    LocalFeedFileSource,
    RSSAtomSource,
    SourceRegistry,
)
from src.summarizer import ArticleSummarizer, GeminiSummarizer, HeuristicSummarizer, build_digest_document
from src.topics import get_active_topic_slugs, index_articles_by_id, update_topics_watch

logger = logging.getLogger("epaper.batch")

DEVICE_STATE_FILE = "device_state.json"
TOPICS_WATCH_FILE = "topics_watch.json"
DIGEST_LATEST_FILE = "digest_latest.json"


def default_edition(now: datetime | None = None) -> str:
    """Generate a schema-compliant edition identifier (e.g. ``2026-12-23-morning``)."""
    dt = now or datetime.now(timezone.utc)
    slot = "morning" if dt.hour < 12 else "evening"
    return f"{dt.strftime('%Y-%m-%d')}-{slot}"


def load_feeds_from_env() -> list[FeedConfig]:
    """Load RSS/Atom feeds from ``NEWS_FEEDS_JSON`` env var, falling back to MVP defaults."""
    raw = os.environ.get("NEWS_FEEDS_JSON", "").strip()
    if not raw:
        return list(DEFAULT_MVP_FEEDS)
    parsed = json.loads(raw)
    feeds: list[FeedConfig] = []
    for entry in parsed:
        feeds.append(
            FeedConfig(
                source_name=str(entry["source_name"]),
                url=str(entry["url"]),
                channel=str(entry.get("channel", CHANNEL_NEWS)),
            )
        )
    return feeds


def run_batch(
    store: StateStore,
    registry: SourceRegistry,
    summarizer: ArticleSummarizer,
    edition: str | None = None,
    max_articles: int = 12,
    now_iso: str | None = None,
) -> dict[str, Any]:
    """Execute one stateless batch run against ``store``.

    Steps:
    1. Read ``device_state.json``, prior ``topics_watch.json``, and prior ``digest_latest.json``.
    2. Run the star-to-topic promotion/decay/immediate-unstar loop -> new ``topics_watch.json``.
    3. Fetch items from registered channel sources biased by active watch topics.
    4. Format items into structured, text-only logical blocks -> new ``digest_latest.json``.
    5. Write ``topics_watch.json`` and ``digest_latest.json`` with optimistic concurrency checks.
    """
    ts = now_iso or datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    target_edition = edition or default_edition()

    device_doc = store.read_json(DEVICE_STATE_FILE)
    prior_topics_doc = store.read_json(TOPICS_WATCH_FILE)
    prior_digest_doc = store.read_json(DIGEST_LATEST_FILE)

    article_index = index_articles_by_id(prior_digest_doc.data if prior_digest_doc else None)

    next_topics_watch = update_topics_watch(
        device_state=device_doc.data if device_doc else None,
        prior_topics_watch=prior_topics_doc.data if prior_topics_doc else None,
        article_index=article_index,
        now_iso=ts,
    )
    active_topics = get_active_topic_slugs(next_topics_watch)
    logger.info("Active watch topics (%d): %s", len(active_topics), active_topics)

    raw_items = registry.fetch_all(
        topics=active_topics,
        max_items_per_source=max_articles,
    )[:max_articles]

    articles = [
        summarizer.format_article(item=item, edition=target_edition, active_topics=active_topics)
        for item in raw_items
    ]

    next_digest_rev = (prior_digest_doc.revision + 1) if (prior_digest_doc and prior_digest_doc.revision) else 1
    next_digest = build_digest_document(
        edition=target_edition,
        revision=next_digest_rev,
        articles=articles,
        generated_at=ts,
    )

    written_topics = store.write_json(
        TOPICS_WATCH_FILE,
        next_topics_watch,
        expected_etag=prior_topics_doc.etag if prior_topics_doc else None,
        expected_revision=prior_topics_doc.revision if prior_topics_doc else None,
    )
    written_digest = store.write_json(
        DIGEST_LATEST_FILE,
        next_digest,
        expected_etag=prior_digest_doc.etag if prior_digest_doc else None,
        expected_revision=prior_digest_doc.revision if prior_digest_doc else None,
    )

    return {
        "edition": target_edition,
        "articles_count": len(articles),
        "active_topics": active_topics,
        "digest_revision": written_digest.revision,
        "topics_revision": written_topics.revision,
    }


def _seed_output_dir(fixture_dir: Path, output_dir: Path) -> None:
    """Copy initial JSON state fixtures into output_dir so fixtures stay immutable."""
    output_dir.mkdir(parents=True, exist_ok=True)
    for name in (DEVICE_STATE_FILE, TOPICS_WATCH_FILE, DIGEST_LATEST_FILE):
        src = fixture_dir / name
        dst = output_dir / name
        if src.exists() and not dst.exists():
            shutil.copy2(src, dst)


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Stateless nightly batch pipeline for the e-paper news reader MVP."
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Run fully offline using local fixtures and heuristic summarizer (no live API keys).",
    )
    parser.add_argument(
        "--fixture-dir",
        type=Path,
        default=Path(__file__).resolve().parent.parent / "tests" / "fixtures",
        help="Directory containing local RSS/Atom XML and JSON fixtures for --dry-run.",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=Path("/tmp/epaper-batch-dry-run"),
        help="Output directory for --dry-run JSON files.",
    )
    parser.add_argument(
        "--edition",
        type=str,
        default=None,
        help="Override edition string (e.g. 2026-12-23-morning).",
    )
    parser.add_argument(
        "--max-articles",
        type=int,
        default=int(os.environ.get("DIGEST_MAX_ARTICLES", "12")),
        help="Maximum articles to include in digest_latest.json.",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    logging.basicConfig(
        level=os.environ.get("LOG_LEVEL", "INFO"),
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )
    args = build_arg_parser().parse_args(argv)

    if args.dry_run:
        _seed_output_dir(args.fixture_dir, args.output_dir)
        store: StateStore = LocalDirectoryStore(args.output_dir)
        feed_files: list[tuple[str, Path, str]] = []
        rss_fixture = args.fixture_dir / "sample_rss.xml"
        atom_fixture = args.fixture_dir / "sample_atom.xml"
        if rss_fixture.exists():
            feed_files.append(("NHK News (fixture)", rss_fixture, CHANNEL_NEWS))
        if atom_fixture.exists():
            feed_files.append(("Dev Digest (fixture)", atom_fixture, CHANNEL_NEWS))
        registry = SourceRegistry([LocalFeedFileSource(feed_files)])
        summarizer: ArticleSummarizer = HeuristicSummarizer()
    else:
        store = GoogleDriveStore()
        registry = SourceRegistry([RSSAtomSource(load_feeds_from_env())])
        summarizer = GeminiSummarizer()

    summary = run_batch(
        store=store,
        registry=registry,
        summarizer=summarizer,
        edition=args.edition,
        max_articles=args.max_articles,
    )
    logger.info("Batch run complete: %s", json.dumps(summary, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
