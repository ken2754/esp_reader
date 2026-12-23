"""Stateless Google Drive JSON storage client with optimistic concurrency.

Reads ``device_state.json``, ``topics_watch.json``, and prior ``digest_latest.json``
from a single dedicated Google Drive folder, and writes updated
``digest_latest.json`` and ``topics_watch.json`` with ETag / revision checks.

Also provides :class:`LocalDirectoryStore` for offline ``--dry-run`` execution
and unit testing without live Google Cloud / Drive credentials.
"""

from __future__ import annotations

import hashlib
import io
import json
import logging
import os
from abc import ABC, abstractmethod
from dataclasses import dataclass
from pathlib import Path
from typing import Any

logger = logging.getLogger(__name__)

# TODO(drive-scope): Confirm least-privilege Drive OAuth scope for your deployment:
# - Use 'https://www.googleapis.com/auth/drive.file' if both the ESP32 device and
#   this batch job share the same OAuth app and only access app-created files.
# - Use 'https://www.googleapis.com/auth/drive' ONLY if a Service Account must read
#   device_state.json uploaded by a separate user OAuth token inside the shared folder.
DRIVE_SCOPES: tuple[str, ...] = ("https://www.googleapis.com/auth/drive.file",)


class StorageConflictError(RuntimeError):
    """Raised when an optimistic concurrency check (ETag or revision) fails."""


@dataclass(frozen=True)
class VersionedDocument:
    """A JSON document loaded from storage alongside its concurrency metadata."""

    data: dict[str, Any]
    etag: str
    revision: int | None = None
    file_id: str | None = None


def _extract_revision(payload: dict[str, Any]) -> int | None:
    """Return the document's monotonic revision field, if present."""
    for key in ("revision", "device_revision"):
        val = payload.get(key)
        if isinstance(val, int) and not isinstance(val, bool):
            return val
    return None


def _compute_etag(raw_bytes: bytes) -> str:
    return hashlib.sha256(raw_bytes).hexdigest()[:16]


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
    ) -> VersionedDocument:
        """Write a JSON file with optimistic concurrency checks.

        Raises:
            StorageConflictError: If the remote file's current ETag does not match
                ``expected_etag``, or if the remote file's revision is newer than
                ``expected_revision`` (or >= the new payload's revision).
        """


