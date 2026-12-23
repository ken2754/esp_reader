"""Minimal, stateless Cloud Run Sync API for the ESP32-S3 e-paper news reader.

Endpoints:
- GET  /healthz   (unauthenticated health check)
- GET  /v1/digest (Bearer-authenticated; ETag & since_revision conditional 304)
- PUT  /v1/state  (Bearer-authenticated; schema-validated + GCS optimistic locking)
"""

from __future__ import annotations

import hmac
import json
import os
from datetime import datetime
from typing import Annotated, Literal, Protocol

from fastapi import Depends, FastAPI, Header, HTTPException, Query, Response, status
from fastapi.responses import JSONResponse
from pydantic import BaseModel, ConfigDict, Field, field_validator

DIGEST_OBJECT_NAME = "digest_latest.json"
DEVICE_STATE_OBJECT_NAME = "device_state.json"

_EDITION_PATTERN = r"^[0-9]{4}-[0-9]{2}-[0-9]{2}(-[a-z0-9_]+)?$"
_ARTICLE_ID_PATTERN = r"^[a-zA-Z0-9_-]+$"

ArticleId = Annotated[
    str,
    Field(min_length=4, max_length=64, pattern=_ARTICLE_ID_PATTERN),
]


class GenerationConflictError(Exception):
    """Raised when an atomic GCS write fails its if_generation_match precondition."""


class StateStore(Protocol):
    """Storage abstraction for digest and device state JSON blobs."""

    def read_blob(self, name: str) -> tuple[bytes, int] | None:
        """Return (raw_bytes, generation) for ``name``, or None if missing."""

    def write_blob(
        self,
        name: str,
        data: bytes,
        content_type: str,
        if_generation_match: int,
    ) -> int:
        """Atomically write ``data`` if object generation matches ``if_generation_match``.

        Pass ``if_generation_match=0`` to require object creation (does not exist).
        Raises ``GenerationConflictError`` on generation mismatch.
        """


class GCSStateStore:
    """Google Cloud Storage implementation of StateStore using optimistic locking."""

    def __init__(self, bucket_name: str) -> None:
        if not bucket_name:
            raise ValueError("GCS_BUCKET_NAME must be a non-empty bucket name")
        self._bucket_name = bucket_name
        self._client = None

    def _get_bucket(self):
        if self._client is None:
            from google.cloud import storage  # lazy import for offline testability

            self._client = storage.Client()
        return self._client.bucket(self._bucket_name)

    def read_blob(self, name: str) -> tuple[bytes, int] | None:
        from google.api_core.exceptions import NotFound

        blob = self._get_bucket().blob(name)
        try:
            blob.reload()
            generation = int(blob.generation or 0)
            data = blob.download_as_bytes(if_generation_match=generation)
            return data, generation
        except NotFound:
            return None

    def write_blob(
        self,
        name: str,
        data: bytes,
        content_type: str,
        if_generation_match: int,
    ) -> int:
        from google.api_core.exceptions import PreconditionFailed

        blob = self._get_bucket().blob(name)
        try:
            blob.upload_from_string(
                data,
                content_type=content_type,
                if_generation_match=if_generation_match,
            )
            return int(blob.generation or (if_generation_match + 1))
        except PreconditionFailed as exc:
            raise GenerationConflictError(
                f"Generation mismatch writing {name} (expected {if_generation_match})"
            ) from exc


class InMemoryStateStore:
    """In-memory StateStore with exact if_generation_match semantics for unit tests."""

    def __init__(self, initial_blobs: dict[str, bytes] | None = None) -> None:
        self._blobs: dict[str, tuple[bytes, int]] = {}
        self._next_gen = 1
        if initial_blobs:
            for name, raw in initial_blobs.items():
                self._blobs[name] = (raw, self._next_gen)
                self._next_gen += 1

    def read_blob(self, name: str) -> tuple[bytes, int] | None:
        return self._blobs.get(name)

    def write_blob(
        self,
        name: str,
        data: bytes,
        content_type: str,  # noqa: ARG002
        if_generation_match: int,
    ) -> int:
        existing = self._blobs.get(name)
        current_gen = existing[1] if existing is not None else 0
        if current_gen != if_generation_match:
            raise GenerationConflictError(
                f"Generation mismatch writing {name}: expected {if_generation_match}, got {current_gen}"
            )
        new_gen = self._next_gen
        self._next_gen += 1
        self._blobs[name] = (data, new_gen)
        return new_gen


