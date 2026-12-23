"""Star-to-topic promotion, decay, and immediate unstar removal loop.

Conforms 100% to ``schemas/topics_watch.schema.json`` and
``schemas/device_state.schema.json``.

Key invariants enforced on every run:
1. **Immediate unstar stop/removal**: Any article ID removed from
   ``device_state.starred_ids`` is immediately stripped from every topic's
   ``source_article_ids``. When a topic has no remaining backing stars, it is
   immediately transitioned to ``status="removed"``, ``weight=0.0``,
   ``source_article_ids=[]``, and ``removed_at=<now>`` (never boosted).
2. **Bounded expansion**:
   - At most ``max_new_per_run`` new (or reactivated) topics are promoted per run.
   - Total topics with ``status == "active"`` never exceed ``max_active_topics``.
3. **Stale decay**: Active topics without a fresh star boost decay toward
   ``status="decayed"`` when their weight drops below ``min_active_weight``.
"""

from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime, timezone
from typing import Any, Mapping, Sequence

DEFAULT_MAX_ACTIVE_TOPICS = 12
DEFAULT_MAX_NEW_PER_RUN = 3
DEFAULT_INITIAL_WEIGHT = 0.65
DEFAULT_BOOST_DELTA = 0.20
DEFAULT_DECAY_FACTOR = 0.85
DEFAULT_MIN_ACTIVE_WEIGHT = 0.20
MAX_TRACKED_TOPICS = 100


@dataclass(frozen=True)
class TopicLoopConfig:
    """Tuning parameters for the bounded star-to-topic feedback loop."""

    max_active_topics: int = DEFAULT_MAX_ACTIVE_TOPICS
    max_new_per_run: int = DEFAULT_MAX_NEW_PER_RUN
    initial_weight: float = DEFAULT_INITIAL_WEIGHT
    boost_delta: float = DEFAULT_BOOST_DELTA
    decay_factor: float = DEFAULT_DECAY_FACTOR
    min_active_weight: float = DEFAULT_MIN_ACTIVE_WEIGHT


def _utc_now(now_iso: str | None = None) -> str:
    return now_iso or datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _clamp_weight(value: float) -> float:
    return round(max(0.0, min(1.0, float(value))), 4)


def default_label_for_topic(slug: str) -> str:
    """Fallback human-readable label derived from a normalized topic slug."""
    return slug.replace("-", " ").replace("_", " ").strip()[:120] or slug


def index_articles_by_id(*digests: Mapping[str, Any] | None) -> dict[str, dict[str, Any]]:
    """Build an ``article_id -> article`` lookup from one or more digest payloads."""
    index: dict[str, dict[str, Any]] = {}
    for digest in digests:
        if not digest:
            continue
        for article in digest.get("articles", []):
            art_id = article.get("id")
            if isinstance(art_id, str) and art_id:
                index[art_id] = dict(article)
    return index


def get_active_topic_slugs(topics_watch: Mapping[str, Any] | None) -> list[str]:
    """Return active topic slugs ordered by descending boost weight."""
    if not topics_watch:
        return []
    active = [
        t
        for t in topics_watch.get("topics", [])
        if t.get("status") == "active" and float(t.get("weight", 0.0)) > 0.0
    ]
    active.sort(key=lambda t: float(t.get("weight", 0.0)), reverse=True)
    return [str(t["topic"]) for t in active]