class LocalDirectoryStore(StateStore):
    """Filesystem-backed :class:`StateStore` for ``--dry-run`` and offline unit tests."""

    def __init__(self, directory: str | Path) -> None:
        self.directory = Path(directory)
        self.directory.mkdir(parents=True, exist_ok=True)

    def _path(self, filename: str) -> Path:
        return self.directory / filename

    def read_json(self, filename: str) -> VersionedDocument | None:
        path = self._path(filename)
        if not path.exists():
            return None
        raw = path.read_bytes()
        data = json.loads(raw.decode("utf-8"))
        return VersionedDocument(
            data=data,
            etag=_compute_etag(raw),
            revision=_extract_revision(data),
            file_id=str(path),
        )

    def write_json(
        self,
        filename: str,
        payload: dict[str, Any],
        expected_etag: str | None = None,
        expected_revision: int | None = None,
    ) -> VersionedDocument:
        current = self.read_json(filename)
        new_rev = _extract_revision(payload)

        if current is not None:
            if expected_etag is not None and current.etag != expected_etag:
                raise StorageConflictError(
                    f"ETag conflict on {filename}: expected {expected_etag}, found {current.etag}"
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
        elif expected_etag is not None:
            raise StorageConflictError(
                f"ETag conflict on {filename}: expected {expected_etag}, but file does not exist"
            )

        encoded = (json.dumps(payload, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
        path = self._path(filename)
        tmp_path = path.with_suffix(path.suffix + ".tmp")
        tmp_path.write_bytes(encoded)
        tmp_path.replace(path)

        return VersionedDocument(
            data=payload,
            etag=_compute_etag(encoded),
            revision=new_rev,
            file_id=str(path),
        )


class GoogleDriveStore(StateStore):
    """Google Drive v3 :class:`StateStore` scoped to a single dedicated folder.

    Configuration TODOs:
    - TODO(drive-folder-id): Set ``DRIVE_FOLDER_ID`` env var to the dedicated Drive folder ID.
    - TODO(drive-auth): Wire either:
      1. Application Default Credentials (Service Account shared on ``DRIVE_FOLDER_ID``), or
      2. Restricted User OAuth2 refresh token JSON via Secret Manager
         (``DRIVE_OAUTH_TOKEN_JSON``).
    - TODO(drive-scope): Verify ``DRIVE_SCOPES`` matches your chosen auth model.
    """

    def __init__(
        self,
        folder_id: str | None = None,
        service: Any | None = None,
        scopes: tuple[str, ...] = DRIVE_SCOPES,
    ) -> None:
        self.folder_id = folder_id or os.environ.get("DRIVE_FOLDER_ID", "").strip()
        if not self.folder_id and service is None:
            raise ValueError(
                "DRIVE_FOLDER_ID is required for GoogleDriveStore "
                "(TODO: set DRIVE_FOLDER_ID env var or run with --dry-run)."
            )
        self.scopes = scopes
        self._service = service

    def _get_service(self) -> Any:
        if self._service is not None:
            return self._service

        # Lazy imports keep offline --dry-run / tests dependency-free.
        import google.auth  # type: ignore[import-not-found]
        from googleapiclient.discovery import build  # type: ignore[import-not-found]

        # TODO(drive-auth): If using a user OAuth2 refresh token from Secret Manager
        # instead of Service Account ADC, construct google.oauth2.credentials.Credentials
        # from the secret JSON here.
        creds, _ = google.auth.default(scopes=list(self.scopes))
        self._service = build("drive", "v3", credentials=creds, cache_discovery=False)
        return self._service

    def _find_file_meta(self, filename: str) -> dict[str, Any] | None:
        service = self._get_service()
        safe_name = filename.replace("'", "\\'")
        query = f"name = '{safe_name}' and '{self.folder_id}' in parents and trashed = false"
        resp = (
            service.files()
            .list(
                q=query,
                spaces="drive",
                fields="files(id, name, version, md5Checksum, modifiedTime)",
                pageSize=2,
            )
            .execute()
        )
        files = resp.get("files", [])
        if not files:
            return None
        return files[0]

    def read_json(self, filename: str) -> VersionedDocument | None:
        meta = self._find_file_meta(filename)
        if meta is None:
            return None

        service = self._get_service()
        raw = service.files().get_media(fileId=meta["id"]).execute()
        if isinstance(raw, str):
            raw = raw.encode("utf-8")
        data = json.loads(raw.decode("utf-8"))
        etag = str(meta.get("version") or meta.get("md5Checksum") or _compute_etag(raw))
        return VersionedDocument(
            data=data,
            etag=etag,
            revision=_extract_revision(data),
            file_id=str(meta["id"]),
        )

    def write_json(
        self,
        filename: str,
        payload: dict[str, Any],
        expected_etag: str | None = None,
        expected_revision: int | None = None,
    ) -> VersionedDocument:
        from googleapiclient.http import MediaIoBaseUpload  # type: ignore[import-not-found]

        current = self.read_json(filename)
        new_rev = _extract_revision(payload)

        if current is not None:
            if expected_etag is not None and current.etag != expected_etag:
                raise StorageConflictError(
                    f"Drive ETag/version conflict on {filename}: "
                    f"expected {expected_etag}, found {current.etag}"
                )
            if (
                expected_revision is not None
                and current.revision is not None
                and current.revision != expected_revision
            ):
                raise StorageConflictError(
                    f"Drive revision conflict on {filename}: "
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
        elif expected_etag is not None:
            raise StorageConflictError(
                f"Drive ETag conflict on {filename}: expected {expected_etag}, file missing"
            )

        encoded = (json.dumps(payload, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
        media = MediaIoBaseUpload(io.BytesIO(encoded), mimetype="application/json", resumable=False)
        service = self._get_service()

        if current is not None and current.file_id:
            req = service.files().update(
                fileId=current.file_id,
                media_body=media,
                fields="id, version, md5Checksum",
            )
            # Send HTTP If-Match header when an ETag/version was supplied.
            if expected_etag is not None and hasattr(req, "headers"):
                req.headers["If-Match"] = expected_etag
            updated = req.execute()
        else:
            body = {"name": filename, "parents": [self.folder_id]}
            updated = (
                service.files()
                .create(body=body, media_body=media, fields="id, version, md5Checksum")
                .execute()
            )

        new_etag = str(updated.get("version") or updated.get("md5Checksum") or _compute_etag(encoded))
        return VersionedDocument(
            data=payload,
            etag=new_etag,
            revision=new_rev,
            file_id=str(updated.get("id", "")),
        )
