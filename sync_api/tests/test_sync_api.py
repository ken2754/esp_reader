"""Unit tests for the stateless Cloud Run Sync API (sync_api/src/app.py)."""

from __future__ import annotations

import asyncio
import json
import sys
import unittest
from dataclasses import dataclass
from pathlib import Path
from typing import Any
from urllib.parse import urlsplit

SYNC_API_ROOT = Path(__file__).resolve().parents[1]
if str(SYNC_API_ROOT) not in sys.path:
    sys.path.insert(0, str(SYNC_API_ROOT))

from src.app import (  # noqa: E402
    DEVICE_STATE_OBJECT_NAME,
    DIGEST_OBJECT_NAME,
    GenerationConflictError,
    InMemoryStateStore,
    create_app,
)


@dataclass
class ASGIResponse:
    status_code: int
    headers: dict[str, str]
    body: bytes

    def json(self) -> Any:
        return json.loads(self.body.decode("utf-8"))


class ASGITestClient:
    """Minimal zero-dependency ASGI client for FastAPI unittest suites."""

    def __init__(self, app) -> None:
        self._app = app

    def request(
        self,
        method: str,
        url: str,
        *,
        headers: dict[str, str] | None = None,
        json_body: Any = None,
        raw_body: bytes | None = None,
    ) -> ASGIResponse:
        return asyncio.run(
            self._request_async(
                method,
                url,
                headers=headers,
                json_body=json_body,
                raw_body=raw_body,
            )
        )

    async def _request_async(
        self,
        method: str,
        url: str,
        *,
        headers: dict[str, str] | None = None,
        json_body: Any = None,
        raw_body: bytes | None = None,
    ) -> ASGIResponse:
        parsed = urlsplit(url)
        body = raw_body if raw_body is not None else b""
        req_headers: list[tuple[bytes, bytes]] = []
        if json_body is not None:
            body = json.dumps(json_body).encode("utf-8")
            req_headers.append((b"content-type", b"application/json"))
        if headers:
            for key, value in headers.items():
                req_headers.append((key.lower().encode("latin-1"), value.encode("latin-1")))
        req_headers.append((b"content-length", str(len(body)).encode("latin-1")))

        scope = {
            "type": "http",
            "asgi": {"version": "3.0"},
            "http_version": "1.1",
            "method": method.upper(),
            "scheme": "http",
            "path": parsed.path,
            "raw_path": parsed.path.encode("ascii"),
            "query_string": parsed.query.encode("ascii"),
            "headers": req_headers,
            "client": ("127.0.0.1", 12345),
            "server": ("testserver", 80),
        }

        sent = False
        status_code = 500
        resp_headers: dict[str, str] = {}
        chunks: list[bytes] = []

        async def receive() -> dict[str, Any]:
            nonlocal sent
            if not sent:
                sent = True
                return {"type": "http.request", "body": body, "more_body": False}
            return {"type": "http.disconnect"}

        async def send(message: dict[str, Any]) -> None:
            nonlocal status_code
            if message["type"] == "http.response.start":
                status_code = message["status"]
                for k, v in message.get("headers", []):
                    resp_headers[k.decode("latin-1").lower()] = v.decode("latin-1")
            elif message["type"] == "http.response.body":
                chunks.append(message.get("body", b""))

        await self._app(scope, receive, send)
        return ASGIResponse(status_code=status_code, headers=resp_headers, body=b"".join(chunks))

    def get(self, url: str, *, headers: dict[str, str] | None = None) -> ASGIResponse:
        return self.request("GET", url, headers=headers)

    def put(
        self,
        url: str,
        *,
        headers: dict[str, str] | None = None,
        json_body: Any = None,
        raw_body: bytes | None = None,
    ) -> ASGIResponse:
        return self.request("PUT", url, headers=headers, json_body=json_body, raw_body=raw_body)


def _sample_digest(revision: int = 42) -> bytes:
    payload = {
        "schema_version": 1,
        "edition": "2026-12-23-morning",
        "generated_at": "2026-12-23T06:00:00Z",
        "revision": revision,
        "articles": [],
    }
    return json.dumps(payload, ensure_ascii=False).encode("utf-8")


def _sample_state(device_revision: int = 7, base_revision: int = 5) -> dict[str, Any]:
    return {
        "schema_version": 1,
        "edition": "2026-12-23-morning",
        "device_revision": device_revision,
        "base_revision": base_revision,
        "updated_at": "2026-12-23T08:15:30Z",
        "starred_ids": ["20261223-news-001", "20261223-news-002"],
        "read_ids": ["20261223-news-001", "20261223-news-002", "20261223-news-003"],
        "pref_orient": "portrait",
        "pref_font_scale": 1,
    }


