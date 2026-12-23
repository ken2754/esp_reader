"""Pluggable source & channel fetcher for the e-paper news reader batch job.

MVP implements RSS 2.0 and Atom feeds under the ``news`` channel using only
the Python standard library (``urllib.request`` + ``xml.etree.ElementTree``)
so the container stays minimal and auditable.

Future channels (``dev_changelog``, ``longform``, ``field_notes``) can be added
by implementing :class:`ChannelSource` and registering them in
:class:`SourceRegistry`.
"""

from __future__ import annotations

import hashlib
import html
import logging
import re
import urllib.request
import xml.etree.ElementTree as ET
from abc import ABC, abstractmethod
from dataclasses import dataclass, field
from datetime import datetime, timezone
from email.utils import parsedate_to_datetime
from pathlib import Path
from typing import Iterable, Sequence

logger = logging.getLogger(__name__)

# Supported channels in the digest contract (extensible).
CHANNEL_NEWS = "news"
CHANNEL_DEV_CHANGELOG = "dev_changelog"
CHANNEL_LONGFORM = "longform"
CHANNEL_FIELD_NOTES = "field_notes"

_TAG_RE = re.compile(r"<[^>]+>")
_WS_RE = re.compile(r"\s+")
_ATOM_NS = "{http://www.w3.org/2005/Atom}"


@dataclass(frozen=True)
class RawItem:
    """Normalized raw item emitted by any channel source prior to LLM formatting."""

    external_id: str
    source: str
    channel: str
    title: str
    summary: str
    url: str
    published_at: str
    raw_tags: tuple[str, ...] = field(default_factory=tuple)

    def stable_id(self, edition: str) -> str:
        """Return a deterministic, C-friendly ASCII article ID."""
        digest = hashlib.sha256(
            f"{self.channel}:{self.source}:{self.url or self.external_id}".encode("utf-8")
        ).hexdigest()[:10]
        return f"{edition}-{self.channel}-{digest}"


def _clean_html(text: str) -> str:
    """Strip HTML tags and collapse whitespace into clean plain text."""
    if not text:
        return ""
    unescaped = html.unescape(text)
    stripped = _TAG_RE.sub(" ", unescaped)
    return _WS_RE.sub(" ", stripped).strip()


def _parse_iso_or_rfc2822(value: str | None) -> str:
    """Normalize feed timestamps to UTC ISO-8601 (RFC 3339)."""
    if not value:
        return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    raw = value.strip()
    try:
        dt = datetime.fromisoformat(raw.replace("Z", "+00:00"))
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return dt.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    except ValueError:
        pass
    try:
        dt = parsedate_to_datetime(raw)
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return dt.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    except (TypeError, ValueError):
        return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def parse_feed_xml(
    xml_bytes: bytes,
    source_name: str,
    channel: str = CHANNEL_NEWS,
    max_items: int = 10,
) -> list[RawItem]:
    """Parse RSS 2.0 or Atom XML bytes into a list of :class:`RawItem` objects."""
    root = ET.fromstring(xml_bytes)
    items: list[RawItem] = []

    # RSS 2.0: <rss><channel><item>...
    rss_channel = root.find("channel")
    if rss_channel is not None:
        for elem in rss_channel.findall("item")[:max_items]:
            title = _clean_html(elem.findtext("title") or "")
            link = (elem.findtext("link") or "").strip()
            guid = (elem.findtext("guid") or link or title).strip()
            desc = _clean_html(elem.findtext("description") or "")
            pub = _parse_iso_or_rfc2822(elem.findtext("pubDate"))
            cats = tuple(
                _clean_html(c.text or "")
                for c in elem.findall("category")
                if (c.text or "").strip()
            )
            if not title or not link:
                continue
            items.append(
                RawItem(
                    external_id=guid,
                    source=source_name,
                    channel=channel,
                    title=title,
                    summary=desc,
                    url=link,
                    published_at=pub,
                    raw_tags=cats,
                )
            )
        return items

    # Atom 1.0: <feed xmlns="http://www.w3.org/2005/Atom"><entry>...
    entries = root.findall(f"{_ATOM_NS}entry") or root.findall("entry")
    for entry in entries[:max_items]:
        title_el = entry.find(f"{_ATOM_NS}title")
        if title_el is None:
            title_el = entry.find("title")
        title = _clean_html(title_el.text if title_el is not None and title_el.text else "")

        link = ""
        for link_el in list(entry.findall(f"{_ATOM_NS}link")) + list(entry.findall("link")):
            rel = link_el.attrib.get("rel", "alternate")
            href = link_el.attrib.get("href", "").strip()
            if href and rel in ("alternate", ""):
                link = href
                break
            if href and not link:
                link = href

        id_el = entry.find(f"{_ATOM_NS}id")
        if id_el is None:
            id_el = entry.find("id")
        ext_id = (id_el.text.strip() if id_el is not None and id_el.text else "") or link or title

        summary_el = entry.find(f"{_ATOM_NS}summary")
        if summary_el is None:
            summary_el = entry.find("summary")
        if summary_el is None:
            summary_el = entry.find(f"{_ATOM_NS}content")
        if summary_el is None:
            summary_el = entry.find("content")
        summary = _clean_html(
            summary_el.text if summary_el is not None and summary_el.text else ""
        )

        pub_el = entry.find(f"{_ATOM_NS}updated")
        if pub_el is None:
            pub_el = entry.find("updated")
        if pub_el is None:
            pub_el = entry.find(f"{_ATOM_NS}published")
        if pub_el is None:
            pub_el = entry.find("published")
        pub = _parse_iso_or_rfc2822(pub_el.text if pub_el is not None else None)

        cats_list: list[str] = []
        for c in list(entry.findall(f"{_ATOM_NS}category")) + list(entry.findall("category")):
            term = (c.attrib.get("term") or c.attrib.get("label") or "").strip()
            if term:
                cats_list.append(term)

        if not title or not link:
            continue
        items.append(
            RawItem(
                external_id=ext_id,
                source=source_name,
                channel=channel,
                title=title,
                summary=summary,
                url=link,
                published_at=pub,
                raw_tags=tuple(cats_list),
            )
        )
    return items


