"""Cross-media Google News RSS search fetcher for the e-paper news reader batch job.

Fetches articles across 4 core categories plus dynamic ``watch`` queries derived
from ``topics_watch.json`` active topics using Google News RSS search endpoints
(Japanese and English) with Python stdlib HTTP + XML parsing only.

Core categories:
- ``physics``: theoretical / quantum / particle physics & theory of everything (EN + JP)
- ``maker``: ZMK keyboard & ESP32 DIY hardware community (EN + JP)
- ``yokohama``: Yokohama sightseeing & local events (JP)
- ``ai_google``: Google Gemini & Antigravity news (EN + JP)
- ``watch``: dynamic Google News queries for active user-starred topics
"""

from __future__ import annotations

import concurrent.futures
import hashlib
import html
import json
import logging
import os
import re
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
from abc import ABC, abstractmethod
from dataclasses import dataclass, field, replace
from datetime import datetime, timezone
from email.utils import parsedate_to_datetime
from html.parser import HTMLParser
from pathlib import Path
from typing import Callable, Iterable, Sequence

logger = logging.getLogger(__name__)

# Supported channels in the digest contract (extensible).
CHANNEL_NEWS = "news"
CHANNEL_DEV_CHANGELOG = "dev_changelog"
CHANNEL_LONGFORM = "longform"
CHANNEL_FIELD_NOTES = "field_notes"

# Supported categories in Design Doc v2 digest contract.
CATEGORY_PHYSICS = "physics"
CATEGORY_MAKER = "maker"
CATEGORY_YOKOHAMA = "yokohama"
CATEGORY_AI_GOOGLE = "ai_google"
CATEGORY_WATCH = "watch"

CORE_CATEGORIES: tuple[str, ...] = (
    CATEGORY_PHYSICS,
    CATEGORY_MAKER,
    CATEGORY_YOKOHAMA,
    CATEGORY_AI_GOOGLE,
)
ALL_CATEGORIES: tuple[str, ...] = (
    CATEGORY_PHYSICS,
    CATEGORY_MAKER,
    CATEGORY_YOKOHAMA,
    CATEGORY_AI_GOOGLE,
    CATEGORY_WATCH,
)
VALID_CATEGORIES: frozenset[str] = frozenset(ALL_CATEGORIES)

# Target balanced daily volume for ~1-hour one-way commute reading (28 articles/day).
DEFAULT_MAX_ARTICLES = 28
DEFAULT_CATEGORY_QUOTAS: dict[str, int] = {
    CATEGORY_PHYSICS: 8,
    CATEGORY_MAKER: 8,
    CATEGORY_YOKOHAMA: 6,
    CATEGORY_AI_GOOGLE: 6,
}

# Article excerpt extraction & strict body-text gate defaults.
DEFAULT_EXCERPT_TIMEOUT_SECONDS = 7.0
DEFAULT_EXCERPT_MAX_CHARS = 6000
DEFAULT_EXCERPT_MAX_BYTES = 512 * 1024
DEFAULT_MIN_BODY_EXCERPT_CHARS = 300
MIN_BODY_EXCERPT_CHARS = DEFAULT_MIN_BODY_EXCERPT_CHARS
DEFAULT_TITLE_SIM_THRESHOLD = 0.55
DEFAULT_BROWSER_USER_AGENT = (
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/125.0.0.0 Safari/537.36"
)

_TAG_RE = re.compile(r"<[^>]+>")
_WS_RE = re.compile(r"\s+")
_TITLE_DEDUP_RE = re.compile(r"[\s\-_|:：・,、。.\"'「」『』()（）\[\]【】!?！？/／]+")
_ASCII_TOKEN_RE = re.compile(r"[a-z0-9]{2,}")
_CHARSET_RE = re.compile(r"charset=([a-zA-Z0-9_\-]+)", re.IGNORECASE)
_GNEWS_SG_RE = re.compile(r'data-n-a-sg="([^"]+)"')
_GNEWS_TS_RE = re.compile(r'data-n-a-ts="([^"]+)"')
_ATOM_NS = "{http://www.w3.org/2005/Atom}"

GOOGLE_NEWS_RSS_BASE = "https://news.google.com/rss/search"
GOOGLE_NEWS_BATCHEXECUTE_URL = "https://news.google.com/_/DotsSplashUi/data/batchexecute"
_TRACKING_QUERY_KEYS = frozenset(
    {"oc", "utm_source", "utm_medium", "utm_campaign", "utm_term", "utm_content", "ref", "fbclid", "gclid"}
)


def get_min_body_chars(default: int = DEFAULT_MIN_BODY_EXCERPT_CHARS) -> int:
    """Read minimum body excerpt length from ``DIGEST_MIN_BODY_CHARS`` env var."""
    raw = os.environ.get("DIGEST_MIN_BODY_CHARS", "").strip()
    if not raw:
        return default
    try:
        return max(0, int(raw))
    except ValueError:
        return default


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
    category: str = CATEGORY_PHYSICS
    raw_tags: tuple[str, ...] = field(default_factory=tuple)
    language: str = "ja"
    body_excerpt: str = ""

    def stable_id(self, edition: str) -> str:
        """Return a deterministic, C-friendly ASCII article ID."""
        cat = self.category if self.category in VALID_CATEGORIES else CATEGORY_PHYSICS
        digest = hashlib.sha256(
            f"{self.channel}:{cat}:{self.source}:{self.url or self.external_id}".encode("utf-8")
        ).hexdigest()[:10]
        return f"{edition}-{cat}-{digest}"


