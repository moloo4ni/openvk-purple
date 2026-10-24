#!/usr/bin/env python3
"""Small mock OpenVK API server used by the manual and automated tests.

It deliberately never logs request bodies or Authorization header values.
"""

import argparse
import json
import os
import sys
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

TOKEN = "test-access-token-42"
USER_ID = 42

PROFILE = {
    "id": USER_ID,
    "first_name": "Alice",
    "last_name": "Tester",
    "screen_name": "alice",
    "photo_100": "https://example.invalid/photo_100.jpg",
    "photo_200": "https://example.invalid/photo_200.jpg",
    "online": 1,
}


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "OpenVkMock/1.0"

    def log_message(self, fmt, *args):
        # Keep the default access log quiet; write our own safe log instead.
        pass

    def _log(self, kind, detail=""):
        path = self.path.split("?", 1)[0]
        with open(self.server.log_path, "a", encoding="utf-8") as log:
            log.write(f"{time.time():.3f} {kind} {path} {detail}\n")

    def _send(self, status, body, content_type):
        if isinstance(body, str):
            body = body.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def _json(self, status, payload):
        self._send(status, json.dumps(payload), "application/json; charset=utf-8")

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0") or "0")
        raw = self.rfile.read(length)
        try:
            form = urllib.parse.parse_qs(raw.decode("utf-8"), keep_blank_values=True)
        except UnicodeDecodeError:
            form = {}

        auth = self.headers.get("Authorization", "")
        bearer = auth[7:].strip() if auth.lower().startswith("bearer ") else ""
        keys = ",".join(sorted(form.keys()))
        self._log("POST", f"form_keys={keys} bearer={'yes' if bearer else 'no'}")

        if self.path.split("?", 1)[0] == "/token":
            self._token(form)
        elif self.path.split("?", 1)[0] == "/method/users.get":
            self._users_get(bearer)
        else:
            self._json(404, {"error": {"error_code": 3, "error_msg": "Unknown method passed."}})

    def _token(self, form):
        username = form.get("username", [""])[0]
        password = form.get("password", [""])[0]
        code = form.get("code", [None])[0]

        if username == "timeout":
            time.sleep(45)
            return

        if username == "html":
            self._send(500, "<html><body>proxy error</body></html>", "text/html")
            return

        if username == "badjson":
            self._send(200, "this is not json", "text/plain")
            return

        if username == "alice" and password == "secret":
            if self.server.require_2fa:
                if code is None:
                    self._json(
                        401,
                        {
                            "error": "need_validation",
                            "error_description": "use app code",
                            "validation_type": "2fa_app",
                            "validation_sid": "2fa_42_test",
                            "phone_mask": "+000 ** *** 000",
                            "validation_resend": "nowhere",
                        },
                    )
                    return
                if code != "123456":
                    self._json(
                        400,
                        {
                            "error": {
                                "error_code": 28,
                                "error_msg": "Invalid 2FA code",
                                "error_description": "Invalid 2FA code",
                            }
                        },
                    )
                    return

            self._json(
                200,
                {
                    "access_token": TOKEN,
                    "user_id": USER_ID,
                    "expires_in": 0,
                },
            )
            return

        self._json(
            400,
            {
                "error": {
                    "error_code": 28,
                    "error_msg": "Invalid username or password",
                    "error_description": "Invalid username or password",
                }
            },
        )

    def _users_get(self, bearer):
        if bearer == TOKEN:
            self._json(200, {"response": [PROFILE]})
            return

        if bearer == "token-html":
            self._send(500, "<html><body>proxy error</body></html>", "text/html")
            return

        if bearer == "token-badjson":
            self._send(200, "this is not json", "text/plain")
            return

        if bearer == "token-im-disabled":
            self._json(
                200,
                {
                    "error": {
                        "error_code": 0,
                        "error_msg": "IM Service is disabled",
                    }
                },
            )
            return

        self._json(
            401,
            {
                "error": {
                    "error_code": 5,
                    "error_msg": "User authorization failed: invalid access_token.",
                }
            },
        )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=int(os.environ.get("MOCK_PORT", "18080")))
    parser.add_argument("--log", default=os.environ.get("MOCK_LOG", "/tmp/openvk-mock.log"))
    parser.add_argument("--2fa", action="store_true", dest="require_2fa",
                        default=os.environ.get("MOCK_2FA") == "1")
    args = parser.parse_args()

    open(args.log, "a", encoding="utf-8").close()

    server = ThreadingHTTPServer((args.host, args.port), Handler)
    server.log_path = args.log
    server.require_2fa = args.require_2fa
    print(f"mock OpenVK API on http://{args.host}:{args.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