class DeviceStatePayload(BaseModel):
    """Pydantic model enforcing schemas/device_state.schema.json."""

    model_config = ConfigDict(extra="forbid")

    schema_version: Literal[1]
    edition: str = Field(min_length=10, max_length=64, pattern=_EDITION_PATTERN)
    device_revision: int = Field(ge=0)
    base_revision: int = Field(ge=0)
    updated_at: str
    starred_ids: list[ArticleId] = Field(max_length=200)
    read_ids: list[ArticleId] = Field(max_length=500)
    pref_orient: Literal["portrait", "landscape"]
    pref_font_scale: Literal[1, 2]

    @field_validator("schema_version", "device_revision", "base_revision", "pref_font_scale", mode="before")
    @classmethod
    def _reject_bool_and_non_int(cls, value: object) -> object:
        if isinstance(value, bool) or not isinstance(value, int):
            raise ValueError("must be an integer")
        return value

    @field_validator("updated_at")
    @classmethod
    def _validate_rfc3339(cls, value: str) -> str:
        try:
            parsed = datetime.fromisoformat(value.replace("Z", "+00:00"))
        except ValueError as exc:
            raise ValueError("updated_at must be a valid RFC 3339 timestamp") from exc
        if parsed.tzinfo is None:
            raise ValueError("updated_at must include a timezone offset or Z")
        return value

    @field_validator("starred_ids", "read_ids")
    @classmethod
    def _validate_unique_items(cls, value: list[str]) -> list[str]:
        if len(set(value)) != len(value):
            raise ValueError("items must be unique")
        return value


def _normalize_etag_token(token: str) -> str:
    token = token.strip()
    if token.startswith("W/"):
        return token[2:].strip()
    return token


def _if_none_match_matches(if_none_match: str | None, current_etag: str) -> bool:
    if not if_none_match:
        return False
    target = _normalize_etag_token(current_etag)
    for raw_part in if_none_match.split(","):
        part = raw_part.strip()
        if not part:
            continue
        if part == "*" or part == current_etag or _normalize_etag_token(part) == target:
            return True
    return False