@dataclass(frozen=True)
class GoogleNewsQuery:
    """Configuration for a single Google News RSS search query."""

    category: str
    query: str
    lang: str = "ja"  # "ja" or "en"
    label: str = ""
    max_items: int = 8

    @property
    def url(self) -> str:
        return build_google_news_rss_url(self.query, self.lang)


def build_google_news_rss_url(query: str, lang: str = "ja") -> str:
    """Build a Google News RSS search URL for Japanese (JP) or English (US) results."""
    encoded = urllib.parse.quote_plus(query.strip())
    if lang.lower().startswith("en"):
        return f"{GOOGLE_NEWS_RSS_BASE}?q={encoded}&hl=en-US&gl=US&ceid=US:en"
    return f"{GOOGLE_NEWS_RSS_BASE}?q={encoded}&hl=ja&gl=JP&ceid=JP:ja"


# Default Design Doc v4 Google News RSS queries across the 4 core categories.
# Higher per-query limits ensure we still reach DEFAULT_MAX_ARTICLES (28) after
# dropping unfetchable / headline-only items and deduplicating overlapping stories.
DEFAULT_GOOGLE_NEWS_QUERIES: tuple[GoogleNewsQuery, ...] = (
    GoogleNewsQuery(
        category=CATEGORY_PHYSICS,
        query='("theoretical physics" OR "quantum gravity" OR "particle physics" OR "theory of everything") when:7d',
        lang="en",
        label="Physics (EN)",
        max_items=14,
    ),
    GoogleNewsQuery(
        category=CATEGORY_PHYSICS,
        query="(理論物理学 OR 量子重力 OR 素粒子物理学 OR 万物の理論) when:7d",
        lang="ja",
        label="Physics (JP)",
        max_items=14,
    ),
    GoogleNewsQuery(
        category=CATEGORY_MAKER,
        query='("ZMK" OR "split keyboard" OR "mechanical keyboard" firmware OR "DIY hardware") when:14d',
        lang="en",
        label="Maker Keyboards (EN)",
        max_items=12,
    ),
    GoogleNewsQuery(
        category=CATEGORY_MAKER,
        query='("ESP32-S3" OR "ESP-IDF" OR "e-paper" OR "e-ink" ESP32) when:14d',
        lang="en",
        label="Maker ESP32 & E-Paper (EN)",
        max_items=12,
    ),
    GoogleNewsQuery(
        category=CATEGORY_MAKER,
        query="(ZMK OR 分割キーボード OR 自作キーボード) when:14d",
        lang="ja",
        label="Maker Keyboards (JP)",
        max_items=12,
    ),
    GoogleNewsQuery(
        category=CATEGORY_MAKER,
        query="(ESP32-S3 OR ESP-IDF OR 電子ペーパー OR ESP32 電子工作) when:14d",
        lang="ja",
        label="Maker ESP32 & E-Paper (JP)",
        max_items=12,
    ),
    GoogleNewsQuery(
        category=CATEGORY_YOKOHAMA,
        query="(横浜 観光 OR 横浜 イベント OR みなとみらい イベント) when:7d",
        lang="ja",
        label="Yokohama (JP)",
        max_items=16,
    ),
    GoogleNewsQuery(
        category=CATEGORY_AI_GOOGLE,
        query='("Google Gemini" OR "Google Antigravity" OR "Gemini API") when:7d',
        lang="en",
        label="Google AI (EN)",
        max_items=14,
    ),
    GoogleNewsQuery(
        category=CATEGORY_AI_GOOGLE,
        query="(Google Gemini OR Google Antigravity OR Gemini 最新) when:7d",
        lang="ja",
        label="Google AI (JP)",
        max_items=14,
    ),
)


@dataclass(frozen=True)
class DirectRSSFeed:
    """Configuration for a direct RSS/Atom feed with real publisher article URLs."""

    category: str
    url: str
    source_name: str
    lang: str = "ja"
    channel: str = CHANNEL_NEWS
    max_items: int = 6
    extra_tags: tuple[str, ...] = field(default_factory=tuple)


# Live-verified direct RSS/Atom feeds (HTTP 200 + readable body excerpts >= 300 chars)
# serving as supplemental candidates alongside cross-media Google News RSS search.
DEFAULT_DIRECT_RSS_FEEDS: tuple[DirectRSSFeed, ...] = (
    DirectRSSFeed(
        category=CATEGORY_PHYSICS,
        url="https://www.quantamagazine.org/feed/",
        source_name="Quanta Magazine",
        lang="en",
        max_items=5,
        extra_tags=("physics",),
    ),
    DirectRSSFeed(
        category=CATEGORY_MAKER,
        url="https://hackaday.com/blog/feed/",
        source_name="Hackaday",
        lang="en",
        max_items=5,
        extra_tags=("maker",),
    ),
    DirectRSSFeed(
        category=CATEGORY_MAKER,
        url="https://developer.espressif.com/blog/index.xml",
        source_name="Espressif Blog",
        lang="en",
        max_items=5,
        extra_tags=("esp32",),
    ),
    DirectRSSFeed(
        category=CATEGORY_MAKER,
        url="https://zenn.dev/topics/zmk/feed",
        source_name="Zenn (ZMK)",
        lang="ja",
        max_items=5,
        extra_tags=("zmk",),
    ),
    DirectRSSFeed(
        category=CATEGORY_MAKER,
        url="https://zenn.dev/topics/esp32/feed",
        source_name="Zenn (ESP32)",
        lang="ja",
        max_items=5,
        extra_tags=("esp32",),
    ),
    DirectRSSFeed(
        category=CATEGORY_YOKOHAMA,
        url="https://www.hamakei.com/rss.xml",
        source_name="ヨコハマ経済新聞",
        lang="ja",
        max_items=10,
        extra_tags=("yokohama",),
    ),
    DirectRSSFeed(
        category=CATEGORY_AI_GOOGLE,
        url="https://blog.google/technology/ai/rss/",
        source_name="Google AI Blog",
        lang="en",
        max_items=6,
        extra_tags=("google-ai",),
    ),
    DirectRSSFeed(
        category=CATEGORY_AI_GOOGLE,
        url="https://zenn.dev/topics/gemini/feed",
        source_name="Zenn (Gemini)",
        lang="ja",
        max_items=6,
        extra_tags=("gemini",),
    ),
)


