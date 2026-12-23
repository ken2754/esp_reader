"""Stateless Google Cloud Storage (GCS) JSON store with optimistic concurrency.

Reads ``device_state.json``, ``topics_watch.json``, and prior ``digest_latest.json``
from a private GCS bucket, and writes updated ``digest_latest.json`` and
``topics_watch.json`` using GCS ``if_generation_match`` preconditions (auto-creating
objects cleanly with ``if_generation_match=0`` on first run).

Also provides :class:`LocalDirectoryStore` for offline ``--dry-run`` execution
and unit testing without live Google Cloud credentials.
"""

from __future__ import annotations

import hashlib
import json
import logging
import os
from abc import ABC, abstractmethod
from dataclasses import dataclass
from pathlib import Path
from typing import Any

logger = logging.getLogger(__name__)


class StorageConflictError(RuntimeError):
    """Raised when an optimistic concurrency check (generation, ETag, or revision) fails."""


@dataclass(frozen=True)
class VersionedDocument:
    """A JSON document loaded from storage alongside its concurrency metadata."""

    data: dict[str, Any]
    etag: str
    revision: int | None = None
    generation: int | None = None
    object_name: str | None = None


def _extract_revision(payload: dict[str, Any]) -> int | None:
    """Return the document's monotonic revision field, if present."""
    for key in ("revision", "device_revision"):
        val = payload.get(key)
        if isinstance(val, int) and not isinstance(val, bool):
            return val
    return None


def _compute_etag(raw_bytes: bytes) -> str:
    return hashlib.sha256(raw_bytes).hexdigest()[:16]


def _is_not_found_error(exc: Exception) -> bool:
    """Detect google.api_core.exceptions.NotFound without requiring hard import."""
    return getattr(exc, "code", None) == 404 or exc.__class__.__name__ == "NotFound"


def _is_precondition_failed_error(exc: Exception) -> bool:
    """Detect google.api_core.exceptions.PreconditionFailed (HTTP 412)."""
    return getattr(exc, "code", None) == 412 or exc.__class__.__name__ == "PreconditionFailed"


def _coerce_generation(value: Any) -> int | None:
    if isinstance(value, int) and not isinstance(value, bool):
        return value
    if isinstance(value, str) and value.isdigit():
        return int(value)
    return None


class StateStore(ABC):
    """Abstract storage interface for reading/writing versioned JSON files."""

    @abstractmethod
    def read_json(self, filename: str) -> VersionedDocument | None:
        """Read a JSON file, returning ``None`` if it does not exist yet."""

    @abstractmethod
    def write_json(
        self,
        filename: str,
        payload: dict[str, Any],
        expected_etag: str | None = None,
        expected_revision: int | None = None,
        expected_generation: int | None = None,
    ) -> VersionedDocument:
        """Write a JSON file with optimistic concurrency checks.

        Raises:
            StorageConflictError: If the remote object's current generation/ETag does
                not match the expected value, or if the revision is non-monotonic.
        """