class ChannelSource(ABC):
    """Abstract interface for a pluggable content channel/source.

    To add future channels (``dev_changelog``, ``longform``, ``field_notes``),
    subclass :class:`ChannelSource`, set ``channel``, and register an instance
    in :class:`SourceRegistry`.
    """

    channel: str

    @abstractmethod
    def fetch(self, topics: Sequence[str] = (), max_items: int = 10) -> list[RawItem]:
        """Fetch raw items, optionally biased by active watch topics."""


@dataclass(frozen=True)
class FeedConfig:
    """Configuration for a single RSS/Atom feed."""

    source_name: str
    url: str
    channel: str = CHANNEL_NEWS


class RSSAtomSource(ChannelSource):
    """News MVP RSS 2.0 / Atom fetcher using Python stdlib HTTP + XML."""

    def __init__(
        self,
        feeds: Sequence[FeedConfig],
        channel: str = CHANNEL_NEWS,
        timeout_seconds: float = 15.0,
        user_agent: str = "epaper-news-reader-batch/0.1",
    ) -> None:
        self.feeds = list(feeds)
        self.channel = channel
        self.timeout_seconds = timeout_seconds
        self.user_agent = user_agent

    def _download(self, url: str) -> bytes:
        req = urllib.request.Request(url, headers={"User-Agent": self.user_agent})
        with urllib.request.urlopen(req, timeout=self.timeout_seconds) as resp:
            return resp.read()

    def fetch(self, topics: Sequence[str] = (), max_items: int = 10) -> list[RawItem]:
        collected: list[RawItem] = []
        per_feed = max(1, max_items)
        for feed in self.feeds:
            try:
                xml_bytes = self._download(feed.url)
                parsed = parse_feed_xml(
                    xml_bytes=xml_bytes,
                    source_name=feed.source_name,
                    channel=feed.channel or self.channel,
                    max_items=per_feed,
                )
                collected.extend(parsed)
            except Exception as exc:  # noqa: BLE001 - isolate per-feed failures
                logger.warning("Failed to fetch feed %s (%s): %s", feed.source_name, feed.url, exc)

        if topics:
            collected = prioritize_by_topics(collected, topics)
        return collected[:max_items]


class LocalFeedFileSource(ChannelSource):
    """Offline fixture source that parses local RSS/Atom XML files (for --dry-run/tests)."""

    def __init__(
        self,
        files: Sequence[tuple[str, Path, str]],
        channel: str = CHANNEL_NEWS,
    ) -> None:
        self.files = list(files)
        self.channel = channel

    def fetch(self, topics: Sequence[str] = (), max_items: int = 10) -> list[RawItem]:
        collected: list[RawItem] = []
        for source_name, path, item_channel in self.files:
            xml_bytes = path.read_bytes()
            collected.extend(
                parse_feed_xml(
                    xml_bytes=xml_bytes,
                    source_name=source_name,
                    channel=item_channel or self.channel,
                    max_items=max_items,
                )
            )
        if topics:
            collected = prioritize_by_topics(collected, topics)
        return collected[:max_items]


def prioritize_by_topics(items: Sequence[RawItem], topics: Sequence[str]) -> list[RawItem]:
    """Stable-sort items so those matching active watch topics appear first."""
    normalized_topics = [t.strip().lower() for t in topics if t.strip()]
    if not normalized_topics:
        return list(items)

    def _score(item: RawItem) -> int:
        haystack = " ".join([item.title, item.summary, " ".join(item.raw_tags)]).lower()
        return sum(1 for topic in normalized_topics if topic in haystack)

    return sorted(items, key=_score, reverse=True)


class SourceRegistry:
    """Registry that aggregates multiple pluggable :class:`ChannelSource` instances."""

    def __init__(self, sources: Iterable[ChannelSource] = ()) -> None:
        self._sources: list[ChannelSource] = list(sources)

    def register(self, source: ChannelSource) -> None:
        self._sources.append(source)

    def fetch_all(
        self,
        topics: Sequence[str] = (),
        max_items_per_source: int = 10,
        deduplicate: bool = True,
    ) -> list[RawItem]:
        results: list[RawItem] = []
        seen_urls: set[str] = set()
        for src in self._sources:
            for item in src.fetch(topics=topics, max_items=max_items_per_source):
                key = item.url or item.external_id
                if deduplicate and key in seen_urls:
                    continue
                seen_urls.add(key)
                results.append(item)
        return results


# Default MVP feed list (can be overridden via NEWS_FEEDS_JSON env var).
# TODO: Replace or customize with user-curated RSS/Atom URLs before production deploy.
DEFAULT_MVP_FEEDS: tuple[FeedConfig, ...] = (
    FeedConfig(source_name="NHK News", url="https://www3.nhk.or.jp/rss/news/cat0.xml", channel=CHANNEL_NEWS),
    FeedConfig(source_name="Hacker News", url="https://hnrss.org/frontpage", channel=CHANNEL_NEWS),
)