def build_watch_queries(
    topics: Sequence[str],
    max_topics: int = 4,
    max_items_per_query: int = 6,
) -> list[GoogleNewsQuery]:
    """Generate dynamic Google News RSS queries for active watch topics."""
    queries: list[GoogleNewsQuery] = []
    seen_phrases: set[str] = set()

    for raw_topic in topics:
        phrase = raw_topic.strip().replace("-", " ").replace("_", " ")
        phrase = _WS_RE.sub(" ", phrase).strip()
        if not phrase:
            continue
        key = phrase.lower()
        if key in seen_phrases:
            continue
        seen_phrases.add(key)

        q_str = f'"{phrase}" when:7d' if " " in phrase else f"{phrase} when:7d"
        queries.append(
            GoogleNewsQuery(
                category=CATEGORY_WATCH,
                query=q_str,
                lang="ja",
                label=f"Watch JP: {phrase}",
                max_items=max_items_per_query,
            )
        )
        # For ASCII topic slugs (e.g. "esp32", "quantum gravity"), also query EN news.
        if phrase.isascii():
            queries.append(
                GoogleNewsQuery(
                    category=CATEGORY_WATCH,
                    query=q_str,
                    lang="en",
                    label=f"Watch EN: {phrase}",
                    max_items=max_items_per_query,
                )
            )
        if len(seen_phrases) >= max_topics:
            break

    return queries


def _clean_html(text: str) -> str:
    """Strip HTML tags and collapse whitespace into clean plain text."""
    if not text:
        return ""
    unescaped = html.unescape(text)
    stripped = _TAG_RE.sub(" ", unescaped)
    return _WS_RE.sub(" ", stripped).strip()


def _strip_publisher_suffix(title: str, publisher: str) -> str:
    """Strip trailing `` - Publisher`` suffix commonly appended by Google News RSS."""
    if not title or not publisher:
        return title
    for sep in (" - ", " | ", " — ", " – "):
        suffix = f"{sep}{publisher}"
        if title.endswith(suffix) and len(title) > len(suffix) + 4:
            return title[: -len(suffix)].strip()
    return title


