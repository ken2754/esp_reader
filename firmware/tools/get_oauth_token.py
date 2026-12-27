#!/usr/bin/env python3
"""Obtain a Google OAuth2 refresh token for epaper-news-reader (stdlib only).

Place Google Cloud Console's Desktop OAuth client JSON as:
    firmware/tools/client_secret.json

Usage:
    python3 firmware/tools/get_oauth_token.py
    python3 firmware/tools/get_oauth_token.py --scope drive.file
    python3 firmware/tools/get_oauth_token.py --no-browser
"""

from __future__ import annotations

import argparse
import html
import http.server
import json
import secrets
import sys
import urllib.error
import urllib.parse
import urllib.request
import webbrowser
from pathlib import Path
from typing import Any

DEFAULT_AUTH_URI = "https://accounts.google.com/o/oauth2/v2/auth"
DEFAULT_TOKEN_URI = "https://oauth2.googleapis.com/token"

SCOPE_ALIASES = {
    "drive": "https://www.googleapis.com/auth/drive",
    "drive.file": "https://www.googleapis.com/auth/drive.file",
}


def load_client_config(path: Path) -> tuple[str, str, str, str]:
    if not path.is_file():
        raise FileNotFoundError(
            f"Client secret file not found: {path}\n"
            "Download the Desktop app OAuth client JSON from Google Cloud Console "
            "and save it as client_secret.json next to this script."
        )
    data: dict[str, Any] = json.loads(path.read_text(encoding="utf-8"))
    section = data.get("installed") or data.get("web")
    if not isinstance(section, dict):
        raise ValueError(
            "Invalid client_secret.json format: expected top-level 'installed' or 'web' object."
        )
    client_id = str(section.get("client_id", "")).strip()
    client_secret = str(section.get("client_secret", "")).strip()
    auth_uri = str(section.get("auth_uri") or DEFAULT_AUTH_URI).strip()
    token_uri = str(section.get("token_uri") or DEFAULT_TOKEN_URI).strip()
    if not client_id or not client_secret:
        raise ValueError("client_secret.json is missing 'client_id' or 'client_secret'.")
    return client_id, client_secret, auth_uri, token_uri


def resolve_scope(raw_scope: str) -> str:
    return SCOPE_ALIASES.get(raw_scope, raw_scope)


def wait_for_auth_code(
    auth_uri: str,
    client_id: str,
    scope: str,
    open_browser: bool,
) -> tuple[str, str]:
    expected_state = secrets.token_urlsafe(24)
    result: dict[str, str] = {}

    class CallbackHandler(http.server.BaseHTTPRequestHandler):
        def do_GET(self) -> None:  # noqa: N802
            parsed = urllib.parse.urlparse(self.path)
            if parsed.path != "/":
                self.send_response(404)
                self.end_headers()
                return

            params = urllib.parse.parse_qs(parsed.query)
            if "error" in params:
                result["error"] = params["error"][0]
                msg = f"Authorization failed: {html.escape(result['error'])}"
            elif params.get("state", [""])[0] != expected_state:
                result["error"] = "OAuth state mismatch"
                msg = "Authorization failed: state mismatch."
            elif "code" not in params:
                result["error"] = "Missing authorization code"
                msg = "Authorization failed: missing code."
            else:
                result["code"] = params["code"][0]
                msg = "Authorization succeeded. You can close this browser tab."

            body = (
                "<!doctype html><html><meta charset='utf-8'>"
                f"<body style='font-family:sans-serif;padding:2rem'><h2>{msg}</h2></body></html>"
            ).encode("utf-8")
            self.send_response(200 if "code" in result else 400)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, format: str, *args: Any) -> None:  # noqa: A002
            return

    with http.server.HTTPServer(("127.0.0.1", 0), CallbackHandler) as server:
        port = server.server_address[1]
        redirect_uri = f"http://127.0.0.1:{port}"
        query = urllib.parse.urlencode(
            {
                "client_id": client_id,
                "redirect_uri": redirect_uri,
                "response_type": "code",
                "scope": scope,
                "access_type": "offline",
                "prompt": "consent",
                "state": expected_state,
            }
        )
        auth_url = f"{auth_uri}?{query}"

        print("Open this URL in your browser to authorize Google Drive access:\n")
        print(f"  {auth_url}\n")
        if open_browser:
            webbrowser.open(auth_url)
        print(f"Waiting for callback on {redirect_uri} ...")

        while "code" not in result and "error" not in result:
            server.handle_request()

    if "error" in result:
        raise RuntimeError(result["error"])
    return result["code"], redirect_uri


def exchange_code_for_tokens(
    token_uri: str,
    client_id: str,
    client_secret: str,
    code: str,
    redirect_uri: str,
) -> dict[str, Any]:
    payload = urllib.parse.urlencode(
        {
            "client_id": client_id,
            "client_secret": client_secret,
            "code": code,
            "grant_type": "authorization_code",
            "redirect_uri": redirect_uri,
        }
    ).encode("utf-8")
    req = urllib.request.Request(
        token_uri,
        data=payload,
        headers={"Content-Type": "application/x-www-form-urlencoded"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=30) as resp:
            return json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        detail = exc.read().decode("utf-8", errors="replace")
        raise RuntimeError(f"Token exchange failed (HTTP {exc.code}): {detail}") from exc


def main() -> int:
    default_secret = Path(__file__).resolve().parent / "client_secret.json"
    parser = argparse.ArgumentParser(
        description="Obtain a Google OAuth2 refresh token for ESP32 NVS secrets."
    )
    parser.add_argument(
        "--client-secret",
        type=Path,
        default=default_secret,
        help=f"Path to client_secret.json (default: {default_secret})",
    )
    parser.add_argument(
        "--scope",
        default="drive",
        help="OAuth scope alias ('drive' or 'drive.file') or full scope URL (default: drive)",
    )
    parser.add_argument(
        "--no-browser",
        action="store_true",
        help="Print the authorization URL without trying to open a browser.",
    )
    args = parser.parse_args()

    try:
        client_id, client_secret, auth_uri, token_uri = load_client_config(args.client_secret)
        scope = resolve_scope(args.scope)
        code, redirect_uri = wait_for_auth_code(
            auth_uri=auth_uri,
            client_id=client_id,
            scope=scope,
            open_browser=not args.no_browser,
        )
        tokens = exchange_code_for_tokens(
            token_uri=token_uri,
            client_id=client_id,
            client_secret=client_secret,
            code=code,
            redirect_uri=redirect_uri,
        )
    except Exception as exc:  # noqa: BLE001
        print(f"Error: {exc}", file=sys.stderr)
        return 1

    refresh_token = tokens.get("refresh_token")
    if not refresh_token:
        print(
            "Error: Response did not contain 'refresh_token'. "
            "Ensure prompt=consent was used and try again.\n"
            f"Received keys: {sorted(tokens.keys())}",
            file=sys.stderr,
        )
        return 1

    print("\nSuccess! Copy these lines into firmware/nvs_secrets.csv:\n")
    print(f"oauth_cid,data,string,{client_id}")
    print(f"oauth_csec,data,string,{client_secret}")
    print(f"oauth_rtok,data,string,{refresh_token}")
    print("\n(Keep these values private and never commit them to Git.)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
