"""Stateless Cloud Run Jobs entrypoint for the e-paper news reader v2 batch pipeline.

Usage (offline dry-run without live API keys or GCP credentials):
    python3 -m src.main --dry-run --fixture-dir ./tests/fixtures --output-dir /tmp/epaper-out

Usage (Cloud Run Jobs production):
    GCS_BUCKET_NAME=... GEMINI_API_KEY=... python3 -m src.main
"""

from __future__ import annotations

import argparse
import json
import logging
import os
import shutil
import sys
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Sequence

from src.fetcher import (
    CATEGORY_AI_GOOGLE,
    CATEGORY_MAKER,
    CATEGORY_PHYSICS,
    CATEGORY_YOKOHAMA,
    CHANNEL_NEWS,
    DEFAULT_GOOGLE_NEWS_QUERIES,
    GoogleNewsQuery,
    GoogleNewsRSSSource,
    LocalFeedFileSource,
    LocalFeedSpec,
    SourceRegistry,
    select_balanced_items,
)
from src.gcs_store import GCSStore, LocalDirectoryStore, StateStore
from src.summarizer import (
    ArticleSummarizer,
    GeminiSummarizer,
    HeuristicSummarizer,
    build_digest_document,
)
from src.topics import get_active_topic_slugs, index_articles_by_id, update_topics_watch

logger = logging.getLogger("epaper.batch")

DEVICE_STATE_FILE = "device_state.json"
TOPICS_WATCH_FILE = "topics_watch.json"
DIGEST_LATEST_FILE = "digest_latest.json"
DEFAULT_MAX_ARTICLES = 14


def default_edition(now: datetime | None = None) -> str:
    """Generate a schema-compliant edition identifier (e.g. ``2026-12-23-morning``)."""
    dt = now or datetime.now(timezone.utc)
    slot = "morning" if dt.hour < 12 else "evening"
    return f"{dt.strftime('%Y-%m-%d')}-{slot}"


def load_queries_from_env() -> list[GoogleNewsQuery]:
    """Load Google News RSS queries from ``GOOGLE_NEWS_QUERIES_JSON`` or v2 defaults."""
    raw = os.environ.get("GOOGLE_NEWS_QUERIES_JSON", "").strip()
    if not raw:
        return list(DEFAULT_GOOGLE_NEWS_QUERIES)
    parsed = json.loads(raw)
    queries: list[GoogleNewsQuery] = []
    for entry in parsed:
        queries.append(
            GoogleNewsQuery(
                category=str(entry["category"]),
                query=str(entry["query"]),
                lang=str(entry.get("lang", "ja")),
                label=str(entry.get("label", "")),
                max_items=int(entry.get("max_items", 6)),
            )
        )
    return queries


def run_batch(
    store: StateStore,
    registry: SourceRegistry,
    summarizer: ArticleSummarizer,
    edition: str | None = None,
    max_articles: int = DEFAULT_MAX_ARTICLES,
    now_iso: str | None = None,
) -> dict[str, Any]:
    """Execute one stateless batch run against ``store``.

    Steps:
    1. Read ``device_state.json``, prior ``topics_watch.json``, and prior ``digest_latest.json``
       from GCS (missing objects on first run are handled cleanly).
    2. Run the star-to-topic promotion/decay/immediate-unstar loop -> new ``topics_watch.json``.
    3. Fetch cross-media Google News RSS items across core categories + dynamic ``watch`` queries.
    4. Translate and format all items (EN + JP) into natural Japanese text-only blocks.
    5. Write ``topics_watch.json`` and ``digest_latest.json`` with ``if_generation_match`` concurrency.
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

    fetched_items = registry.fetch_all(
        topics=active_topics,
        max_items_per_source=max_articles,
    )
    raw_items = select_balanced_items(fetched_items, max_items=max_articles)

    fallback = HeuristicSummarizer()
    articles: list[dict[str, Any]] = []
    for item in raw_items:
        try:
            block = summarizer.format_article(
                item=item,
                edition=target_edition,
                active_topics=active_topics,
            )
        except Exception as exc:  # noqa: BLE001 - isolate single-article LLM failures
            logger.warning(
                "Summarizer failed for %s (%s); falling back to heuristic: %s",
                item.url,
                item.category,
                exc,
            )
            block = fallback.format_article(
                item=item,
                edition=target_edition,
                active_topics=active_topics,
            )
        articles.append(block)

    next_digest_rev = (
        (prior_digest_doc.revision + 1)
        if (prior_digest_doc and prior_digest_doc.revision)
        else 1
    )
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
        expected_generation=prior_topics_doc.generation if prior_topics_doc else None,
    )
    written_digest = store.write_json(
        DIGEST_LATEST_FILE,
        next_digest,
        expected_etag=prior_digest_doc.etag if prior_digest_doc else None,
        expected_revision=prior_digest_doc.revision if prior_digest_doc else None,
        expected_generation=prior_digest_doc.generation if prior_digest_doc else None,
    )

    category_counts = dict(Counter(a["category"] for a in articles))
    return {
        "edition": target_edition,
        "articles_count": len(articles),
        "categories": category_counts,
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
        description="Stateless nightly batch pipeline for the e-paper news reader (v2)."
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
        default=int(os.environ.get("DIGEST_MAX_ARTICLES", str(DEFAULT_MAX_ARTICLES))),
        help="Maximum articles to include in digest_latest.json (default: 14).",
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
        feed_specs: list[LocalFeedSpec] = []
        gnews_fixture = args.fixture_dir / "sample_google_news_rss.xml"
        rss_fixture = args.fixture_dir / "sample_rss.xml"
        atom_fixture = args.fixture_dir / "sample_atom.xml"
        if gnews_fixture.exists():
            feed_specs.append(
                LocalFeedSpec(
                    source_name="Google News (fixture)",
                    path=gnews_fixture,
                    channel=CHANNEL_NEWS,
                    category=CATEGORY_PHYSICS,
                    language="en",
                )
            )
        if rss_fixture.exists():
            feed_specs.append(
                LocalFeedSpec(
                    source_name="NHK News (fixture)",
                    path=rss_fixture,
                    channel=CHANNEL_NEWS,
                    category=CATEGORY_YOKOHAMA,
                    language="ja",
                )
            )
        if atom_fixture.exists():
            feed_specs.append(
                LocalFeedSpec(
                    source_name="Dev Digest (fixture)",
                    path=atom_fixture,
                    channel=CHANNEL_NEWS,
                    category=CATEGORY_MAKER,
                    language="en",
                )
            )
        if not feed_specs:
            logger.warning("No fixture XML files found in %s", args.fixture_dir)
        registry = SourceRegistry([LocalFeedFileSource(feed_specs)])
        summarizer: ArticleSummarizer = HeuristicSummarizer()
    else:
        store = GCSStore()
        registry = SourceRegistry([GoogleNewsRSSSource(load_queries_from_env())])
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