def _normalize_title_for_dedup(title: str) -> str:
    """Normalize a headline for cross-query/cross-feed deduplication."""
    return _TITLE_DEDUP_RE.sub("", title.lower()).strip()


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
    category: str = CATEGORY_PHYSICS,
    max_items: int = 10,
    language: str = "ja",
    extra_tags: Sequence[str] = (),
) -> list[RawItem]:
    """Parse RSS 2.0 (including Google News RSS) or Atom XML bytes into :class:`RawItem` objects."""
    root = ET.fromstring(xml_bytes)
    items: list[RawItem] = []
    valid_cat = category if category in VALID_CATEGORIES else CATEGORY_PHYSICS

    # RSS 2.0: <rss><channel><item>...
    rss_channel = root.find("channel")
    if rss_channel is not None:
        for elem in rss_channel.findall("item")[:max_items]:
            item_source = _clean_html(elem.findtext("source") or "") or source_name
            raw_title = _clean_html(elem.findtext("title") or "")
            title = _strip_publisher_suffix(raw_title, item_source)
            link = (elem.findtext("link") or "").strip()
            guid = (elem.findtext("guid") or link or title).strip()
            desc = _clean_html(elem.findtext("description") or "")
            pub = _parse_iso_or_rfc2822(elem.findtext("pubDate"))
            cats = [
                _clean_html(c.text or "")
                for c in elem.findall("category")
                if (c.text or "").strip()
            ]
            for tag in extra_tags:
                if tag and tag not in cats:
                    cats.append(tag)
            if not title or not link:
                continue
            items.append(
                RawItem(
                    external_id=guid,
                    source=item_source,
                    channel=channel,
                    category=valid_cat,
                    title=title,
                    summary=desc or title,
                    url=link,
                    published_at=pub,
                    raw_tags=tuple(cats),
                    language=language,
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
        for tag in extra_tags:
            if tag and tag not in cats_list:
                cats_list.append(tag)

        if not title or not link:
            continue
        items.append(
            RawItem(
                external_id=ext_id,
                source=source_name,
                channel=channel,
                category=valid_cat,
                title=title,
                summary=summary or title,
                url=link,
                published_at=pub,
                raw_tags=tuple(cats_list),
                language=language,
            )
        )
    return items


def _normalize_url_for_dedup(url: str) -> str:
    """Normalize a URL by stripping fragments and common tracking query parameters."""
    raw = (url or "").strip()
    if not raw:
        return ""
    try:
        parsed = urllib.parse.urlparse(raw)
        if not parsed.scheme or not parsed.netloc:
            return raw
        qs = [
            (k, v)
            for k, v in urllib.parse.parse_qsl(parsed.query, keep_blank_values=False)
            if k.lower() not in _TRACKING_QUERY_KEYS
        ]
        qs.sort()
        clean_path = parsed.path.rstrip("/") or "/"
        return urllib.parse.urlunparse(
            (parsed.scheme.lower(), parsed.netloc.lower(), clean_path, "", urllib.parse.urlencode(qs), "")
        )
    except Exception:  # noqa: BLE001 - fall back to raw string
        return raw


_CJK_RE = re.compile(r"[\u3040-\u30ff\u3400-\u9fff]")
_NUMBER_RE = re.compile(r"\d+")


def _extract_title_features(title: str) -> set[str]:
    """Extract language-aware similarity features: words for EN/ASCII, char 2-grams for CJK."""
    lower = (title or "").lower()
    features: set[str] = set()
    for tok in _ASCII_TOKEN_RE.findall(lower):
        if not tok.isdigit():
            features.add(f"w:{tok}")
    cjk_chars = "".join(_CJK_RE.findall(lower))
    if len(cjk_chars) >= 2:
        for i in range(len(cjk_chars) - 1):
            features.add(f"b:{cjk_chars[i : i + 2]}")
    elif cjk_chars:
        features.add(f"b:{cjk_chars}")
    if not features:
        compact = _TITLE_DEDUP_RE.sub("", lower).strip()
        if compact:
            features.add(f"raw:{compact}")
    return features


def title_similarity(title_a: str, title_b: str) -> float:
    """Compute similarity score [0.0, 1.0] between two headlines (supports EN & JP)."""
    norm_a = _normalize_title_for_dedup(title_a)
    norm_b = _normalize_title_for_dedup(title_b)
    if not norm_a or not norm_b:
        return 0.0
    if norm_a == norm_b:
        return 1.0
    # Avoid collapsing distinct numbered items (e.g. "Paper 1" vs "Paper 2", "Part 3" vs "Part 4")
    # whose text is otherwise identical except for digits.
    nums_a = _NUMBER_RE.findall(norm_a)
    nums_b = _NUMBER_RE.findall(norm_b)
    if nums_a != nums_b:
        stripped_a = _NUMBER_RE.sub("", norm_a)
        stripped_b = _NUMBER_RE.sub("", norm_b)
        if stripped_a == stripped_b:
            return 0.0
    shorter, longer = (norm_a, norm_b) if len(norm_a) <= len(norm_b) else (norm_b, norm_a)
    if len(shorter) >= 14 and shorter in longer:
        return 0.9
    feats_a = _extract_title_features(title_a)
    feats_b = _extract_title_features(title_b)
    if not feats_a or not feats_b:
        return 0.0
    union = len(feats_a | feats_b)
    return len(feats_a & feats_b) / union if union else 0.0


def _item_richness_key(item: RawItem) -> tuple[int, int]:
    """Score an item so duplicate collisions keep the richest body-backed source."""
    excerpt_len = len((item.body_excerpt or "").strip())
    is_direct = 0 if "news.google.com" in (item.url or "").lower() else 1
    return (excerpt_len, is_direct)


def deduplicate_items(
    items: Sequence[RawItem],
    title_sim_threshold: float = DEFAULT_TITLE_SIM_THRESHOLD,
) -> list[RawItem]:
    """Deduplicate items by normalized URL and EN/JP title similarity.

    When two items match as duplicates, keeps the one with the longest
    ``body_excerpt`` (tie-breaking on longer ``summary`` and direct publisher URL).
    Preserves the slot position of the first-seen item in the cluster.
    """
    url_to_idx: dict[str, int] = {}
    title_to_idx: dict[str, int] = {}
    unique: list[RawItem] = []

    for item in items:
        url_key = _normalize_url_for_dedup(item.url or item.external_id)
        title_key = _normalize_title_for_dedup(item.title)

        dup_idx: int | None = None
        if url_key and url_key in url_to_idx:
            dup_idx = url_to_idx[url_key]
        elif title_key and title_key in title_to_idx:
            dup_idx = title_to_idx[title_key]
        elif title_sim_threshold < 1.0 and item.title:
            for existing_idx, existing in enumerate(unique):
                if title_similarity(item.title, existing.title) >= title_sim_threshold:
                    dup_idx = existing_idx
                    break

        if dup_idx is not None:
            if _item_richness_key(item) > _item_richness_key(unique[dup_idx]):
                unique[dup_idx] = item
                if url_key:
                    url_to_idx[url_key] = dup_idx
                if title_key:
                    title_to_idx[title_key] = dup_idx
            continue

        new_idx = len(unique)
        unique.append(item)
        if url_key:
            url_to_idx[url_key] = new_idx
        if title_key:
            title_to_idx[title_key] = new_idx

    return unique


class _ArticleTextParser(HTMLParser):
    """Lightweight stdlib HTML parser extracting readable article paragraphs."""

    _SKIP_TAGS = frozenset(
        {"script", "style", "noscript", "svg", "header", "footer", "nav", "aside", "form", "button", "iframe"}
    )
    _BLOCK_TAGS = frozenset({"p", "h1", "h2", "h3", "h4", "li", "blockquote"})

    def __init__(self) -> None:
        super().__init__(convert_charrefs=True)
        self._skip_depth = 0
        self._block_stack: list[str] = []
        self._buf: list[str] = []
        self.paragraphs: list[str] = []

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        t = tag.lower()
        if t in self._SKIP_TAGS:
            self._skip_depth += 1
            return
        if self._skip_depth == 0 and t in self._BLOCK_TAGS:
            if not self._block_stack:
                self._buf = []
            self._block_stack.append(t)

    def handle_endtag(self, tag: str) -> None:
        t = tag.lower()
        if t in self._SKIP_TAGS:
            if self._skip_depth > 0:
                self._skip_depth -= 1
            return
        if self._block_stack and self._block_stack[-1] == t:
            self._block_stack.pop()
            if not self._block_stack:
                text = _WS_RE.sub(" ", "".join(self._buf)).strip()
                self._buf = []
                if len(text) >= 20:
                    self.paragraphs.append(text)

    def handle_data(self, data: str) -> None:
        if self._skip_depth == 0 and self._block_stack and data:
            self._buf.append(data)


def extract_article_text(
    html_text: str,
    max_chars: int = DEFAULT_EXCERPT_MAX_CHARS,
) -> str:
    """Extract clean plain-text body paragraphs from HTML, capped at ``max_chars``."""
    if not html_text or max_chars <= 0:
        return ""
    parser = _ArticleTextParser()
    try:
        parser.feed(html_text)
        parser.close()
    except Exception:  # noqa: BLE001 - best-effort HTML parsing
        return ""

    deduped: list[str] = []
    prev = ""
    total = 0
    for para in parser.paragraphs:
        if para == prev:
            continue
        prev = para
        sep_len = 2 if deduped else 0
        remaining = max_chars - total - sep_len
        if remaining <= 0:
            break
        if len(para) > remaining:
            deduped.append(para[:remaining].rstrip())
            break
        deduped.append(para)
        total += sep_len + len(para)
    return "\n\n".join(deduped).strip()


def _decode_html_bytes(raw_bytes: bytes, content_type: str = "") -> str:
    """Decode raw HTML response bytes using Content-Type charset or UTF-8 fallback."""
    match = _CHARSET_RE.search(content_type or "")
    charset = match.group(1) if match else "utf-8"
    try:
        return raw_bytes.decode(charset, errors="replace")
    except LookupError:
        return raw_bytes.decode("utf-8", errors="replace")


def _is_google_news_shell(url: str, extracted: str, raw_html: str) -> bool:
    """Detect opaque Google News JS-redirect/consent shells that carry no article body."""
    if "news.google.com" not in (url or "").lower():
        return False
    lower_html = raw_html[:4096].lower()
    if len(extracted) < 180 and (
        "google news" in lower_html
        or "consent.google" in lower_html
        or "window.location" in lower_html
        or "c-wiz" in lower_html
    ):
        return True
    return False


def _extract_google_news_article_id(url: str) -> str | None:
    """Return the Google News article token from ``news.google.com/.../articles/<id>``."""
    raw = (url or "").strip()
    if "news.google.com" not in raw.lower():
        return None
    try:
        parts = [p for p in urllib.parse.urlparse(raw).path.split("/") if p]
        if "articles" in parts:
            idx = parts.index("articles")
            if idx + 1 < len(parts):
                return parts[idx + 1]
    except Exception:  # noqa: BLE001
        return None
    return None


def decode_google_news_url(
    url: str,
    timeout_seconds: float = DEFAULT_EXCERPT_TIMEOUT_SECONDS,
    user_agent: str = DEFAULT_BROWSER_USER_AGENT,
) -> str | None:
    """Decode an opaque Google News RSS article URL to the publisher URL via stdlib HTTP.

    Uses Google News's ``data-n-a-sg`` / ``data-n-a-ts`` parameters and the
    ``batchexecute`` ``Fbv4je`` RPC. Strictly bounded timeout; returns ``None``
    on any error or when the response does not yield an external publisher URL.
    """
    article_id = _extract_google_news_article_id(url)
    if not article_id:
        return None
    article_page_url = f"https://news.google.com/rss/articles/{article_id}"
    try:
        req = urllib.request.Request(
            article_page_url,
            headers={
                "User-Agent": user_agent,
                "Accept": "text/html,application/xhtml+xml;q=0.9,*/*;q=0.1",
            },
        )
        with urllib.request.urlopen(req, timeout=timeout_seconds) as resp:
            page_html = resp.read(1_500_000).decode("utf-8", errors="replace")
        m_sg = _GNEWS_SG_RE.search(page_html)
        m_ts = _GNEWS_TS_RE.search(page_html)
        if not m_sg or not m_ts:
            return None

        payload = [
            [
                [
                    "Fbv4je",
                    json.dumps(
                        [
                            "garturlreq",
                            [
                                ["X", "X", ["X", "X"], None, None, 1, 1, "US:en", None, 1, None, None, None, None, None, 0, 1],
                                "X",
                                "X",
                                1,
                                [1, 1, 1],
                                1,
                                1,
                                None,
                                0,
                                0,
                                None,
                                0,
                            ],
                            article_id,
                            int(m_ts.group(1)),
                            m_sg.group(1),
                        ]
                    ),
                    None,
                    "generic",
                ]
            ]
        ]
        body = urllib.parse.urlencode({"f.req": json.dumps(payload)}).encode("utf-8")
        breq = urllib.request.Request(
            GOOGLE_NEWS_BATCHEXECUTE_URL,
            data=body,
            headers={
                "Content-Type": "application/x-www-form-urlencoded;charset=UTF-8",
                "User-Agent": user_agent,
            },
            method="POST",
        )
        with urllib.request.urlopen(breq, timeout=timeout_seconds) as bresp:
            resp_text = bresp.read(100_000).decode("utf-8", errors="replace")
        for line in resp_text.splitlines():
            if "wrb.fr" in line:
                outer = json.loads(line)
                inner = json.loads(outer[0][2])
                if isinstance(inner, list) and len(inner) >= 2 and isinstance(inner[1], str):
                    candidate = inner[1].strip()
                    if (
                        (candidate.startswith("http://") or candidate.startswith("https://"))
                        and "news.google.com" not in candidate.lower()
                    ):
                        return candidate
    except Exception as exc:  # noqa: BLE001 - best-effort redirect decoding
        logger.debug("Google News URL decode failed for %s: %s", url, exc)
    return None


def fetch_article_excerpt_with_url(
    url: str,
    timeout_seconds: float = DEFAULT_EXCERPT_TIMEOUT_SECONDS,
    max_chars: int = DEFAULT_EXCERPT_MAX_CHARS,
    max_bytes: int = DEFAULT_EXCERPT_MAX_BYTES,
    user_agent: str = DEFAULT_BROWSER_USER_AGENT,
    fetcher_fn: Callable[[str], bytes] | None = None,
    decode_google_news: bool = True,
) -> tuple[str, str]:
    """Fetch & extract plain-text article excerpt, returning ``(excerpt, resolved_url)``."""
    clean_url = (url or "").strip()
    if not (clean_url.startswith("http://") or clean_url.startswith("https://")):
        return "", clean_url

    target_url = clean_url
    if fetcher_fn is None and decode_google_news and _extract_google_news_article_id(clean_url):
        decoded = decode_google_news_url(
            clean_url,
            timeout_seconds=timeout_seconds,
            user_agent=user_agent,
        )
        if not decoded:
            logger.debug("Could not decode Google News link: %s", clean_url)
            return "", clean_url
        target_url = decoded

    content_type = "text/html; charset=utf-8"
    final_url = target_url
    try:
        if fetcher_fn is not None:
            raw_bytes = fetcher_fn(target_url)[:max_bytes]
        else:
            req = urllib.request.Request(
                target_url,
                headers={
                    "User-Agent": user_agent,
                    "Accept": "text/html,application/xhtml+xml;q=0.9,*/*;q=0.1",
                },
            )
            with urllib.request.urlopen(req, timeout=timeout_seconds) as resp:
                final_url = resp.geturl() or target_url
                content_type = resp.headers.get("Content-Type", "") or ""
                if content_type and "html" not in content_type.lower() and "text/plain" not in content_type.lower():
                    return "", final_url
                raw_bytes = resp.read(max_bytes)
    except Exception as exc:  # noqa: BLE001 - graceful fallback on paywall/403/timeout/redirect
        logger.debug("Skipping article excerpt for %s: %s", target_url, exc)
        return "", target_url

    if not raw_bytes:
        return "", final_url
    html_text = _decode_html_bytes(raw_bytes, content_type)
    extracted = extract_article_text(html_text, max_chars=max_chars)
    if _is_google_news_shell(final_url, extracted, html_text):
        return "", final_url
    if len(extracted) < 80:
        return "", final_url
    return extracted, final_url


def fetch_article_excerpt(
    url: str,
    timeout_seconds: float = DEFAULT_EXCERPT_TIMEOUT_SECONDS,
    max_chars: int = DEFAULT_EXCERPT_MAX_CHARS,
    max_bytes: int = DEFAULT_EXCERPT_MAX_BYTES,
    user_agent: str = DEFAULT_BROWSER_USER_AGENT,
    fetcher_fn: Callable[[str], bytes] | None = None,
) -> str:
    """Best-effort fetch & extract plain-text article excerpt; returns ``""`` on any error."""
    excerpt, _ = fetch_article_excerpt_with_url(
        url=url,
        timeout_seconds=timeout_seconds,
        max_chars=max_chars,
        max_bytes=max_bytes,
        user_agent=user_agent,
        fetcher_fn=fetcher_fn,
    )
    return excerpt


def filter_items_by_min_body(
    items: Sequence[RawItem],
    min_body_chars: int = DEFAULT_MIN_BODY_EXCERPT_CHARS,
) -> tuple[list[RawItem], int]:
    """Drop items whose fetched ``body_excerpt`` is shorter than ``min_body_chars``.

    Returns ``(kept_items, dropped_count)``. Setting ``min_body_chars <= 0`` disables
    the gate (used by offline ``--dry-run`` fixture runs).
    """
    if min_body_chars <= 0:
        return list(items), 0
    kept: list[RawItem] = []
    dropped = 0
    for item in items:
        if len((item.body_excerpt or "").strip()) >= min_body_chars:
            kept.append(item)
        else:
            dropped += 1
    return kept, dropped


def enrich_items_with_excerpts(
    items: Sequence[RawItem],
    timeout_seconds: float = DEFAULT_EXCERPT_TIMEOUT_SECONDS,
    max_chars: int = DEFAULT_EXCERPT_MAX_CHARS,
    max_workers: int = 4,
    fetcher_fn: Callable[[str], bytes] | None = None,
) -> list[RawItem]:
    """Best-effort parallel enrichment of :class:`RawItem` records with ``body_excerpt``."""
    if not items:
        return []
    workers = max(1, min(int(max_workers), len(items)))

    def _enrich_one(item: RawItem) -> RawItem:
        if item.body_excerpt:
            return item
        excerpt, resolved_url = fetch_article_excerpt_with_url(
            item.url,
            timeout_seconds=timeout_seconds,
            max_chars=max_chars,
            fetcher_fn=fetcher_fn,
        )
        updates: dict[str, str] = {}
        if excerpt:
            updates["body_excerpt"] = excerpt
        if resolved_url and resolved_url != item.url and "news.google.com" not in resolved_url.lower():
            updates["url"] = resolved_url
        return replace(item, **updates) if updates else item

    if workers == 1:
        return [_enrich_one(item) for item in items]

    enriched: list[RawItem | None] = [None] * len(items)
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as executor:
        future_map = {executor.submit(_enrich_one, item): idx for idx, item in enumerate(items)}
        for fut in concurrent.futures.as_completed(future_map):
            idx = future_map[fut]
            try:
                enriched[idx] = fut.result()
            except Exception as exc:  # noqa: BLE001 - never fail batch on excerpt error
                logger.debug("Excerpt enrichment failed for index %d: %s", idx, exc)
                enriched[idx] = items[idx]
    return [it if it is not None else items[i] for i, it in enumerate(enriched)]


def select_balanced_items(
    items: Sequence[RawItem],
    max_items: int = DEFAULT_MAX_ARTICLES,
    category_order: Sequence[str] = ALL_CATEGORIES,
    category_quotas: dict[str, int] | None = None,
    hard_cap: int = 50,
) -> list[RawItem]:
    """Deduplicate and select a category-balanced list of up to ``max_items`` articles.

    Items within each category are ordered newest-first (``published_at`` desc).
    When ``category_quotas`` are applied (default: ``physics: 8, maker: 8,
    yokohama: 6, ai_google: 6`` when ``max_items >= 24``), each category first
    draws up to its target quota (reserving dynamic ``watch`` slots if present),
    and any remaining capacity is backfilled round-robin so the daily digest
    reaches ``max_items`` (hard-capped at ``hard_cap``, default schema limit 50).
    """
    capped_max = min(max_items, hard_cap)
    if capped_max <= 0:
        return []

    unique = deduplicate_items(items)
    buckets: dict[str, list[RawItem]] = {}
    for item in unique:
        cat = item.category if item.category in VALID_CATEGORIES else CATEGORY_PHYSICS
        buckets.setdefault(cat, []).append(item)

    for bucket in buckets.values():
        bucket.sort(key=lambda it: it.published_at, reverse=True)

    ordered_cats = [c for c in category_order if c in buckets]
    for c in buckets:
        if c not in ordered_cats:
            ordered_cats.append(c)

    selected: list[RawItem] = []
    cursors: dict[str, int] = {c: 0 for c in ordered_cats}

    # Apply target category quotas for full-volume runs (or when explicitly supplied).
    quotas = category_quotas
    if quotas is None and capped_max >= 24:
        quotas = DEFAULT_CATEGORY_QUOTAS

    if quotas is not None:
        # Reserve up to 4 dynamic watch slots when active watch items exist.
        if CATEGORY_WATCH in buckets and CATEGORY_WATCH not in quotas:
            watch_target = min(len(buckets[CATEGORY_WATCH]), 4, capped_max)
            for _ in range(watch_target):
                selected.append(buckets[CATEGORY_WATCH][cursors[CATEGORY_WATCH]])
                cursors[CATEGORY_WATCH] += 1

        for cat in ordered_cats:
            if len(selected) >= capped_max:
                break
            target = quotas.get(cat, 0)
            while cursors[cat] < len(buckets[cat]) and cursors[cat] < target:
                selected.append(buckets[cat][cursors[cat]])
                cursors[cat] += 1
                if len(selected) >= capped_max:
                    break

    while len(selected) < capped_max:
        progressed = False
        for cat in ordered_cats:
            idx = cursors[cat]
            bucket = buckets[cat]
            if idx < len(bucket):
                selected.append(bucket[idx])
                cursors[cat] = idx + 1
                progressed = True
                if len(selected) >= capped_max:
                    break
        if not progressed:
            break

    return selected


def prioritize_by_topics(items: Sequence[RawItem], topics: Sequence[str]) -> list[RawItem]:
    """Stable-sort items so those matching active watch topics appear first."""
    normalized_topics = [t.strip().lower() for t in topics if t.strip()]
    if not normalized_topics:
        return list(items)

    def _score(item: RawItem) -> int:
        haystack = " ".join([item.title, item.summary, " ".join(item.raw_tags)]).lower()
        return sum(1 for topic in normalized_topics if topic in haystack)

    return sorted(items, key=_score, reverse=True)


class ChannelSource(ABC):
    """Abstract interface for a pluggable content channel/source."""

    channel: str

    @abstractmethod
    def fetch(self, topics: Sequence[str] = (), max_items: int = DEFAULT_MAX_ARTICLES) -> list[RawItem]:
        """Fetch raw items across categories, including dynamic watch topics."""


class GoogleNewsRSSSource(ChannelSource):
    """Cross-media Google News RSS search fetcher across core + dynamic watch categories."""

    def __init__(
        self,
        queries: Sequence[GoogleNewsQuery] = DEFAULT_GOOGLE_NEWS_QUERIES,
        channel: str = CHANNEL_NEWS,
        timeout_seconds: float = 15.0,
        user_agent: str = "epaper-news-reader-batch/2.0",
        max_watch_topics: int = 4,
        fetcher_fn: Callable[[str], bytes] | None = None,
    ) -> None:
        self.queries = list(queries)
        self.channel = channel
        self.timeout_seconds = timeout_seconds
        self.user_agent = user_agent
        self.max_watch_topics = max_watch_topics
        self._fetcher_fn = fetcher_fn

    def _download(self, url: str) -> bytes:
        if self._fetcher_fn is not None:
            return self._fetcher_fn(url)
        req = urllib.request.Request(url, headers={"User-Agent": self.user_agent})
        with urllib.request.urlopen(req, timeout=self.timeout_seconds) as resp:
            return resp.read()

    def build_queries(self, topics: Sequence[str] = ()) -> list[GoogleNewsQuery]:
        """Return core category queries plus dynamic ``watch`` queries for active topics."""
        watch_queries = build_watch_queries(topics, max_topics=self.max_watch_topics)
        return list(self.queries) + watch_queries

    def fetch(self, topics: Sequence[str] = (), max_items: int = DEFAULT_MAX_ARTICLES) -> list[RawItem]:
        collected: list[RawItem] = []
        all_queries = self.build_queries(topics)

        for q in all_queries:
            url = q.url
            try:
                xml_bytes = self._download(url)
                parsed = parse_feed_xml(
                    xml_bytes=xml_bytes,
                    source_name=q.label or "Google News",
                    channel=self.channel,
                    category=q.category,
                    max_items=q.max_items,
                    language=q.lang,
                )
                collected.extend(parsed)
                logger.info(
                    "Fetched %d items for category=%s (%s)",
                    len(parsed),
                    q.category,
                    q.label or q.query,
                )
            except Exception as exc:  # noqa: BLE001 - isolate per-query failures
                logger.warning(
                    "Failed to fetch Google News query [%s] (%s): %s",
                    q.category,
                    url,
                    exc,
                )

        return select_balanced_items(collected, max_items=max_items, hard_cap=max(50, max_items))


class DirectRSSSource(ChannelSource):
    """Supplemental direct RSS/Atom feed fetcher yielding real publisher article URLs."""

    def __init__(
        self,
        feeds: Sequence[DirectRSSFeed] = DEFAULT_DIRECT_RSS_FEEDS,
        channel: str = CHANNEL_NEWS,
        timeout_seconds: float = 12.0,
        user_agent: str = DEFAULT_BROWSER_USER_AGENT,
        fetcher_fn: Callable[[str], bytes] | None = None,
    ) -> None:
        self.feeds = list(feeds)
        self.channel = channel
        self.timeout_seconds = timeout_seconds
        self.user_agent = user_agent
        self._fetcher_fn = fetcher_fn

    def _download(self, url: str) -> bytes:
        if self._fetcher_fn is not None:
            return self._fetcher_fn(url)
        req = urllib.request.Request(
            url,
            headers={
                "User-Agent": self.user_agent,
                "Accept": "application/rss+xml,application/atom+xml,application/xml,text/xml;q=0.9,*/*;q=0.1",
            },
        )
        with urllib.request.urlopen(req, timeout=self.timeout_seconds) as resp:
            return resp.read()

    def fetch(self, topics: Sequence[str] = (), max_items: int = DEFAULT_MAX_ARTICLES) -> list[RawItem]:
        collected: list[RawItem] = []
        for feed in self.feeds:
            try:
                xml_bytes = self._download(feed.url)
                parsed = parse_feed_xml(
                    xml_bytes=xml_bytes,
                    source_name=feed.source_name,
                    channel=feed.channel or self.channel,
                    category=feed.category,
                    max_items=feed.max_items,
                    language=feed.lang,
                    extra_tags=feed.extra_tags,
                )
                collected.extend(parsed)
                logger.info(
                    "Fetched %d direct RSS items for category=%s (%s)",
                    len(parsed),
                    feed.category,
                    feed.source_name,
                )
            except Exception as exc:  # noqa: BLE001 - isolate per-feed failures
                logger.warning(
                    "Failed to fetch direct RSS [%s] (%s): %s",
                    feed.category,
                    feed.url,
                    exc,
                )
        if topics:
            collected = prioritize_by_topics(collected, topics)
        return select_balanced_items(collected, max_items=max_items, hard_cap=max(50, max_items))


@dataclass(frozen=True)
class LocalFeedSpec:
    """Specification for a local XML fixture file used in ``--dry-run`` and tests."""

    source_name: str
    path: Path
    channel: str = CHANNEL_NEWS
    category: str = CATEGORY_PHYSICS
    language: str = "ja"


class LocalFeedFileSource(ChannelSource):
    """Offline fixture source that parses local RSS/Atom XML files (for --dry-run/tests)."""

    def __init__(
        self,
        files: Sequence[LocalFeedSpec | tuple[str, Path, str] | tuple[str, Path, str, str]],
        channel: str = CHANNEL_NEWS,
    ) -> None:
        self.files: list[LocalFeedSpec] = []
        for entry in files:
            if isinstance(entry, LocalFeedSpec):
                self.files.append(entry)
            elif len(entry) == 4:
                self.files.append(
                    LocalFeedSpec(
                        source_name=entry[0],
                        path=entry[1],
                        channel=entry[2],
                        category=entry[3],
                    )
                )
            else:
                self.files.append(
                    LocalFeedSpec(
                        source_name=entry[0],
                        path=entry[1],
                        channel=entry[2],
                        category=CATEGORY_PHYSICS,
                    )
                )
        self.channel = channel

    def fetch(self, topics: Sequence[str] = (), max_items: int = DEFAULT_MAX_ARTICLES) -> list[RawItem]:
        collected: list[RawItem] = []
        for spec in self.files:
            xml_bytes = spec.path.read_bytes()
            items = parse_feed_xml(
                xml_bytes=xml_bytes,
                source_name=spec.source_name,
                channel=spec.channel or self.channel,
                category=spec.category,
                max_items=max_items,
                language=spec.language,
            )
            collected.extend(items)
        if topics:
            collected = prioritize_by_topics(collected, topics)
        return select_balanced_items(collected, max_items=max_items)


class SourceRegistry:
    """Registry that aggregates multiple pluggable :class:`ChannelSource` instances."""

    def __init__(self, sources: Iterable[ChannelSource] = ()) -> None:
        self._sources: list[ChannelSource] = list(sources)

    def register(self, source: ChannelSource) -> None:
        self._sources.append(source)

    def fetch_all(
        self,
        topics: Sequence[str] = (),
        max_items_per_source: int = DEFAULT_MAX_ARTICLES,
        deduplicate: bool = True,
    ) -> list[RawItem]:
        results: list[RawItem] = []
        for src in self._sources:
            results.extend(src.fetch(topics=topics, max_items=max_items_per_source))
        if deduplicate:
            return deduplicate_items(results)
        return results