def create_app(
    store: StateStore | None = None,
    api_token: str | None = None,
) -> FastAPI:
    """Create and configure the stateless Sync API FastAPI application."""
    application = FastAPI(
        title="E-Paper News Reader Sync API",
        version="1.0.0",
        docs_url=None,
        redoc_url=None,
        openapi_url=None,
    )

    cached_store: dict[str, StateStore | None] = {"instance": store}

    def get_store() -> StateStore:
        if cached_store["instance"] is None:
            bucket_name = os.environ.get("GCS_BUCKET_NAME", "").strip()
            if not bucket_name:
                raise HTTPException(
                    status_code=status.HTTP_503_SERVICE_UNAVAILABLE,
                    detail="GCS_BUCKET_NAME is not configured",
                )
            cached_store["instance"] = GCSStateStore(bucket_name)
        return cached_store["instance"]

    def require_device_auth(
        authorization: str | None = Header(default=None),
    ) -> None:
        expected = api_token if api_token is not None else os.environ.get("DEVICE_API_TOKEN", "")
        if not expected:
            raise HTTPException(
                status_code=status.HTTP_503_SERVICE_UNAVAILABLE,
                detail="DEVICE_API_TOKEN is not configured",
            )
        if not authorization:
            raise HTTPException(
                status_code=status.HTTP_401_UNAUTHORIZED,
                detail="Missing Authorization header",
                headers={"WWW-Authenticate": "Bearer"},
            )
        scheme, _, token = authorization.partition(" ")
        if scheme.lower() != "bearer" or not token or not hmac.compare_digest(token, expected):
            raise HTTPException(
                status_code=status.HTTP_401_UNAUTHORIZED,
                detail="Invalid bearer token",
                headers={"WWW-Authenticate": "Bearer"},
            )

    @application.get("/health")
    @application.get("/healthz")
    def healthz() -> dict[str, str]:
        return {"status": "ok"}

    @application.get("/v1/digest", dependencies=[Depends(require_device_auth)])
    def get_digest(
        since_revision: int | None = Query(default=None, ge=0),
        if_none_match: str | None = Header(default=None),
        active_store: StateStore = Depends(get_store),
    ) -> Response:
        blob = active_store.read_blob(DIGEST_OBJECT_NAME)
        if blob is None:
            raise HTTPException(
                status_code=status.HTTP_404_NOT_FOUND,
                detail="Digest not yet generated",
            )

        raw_bytes, _ = blob
        try:
            digest = json.loads(raw_bytes)
        except json.JSONDecodeError as exc:
            raise HTTPException(
                status_code=status.HTTP_500_INTERNAL_SERVER_ERROR,
                detail="Stored digest is invalid JSON",
            ) from exc

        revision = digest.get("revision") if isinstance(digest, dict) else None
        if isinstance(revision, bool) or not isinstance(revision, int):
            raise HTTPException(
                status_code=status.HTTP_500_INTERNAL_SERVER_ERROR,
                detail="Stored digest is missing integer revision",
            )

        etag = f'W/"rev-{revision}"'
        headers = {
            "ETag": etag,
            "Cache-Control": "no-store",
        }

        if (since_revision is not None and revision <= since_revision) or _if_none_match_matches(
            if_none_match, etag
        ):
            return Response(status_code=status.HTTP_304_NOT_MODIFIED, headers=headers)

        return Response(
            content=raw_bytes,
            status_code=status.HTTP_200_OK,
            media_type="application/json",
            headers=headers,
        )

    @application.put("/v1/state", dependencies=[Depends(require_device_auth)])
    def put_state(
        payload: DeviceStatePayload,
        active_store: StateStore = Depends(get_store),
    ) -> Response:
        existing_blob = active_store.read_blob(DEVICE_STATE_OBJECT_NAME)
        expected_generation = 0

        if existing_blob is not None:
            existing_bytes, expected_generation = existing_blob
            try:
                existing_state = json.loads(existing_bytes)
            except json.JSONDecodeError:
                existing_state = {}
            existing_rev = (
                existing_state.get("device_revision")
                if isinstance(existing_state, dict)
                else None
            )
            if (
                isinstance(existing_rev, int)
                and not isinstance(existing_rev, bool)
                and existing_rev > payload.device_revision
            ):
                return JSONResponse(
                    status_code=status.HTTP_409_CONFLICT,
                    content={
                        "detail": "Stale device_revision",
                        "current_revision": existing_rev,
                        "incoming_revision": payload.device_revision,
                    },
                )

        serialized = json.dumps(
            payload.model_dump(),
            ensure_ascii=False,
            separators=(",", ":"),
        ).encode("utf-8")

        try:
            active_store.write_blob(
                DEVICE_STATE_OBJECT_NAME,
                serialized,
                content_type="application/json",
                if_generation_match=expected_generation,
            )
        except GenerationConflictError:
            latest_rev: int | None = None
            latest_blob = active_store.read_blob(DEVICE_STATE_OBJECT_NAME)
            if latest_blob is not None:
                try:
                    latest_state = json.loads(latest_blob[0])
                    if isinstance(latest_state, dict) and isinstance(
                        latest_state.get("device_revision"), int
                    ):
                        latest_rev = latest_state["device_revision"]
                except json.JSONDecodeError:
                    latest_rev = None
            return JSONResponse(
                status_code=status.HTTP_409_CONFLICT,
                content={
                    "detail": "Concurrent state update conflict",
                    "current_revision": latest_rev,
                    "incoming_revision": payload.device_revision,
                },
            )

        return JSONResponse(
            status_code=status.HTTP_200_OK,
            content={
                "status": "ok",
                "device_revision": payload.device_revision,
            },
        )

    return application


app = create_app()