def update_topics_watch(
    device_state: Mapping[str, Any] | None,
    prior_topics_watch: Mapping[str, Any] | None,
    article_index: Mapping[str, Mapping[str, Any]],
    config: TopicLoopConfig | None = None,
    now_iso: str | None = None,
) -> dict[str, Any]:
    """Compute the next ``topics_watch.json`` document from device stars and prior state."""
    ts = _utc_now(now_iso)
    prior = dict(prior_topics_watch) if prior_topics_watch else {}

    cfg = config or TopicLoopConfig(
        max_active_topics=int(prior.get("max_active_topics", DEFAULT_MAX_ACTIVE_TOPICS)),
        max_new_per_run=int(prior.get("max_new_per_run", DEFAULT_MAX_NEW_PER_RUN)),
    )
    max_active = max(1, min(50, int(cfg.max_active_topics)))
    max_new = max(1, min(10, int(cfg.max_new_per_run)))

    prior_revision = int(prior.get("revision", 0))
    prior_device_rev = int(prior.get("last_device_revision", 0))

    state = dict(device_state) if device_state else {}
    device_rev = int(state.get("device_revision", prior_device_rev))
    starred_list: list[str] = list(dict.fromkeys(state.get("starred_ids", [])))
    starred_set = set(starred_list)

    # Load prior topics keyed by slug.
    entries: dict[str, dict[str, Any]] = {}
    for raw in prior.get("topics", []):
        slug = str(raw["topic"])
        entries[slug] = {
            "topic": slug,
            "label": str(raw.get("label") or default_label_for_topic(slug))[:120],
            "status": str(raw["status"]),
            "weight": _clamp_weight(float(raw.get("weight", 0.0))),
            "source_article_ids": list(dict.fromkeys(raw.get("source_article_ids", []))),
            "promoted_at": str(raw.get("promoted_at") or ts),
            "last_boosted_at": str(raw.get("last_boosted_at") or ts),
            "removed_at": raw.get("removed_at"),
        }

    # Step 1: Immediate unstar handling.
    # Any backing article ID no longer in starred_ids is stripped immediately.
    # If zero backing stars remain, immediately stop boosting (status="removed", weight=0.0).
    unstarred_this_run: set[str] = set()
    for slug, entry in entries.items():
        if entry["status"] == "removed":
            entry["weight"] = 0.0
            entry["source_article_ids"] = []
            if entry["removed_at"] is None:
                entry["removed_at"] = ts
            continue

        prev_ids = entry["source_article_ids"]
        surviving_ids = [aid for aid in prev_ids if aid in starred_set]
        if len(surviving_ids) < len(prev_ids):
            entry["source_article_ids"] = surviving_ids
            if not surviving_ids:
                entry["status"] = "removed"
                entry["weight"] = 0.0
                entry["removed_at"] = ts
                unstarred_this_run.add(slug)
            else:
                # Partial unstar: proportional demotion, never boosted on unstar.
                ratio = len(surviving_ids) / len(prev_ids)
                entry["weight"] = _clamp_weight(entry["weight"] * ratio)
                if entry["weight"] < cfg.min_active_weight:
                    entry["status"] = "decayed"

    # Step 2: Gather candidate topics from currently starred articles.
    # Map topic_slug -> ordered list of backing starred article IDs.
    starred_topic_sources: dict[str, list[str]] = {}
    for art_id in starred_list:
        article = article_index.get(art_id)
        if not article:
            continue
        for tag in article.get("tags", []):
            slug = str(tag).strip().lower()
            if not slug:
                continue
            bucket = starred_topic_sources.setdefault(slug, [])
            if art_id not in bucket:
                bucket.append(art_id)

    # Step 3: Boost existing active topics that gained NEW backing stars,
    # and decay existing active topics that did NOT gain new stars.
    decayed_this_run: set[str] = set()
    for slug, entry in entries.items():
        if entry["status"] != "active":
            continue
        candidate_ids = starred_topic_sources.get(slug, [])
        existing_set = set(entry["source_article_ids"])
        newly_added = [aid for aid in candidate_ids if aid not in existing_set]

        if newly_added:
            merged = list(dict.fromkeys(entry["source_article_ids"] + newly_added))[:50]
            entry["source_article_ids"] = merged
            entry["weight"] = _clamp_weight(entry["weight"] + cfg.boost_delta * len(newly_added))
            entry["last_boosted_at"] = ts
            entry["removed_at"] = None
        else:
            # Decay stale active topics when no new star arrived for this topic.
            decayed_weight = _clamp_weight(entry["weight"] * cfg.decay_factor)
            entry["weight"] = decayed_weight
            if decayed_weight < cfg.min_active_weight:
                entry["status"] = "decayed"
                decayed_this_run.add(slug)

    # Step 4: Promote new (or re-starred with a NEW backing star) topics with bounded expansion.
    # Sort candidates by number of backing stars descending, then slug for determinism.
    new_candidates: list[tuple[str, list[str]]] = []
    for slug, backing_ids in starred_topic_sources.items():
        if slug in unstarred_this_run or slug in decayed_this_run:
            continue
        existing = entries.get(slug)
        if existing is None or existing["status"] == "removed":
            new_candidates.append((slug, backing_ids))
        elif existing["status"] == "decayed":
            existing_set = set(existing["source_article_ids"])
            if any(aid not in existing_set for aid in backing_ids):
                new_candidates.append((slug, backing_ids))

    new_candidates.sort(key=lambda pair: (-len(pair[1]), pair[0]))

    def _active_entries() -> list[dict[str, Any]]:
        return [e for e in entries.values() if e["status"] == "active"]

    promoted_this_run = 0
    for slug, backing_ids in new_candidates:
        if promoted_this_run >= max_new:
            break

        active_now = _active_entries()
        candidate_weight = _clamp_weight(
            cfg.initial_weight + cfg.boost_delta * max(0, len(backing_ids) - 1)
        )

        if len(active_now) >= max_active:
            # Bounded expansion: only displace the weakest active topic if strictly weaker.
            weakest = min(active_now, key=lambda e: (e["weight"], e["last_boosted_at"]))
            if candidate_weight <= weakest["weight"]:
                continue
            weakest["status"] = "decayed"

        existing = entries.get(slug)
        if existing is None:
            entries[slug] = {
                "topic": slug,
                "label": default_label_for_topic(slug),
                "status": "active",
                "weight": candidate_weight,
                "source_article_ids": list(dict.fromkeys(backing_ids))[:50],
                "promoted_at": ts,
                "last_boosted_at": ts,
                "removed_at": None,
            }
        else:
            existing["status"] = "active"
            existing["weight"] = candidate_weight
            existing["source_article_ids"] = list(dict.fromkeys(backing_ids))[:50]
            existing["last_boosted_at"] = ts
            existing["removed_at"] = None

        promoted_this_run += 1

    # Step 5: Enforce hard cap on active topics (in case max_active_topics was lowered).
    active_final = sorted(
        _active_entries(),
        key=lambda e: (e["weight"], e["last_boosted_at"]),
        reverse=True,
    )
    for overflow in active_final[max_active:]:
        overflow["status"] = "decayed"

    # Deterministic ordering: active (by weight desc), then decayed, then removed.
    status_rank = {"active": 0, "decayed": 1, "removed": 2}
    ordered_topics = sorted(
        entries.values(),
        key=lambda e: (status_rank.get(e["status"], 9), -float(e["weight"]), e["topic"]),
    )[:MAX_TRACKED_TOPICS]

    return {
        "schema_version": 1,
        "revision": max(1, prior_revision + 1),
        "updated_at": ts,
        "last_device_revision": max(prior_device_rev, device_rev),
        "max_active_topics": max_active,
        "max_new_per_run": max_new,
        "topics": ordered_topics,
    }