class TestSyncAPI(unittest.TestCase):
    TOKEN = "super-secret-device-token-123"

    def _make_client(
        self,
        initial_blobs: dict[str, bytes] | None = None,
        api_token: str | None = TOKEN,
    ) -> tuple[ASGITestClient, InMemoryStateStore]:
        store = InMemoryStateStore(initial_blobs=initial_blobs)
        app = create_app(store=store, api_token=api_token)
        return ASGITestClient(app), store

    def _auth_headers(self, token: str | None = None) -> dict[str, str]:
        return {"Authorization": f"Bearer {token or self.TOKEN}"}

    # --- /healthz ---

    def test_healthz_unauthenticated(self) -> None:
        client, _ = self._make_client()
        resp = client.get("/healthz")
        self.assertEqual(resp.status_code, 200)
        self.assertEqual(resp.json(), {"status": "ok"})

    # --- Auth ---

    def test_auth_missing_header_returns_401(self) -> None:
        client, _ = self._make_client({DIGEST_OBJECT_NAME: _sample_digest()})
        resp = client.get("/v1/digest")
        self.assertEqual(resp.status_code, 401)
        self.assertEqual(resp.headers.get("www-authenticate"), "Bearer")

        resp_put = client.put("/v1/state", json_body=_sample_state())
        self.assertEqual(resp_put.status_code, 401)

    def test_auth_wrong_token_and_scheme_return_401(self) -> None:
        client, _ = self._make_client({DIGEST_OBJECT_NAME: _sample_digest()})

        wrong_token = client.get("/v1/digest", headers={"Authorization": "Bearer wrong-token"})
        self.assertEqual(wrong_token.status_code, 401)

        wrong_scheme = client.get("/v1/digest", headers={"Authorization": f"Basic {self.TOKEN}"})
        self.assertEqual(wrong_scheme.status_code, 401)

    def test_auth_valid_token_returns_200(self) -> None:
        client, _ = self._make_client({DIGEST_OBJECT_NAME: _sample_digest(12)})
        resp = client.get("/v1/digest", headers=self._auth_headers())
        self.assertEqual(resp.status_code, 200)
        self.assertEqual(resp.json()["revision"], 12)

    def test_auth_empty_server_token_fails_closed(self) -> None:
        client, _ = self._make_client({DIGEST_OBJECT_NAME: _sample_digest()}, api_token="")
        resp = client.get("/v1/digest", headers={"Authorization": "Bearer "})
        self.assertEqual(resp.status_code, 503)

    # --- GET /v1/digest ---

    def test_get_digest_404_when_not_generated(self) -> None:
        client, _ = self._make_client()
        resp = client.get("/v1/digest", headers=self._auth_headers())
        self.assertEqual(resp.status_code, 404)

    def test_get_digest_200_raw_json_etag_and_cache_control(self) -> None:
        raw = _sample_digest(42)
        client, _ = self._make_client({DIGEST_OBJECT_NAME: raw})
        resp = client.get("/v1/digest", headers=self._auth_headers())
        self.assertEqual(resp.status_code, 200)
        self.assertEqual(resp.body, raw)
        self.assertEqual(resp.headers.get("etag"), 'W/"rev-42"')
        self.assertEqual(resp.headers.get("cache-control"), "no-store")
        self.assertIn("application/json", resp.headers.get("content-type", ""))

    def test_get_digest_since_revision_304_and_200(self) -> None:
        client, _ = self._make_client({DIGEST_OBJECT_NAME: _sample_digest(42)})

        # Equal revision -> 304
        resp_eq = client.get("/v1/digest?since_revision=42", headers=self._auth_headers())
        self.assertEqual(resp_eq.status_code, 304)
        self.assertEqual(resp_eq.headers.get("etag"), 'W/"rev-42"')
        self.assertEqual(resp_eq.body, b"")

        # Higher since_revision -> 304
        resp_gt = client.get("/v1/digest?since_revision=50", headers=self._auth_headers())
        self.assertEqual(resp_gt.status_code, 304)
        self.assertEqual(resp_gt.headers.get("etag"), 'W/"rev-42"')

        # Older since_revision -> 200
        resp_lt = client.get("/v1/digest?since_revision=41", headers=self._auth_headers())
        self.assertEqual(resp_lt.status_code, 200)
        self.assertEqual(resp_lt.json()["revision"], 42)

    def test_get_digest_if_none_match_304_and_200(self) -> None:
        client, _ = self._make_client({DIGEST_OBJECT_NAME: _sample_digest(42)})

        headers_match = {**self._auth_headers(), "If-None-Match": 'W/"rev-42"'}
        resp_304 = client.get("/v1/digest", headers=headers_match)
        self.assertEqual(resp_304.status_code, 304)
        self.assertEqual(resp_304.headers.get("etag"), 'W/"rev-42"')
        self.assertEqual(resp_304.body, b"")

        headers_miss = {**self._auth_headers(), "If-None-Match": 'W/"rev-41"'}
        resp_200 = client.get("/v1/digest", headers=headers_miss)
        self.assertEqual(resp_200.status_code, 200)
        self.assertEqual(resp_200.json()["revision"], 42)

    # --- PUT /v1/state ---

    def test_put_state_200_creates_and_updates_atomically(self) -> None:
        client, store = self._make_client()

        state1 = _sample_state(device_revision=7, base_revision=5)
        resp1 = client.put("/v1/state", headers=self._auth_headers(), json_body=state1)
        self.assertEqual(resp1.status_code, 200)
        self.assertEqual(resp1.json(), {"status": "ok", "device_revision": 7})

        stored = store.read_blob(DEVICE_STATE_OBJECT_NAME)
        self.assertIsNotNone(stored)
        assert stored is not None
        self.assertEqual(json.loads(stored[0])["device_revision"], 7)

        state2 = _sample_state(device_revision=8, base_revision=7)
        state2["pref_orient"] = "landscape"
        state2["pref_font_scale"] = 2
        resp2 = client.put("/v1/state", headers=self._auth_headers(), json_body=state2)
        self.assertEqual(resp2.status_code, 200)
        self.assertEqual(resp2.json(), {"status": "ok", "device_revision": 8})

        stored2 = store.read_blob(DEVICE_STATE_OBJECT_NAME)
        assert stored2 is not None
        self.assertGreater(stored2[1], stored[1])
        self.assertEqual(json.loads(stored2[0])["pref_orient"], "landscape")
        self.assertEqual(json.loads(stored2[0])["pref_font_scale"], 2)

    def test_put_state_stale_revision_returns_409(self) -> None:
        existing = json.dumps(_sample_state(device_revision=10, base_revision=9)).encode("utf-8")
        client, store = self._make_client({DEVICE_STATE_OBJECT_NAME: existing})

        stale = _sample_state(device_revision=9, base_revision=8)
        resp = client.put("/v1/state", headers=self._auth_headers(), json_body=stale)
        self.assertEqual(resp.status_code, 409)
        body = resp.json()
        self.assertEqual(body["current_revision"], 10)
        self.assertEqual(body["incoming_revision"], 9)

        # Stored state remains untouched.
        stored = store.read_blob(DEVICE_STATE_OBJECT_NAME)
        assert stored is not None
        self.assertEqual(json.loads(stored[0])["device_revision"], 10)

    def test_put_state_concurrent_generation_conflict_returns_409(self) -> None:
        class RacingStore(InMemoryStateStore):
            def write_blob(self, name, data, content_type, if_generation_match):
                raise GenerationConflictError("simulated race")

        existing = json.dumps(_sample_state(device_revision=5, base_revision=4)).encode("utf-8")
        store = RacingStore({DEVICE_STATE_OBJECT_NAME: existing})
        client = ASGITestClient(create_app(store=store, api_token=self.TOKEN))

        resp = client.put(
            "/v1/state",
            headers=self._auth_headers(),
            json_body=_sample_state(device_revision=6, base_revision=5),
        )
        self.assertEqual(resp.status_code, 409)
        self.assertEqual(resp.json()["current_revision"], 5)

    def test_put_state_invalid_payloads_return_422(self) -> None:
        client, _ = self._make_client()

        invalid_cases: list[tuple[str, dict[str, Any]]] = [
            ("wrong schema_version", {**_sample_state(), "schema_version": 2}),
            ("bool schema_version", {**_sample_state(), "schema_version": True}),
            ("negative device_revision", {**_sample_state(), "device_revision": -1}),
            ("negative base_revision", {**_sample_state(), "base_revision": -1}),
            ("invalid pref_orient", {**_sample_state(), "pref_orient": "inverted"}),
            ("invalid pref_font_scale", {**_sample_state(), "pref_font_scale": 3}),
            ("bool pref_font_scale", {**_sample_state(), "pref_font_scale": True}),
            ("duplicate starred_ids", {**_sample_state(), "starred_ids": ["art-0001", "art-0001"]}),
            ("bad article id chars", {**_sample_state(), "read_ids": ["bad/id!"]}),
            ("extra property", {**_sample_state(), "unexpected": "nope"}),
            ("naive updated_at", {**_sample_state(), "updated_at": "2026-12-23T08:15:30"}),
        ]

        for label, payload in invalid_cases:
            with self.subTest(case=label):
                resp = client.put("/v1/state", headers=self._auth_headers(), json_body=payload)
                self.assertIn(resp.status_code, (400, 422), f"Expected 400/422 for {label}")

        # Malformed JSON body
        bad_json = client.put(
            "/v1/state",
            headers={**self._auth_headers(), "Content-Type": "application/json"},
            raw_body=b"{not-valid-json",
        )
        self.assertIn(bad_json.status_code, (400, 422))


if __name__ == "__main__":
    unittest.main()