class LocalDirectoryStore(StateStore):
    """Filesystem-backed :class:`StateStore` for ``--dry-run`` and offline unit tests."""

    def __init__(self, directory: str | Path) -> None:
        self.directory = Path(directory)
        self.directory.mkdir(parents=True, exist_ok=True)
        self._generations: dict[str, int] = {}

    def _path(self, filename: str) -> Path:
        return self.directory / filename

    def read_json(self, filename: str) -> VersionedDocument | None:
        path = self._path(filename)
        if not path.exists():
            return None
        raw = path.read_bytes()
        data = json.loads(raw.decode("utf-8"))
        gen = self._generations.get(filename)
        if gen is None:
            gen = 1
            self._generations[filename] = gen
        return VersionedDocument(
            data=data,
            etag=_compute_etag(raw),
            revision=_extract_revision(data),
            generation=gen,
            object_name=str(path),
        )

    def write_json(
        self,
        filename: str,
        payload: dict[str, Any],
        expected_etag: str | None = None,
        expected_revision: int | None = None,
        expected_generation: int | None = None,
    ) -> VersionedDocument:
        current = self.read_json(filename)
        new_rev = _extract_revision(payload)

        if current is not None:
            if expected_etag is not None and current.etag != expected_etag:
                raise StorageConflictError(
                    f"ETag conflict on {filename}: expected {expected_etag}, found {current.etag}"
                )
            if (
                expected_generation is not None
                and current.generation is not None
                and current.generation != expected_generation
            ):
                raise StorageConflictError(
                    f"Generation conflict on {filename}: "
                    f"expected {expected_generation}, found {current.generation}"
                )
            if (
                expected_revision is not None
                and current.revision is not None
                and current.revision != expected_revision
            ):
                raise StorageConflictError(
                    f"Revision conflict on {filename}: expected {expected_revision}, "
                    f"found {current.revision}"
                )
            if (
                new_rev is not None
                and current.revision is not None
                and new_rev <= current.revision
            ):
                raise StorageConflictError(
                    f"Non-monotonic revision on {filename}: new {new_rev} <= current {current.revision}"
                )
        else:
            if expected_etag is not None:
                raise StorageConflictError(
                    f"ETag conflict on {filename}: expected {expected_etag}, but file does not exist"
                )
            if expected_generation is not None and expected_generation != 0:
                raise StorageConflictError(
                    f"Generation conflict on {filename}: "
                    f"expected {expected_generation}, but file does not exist"
                )

        encoded = (json.dumps(payload, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
        path = self._path(filename)
        tmp_path = path.with_suffix(path.suffix + ".tmp")
        tmp_path.write_bytes(encoded)
        tmp_path.replace(path)

        next_gen = (current.generation + 1) if (current and current.generation is not None) else 1
        self._generations[filename] = next_gen

        return VersionedDocument(
            data=payload,
            etag=_compute_etag(encoded),
            revision=new_rev,
            generation=next_gen,
            object_name=str(path),
        )


class GCSStore(StateStore):
    """Google Cloud Storage :class:`StateStore` with ``if_generation_match`` concurrency."""

    def __init__(
        self,
        bucket_name: str | None = None,
        client: Any | None = None,
        prefix: str = "",
    ) -> None:
        self.bucket_name = (bucket_name or os.environ.get("GCS_BUCKET_NAME", "")).strip()
        if not self.bucket_name and client is None:
            raise ValueError(
                "GCS_BUCKET_NAME is required for GCSStore "
                "(set GCS_BUCKET_NAME env var or run with --dry-run)."
            )
        self.prefix = prefix.strip("/")
        self._client = client

    def _get_client(self) -> Any:
        if self._client is not None:
            return self._client
        # Lazy import keeps offline --dry-run and unit tests dependency-free.
        from google.cloud import storage  # type: ignore[import-not-found]

        self._client = storage.Client()
        return self._client

    def _object_name(self, filename: str) -> str:
        clean = filename.lstrip("/")
        if self.prefix:
            return f"{self.prefix}/{clean}"
        return clean

    def _get_blob(self, filename: str) -> Any:
        bucket = self._get_client().bucket(self.bucket_name)
        return bucket.blob(self._object_name(filename))

    def read_json(self, filename: str) -> VersionedDocument | None:
        blob = self._get_blob(filename)
        try:
            blob.reload()
            raw = blob.download_as_bytes()
        except Exception as exc:  # noqa: BLE001
            if _is_not_found_error(exc):
                return None
            raise

        if isinstance(raw, str):
            raw = raw.encode("utf-8")
        data = json.loads(raw.decode("utf-8"))
        generation = _coerce_generation(getattr(blob, "generation", None))
        raw_etag = getattr(blob, "etag", None)
        etag = str(raw_etag) if isinstance(raw_etag, str) and raw_etag else (
            str(generation) if generation is not None else _compute_etag(raw)
        )
        return VersionedDocument(
            data=data,
            etag=etag,
            revision=_extract_revision(data),
            generation=generation,
            object_name=self._object_name(filename),
        )

    def write_json(
        self,
        filename: str,
        payload: dict[str, Any],
        expected_etag: str | None = None,
        expected_revision: int | None = None,
        expected_generation: int | None = None,
    ) -> VersionedDocument:
        current = self.read_json(filename)
        new_rev = _extract_revision(payload)

        if current is not None:
            if expected_etag is not None and current.etag != expected_etag:
                raise StorageConflictError(
                    f"GCS ETag conflict on {filename}: "
                    f"expected {expected_etag}, found {current.etag}"
                )
            if (
                expected_generation is not None
                and current.generation is not None
                and current.generation != expected_generation
            ):
                raise StorageConflictError(
                    f"GCS generation conflict on {filename}: "
                    f"expected {expected_generation}, found {current.generation}"
                )
            if (
                expected_revision is not None
                and current.revision is not None
                and current.revision != expected_revision
            ):
                raise StorageConflictError(
                    f"GCS revision conflict on {filename}: "
                    f"expected {expected_revision}, found {current.revision}"
                )
            if (
                new_rev is not None
                and current.revision is not None
                and new_rev <= current.revision
            ):
                raise StorageConflictError(
                    f"Non-monotonic revision on {filename}: new {new_rev} <= current {current.revision}"
                )
            gen_match = (
                expected_generation
                if expected_generation is not None
                else current.generation
            )
        else:
            if expected_etag is not None:
                raise StorageConflictError(
                    f"GCS ETag conflict on {filename}: expected {expected_etag}, object missing"
                )
            if expected_generation is not None and expected_generation != 0:
                raise StorageConflictError(
                    f"GCS generation conflict on {filename}: "
                    f"expected {expected_generation}, object missing"
                )
            # Atomic first-run creation: succeed only if the object still does not exist.
            gen_match = 0

        encoded = (json.dumps(payload, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
        blob = self._get_blob(filename)

        upload_kwargs: dict[str, Any] = {
            "content_type": "application/json; charset=utf-8",
        }
        if gen_match is not None:
            upload_kwargs["if_generation_match"] = gen_match

        try:
            blob.upload_from_string(encoded, **upload_kwargs)
        except Exception as exc:  # noqa: BLE001
            if _is_precondition_failed_error(exc):
                raise StorageConflictError(
                    f"GCS if_generation_match={gen_match} precondition failed on {filename}: {exc}"
                ) from exc
            raise

        new_gen = _coerce_generation(getattr(blob, "generation", None))
        if new_gen is None:
            new_gen = (gen_match + 1) if isinstance(gen_match, int) else None
        raw_etag = getattr(blob, "etag", None)
        new_etag = str(raw_etag) if isinstance(raw_etag, str) and raw_etag else (
            str(new_gen) if new_gen is not None else _compute_etag(encoded)
        )
        return VersionedDocument(
            data=payload,
            etag=new_etag,
            revision=new_rev,
            generation=new_gen,
            object_name=self._object_name(filename),
        )
