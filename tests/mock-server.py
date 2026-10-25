#!/usr/bin/env python3
"""Small mock OpenVK API server used by the manual and automated tests.

It deliberately never logs request bodies or Authorization header values.
"""

import argparse
import base64
import json
import os
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

TOKEN = "test-access-token-42"
LONGPOLL_KEY = "lp-key-42"
USER_ID = 42
CHAT_ID = 123
NEXT_MESSAGE_ID = 2000
MESSAGES = {
    7: [
        {"id": 1000, "date": 1699999999, "out": 1, "from_id": USER_ID,
         "text": "Hi Bob", "read_state": 1},
        {"id": 1001, "date": 1700000000, "out": 0, "from_id": 7,
         "text": "Hello from Bob", "read_state": 0},
    ],
}
COMMUNITY_ID = 456

TEST_AVATAR_PNG = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAABAAAAAQEAIAAADAAbR1AAAAIGNIUk0AAHomAAC"
    "AhAAA+gAAAIDoAAB1MAAA6mAAADqYAAAXcJy6UTwAAAAGYktHRP///////wlY99wA"
    "AAAHdElNRQfqChkJHTNTx6R1AAAAJXRFWHRkYXRlOmNyZWF0ZQAyMDI2LTEwLTI1"
    "VDA5OjI5OjUxKzAwOjAweBTX1gAAACV0RVh0ZGF0ZTptb2RpZnkAMjAyNi0xMC0y"
    "NVQwOToyOTo1MSswMDowMAlJb2oAAAAodEVYdGRhdGU6dGltZXN0YW1wADIwMjYt"
    "MTAtMjVUMDk6Mjk6NTErMDA6MDBeXE61AAABDElEQVQ4y2PU02tru3ePgWaAiXZG"
    "jygLrEqVbnBZLwyITZGquLi+MlVRZqFOrL9UsVWs0ikuc/x6GfFHcoWZ20zh35Gz"
    "jR/wqeFSs7zhrP6nex3rd0W8ZSTBBxDX4TcaAiIbjC/yKVmlKJ3jsiDBgvRz1q0C"
    "NsSHdfpl6w5s6nFaYFAkw8O+jHgLDGbJKLOvJcGCC5OefPsZRbwFF3KfPPwZSoIF"
    "Mw2PVn84SrwFM7WPln84TIIFxxbcM/l2YnnSWblPt/Abvbz8rNanu8em39P/dpwE"
    "CyCg4+yuzLesmfNWRr+UvFD65OnPMIbrDC8Yfl2IeHL1Z2Bm98qAl2IdO3bFvsVp"
    "DuNoYUcIAADqLWf3GSidewAAAABJRU5ErkJggg=="
)


def user_profile(user_id, first_name, last_name, screen_name, online, base_url):
    return {
        "id": user_id,
        "first_name": first_name,
        "last_name": last_name,
        "screen_name": screen_name,
        "photo_100": f"{base_url}/avatar/{user_id}.png?v=2",
        "photo_200": f"{base_url}/avatar/{user_id}.png?v=2",
        "online": online,
    }


def community_profile(base_url):
    return {
        "id": COMMUNITY_ID,
        "name": "Test community",
        "screen_name": "test_community",
        "photo_100": f"{base_url}/avatar/{COMMUNITY_ID}.png?v=2",
        "photo_200": f"{base_url}/avatar/{COMMUNITY_ID}.png?v=2",
        "is_member": 1,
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

    def do_GET(self):
        parsed = urllib.parse.urlsplit(self.path)
        self._log("GET", "")

        if parsed.path == "/nim":
            self._longpoll(urllib.parse.parse_qs(parsed.query))
        elif parsed.path.startswith("/avatar/"):
            self._avatar(parsed.path)
        else:
            self._send(404, "not found", "text/plain")

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0") or "0")
        raw = self.rfile.read(length)
        try:
            form = urllib.parse.parse_qs(raw.decode("utf-8"), keep_blank_values=True)
        except UnicodeDecodeError:
            form = {}

        auth = self.headers.get("Authorization", "")
        bearer = auth[7:].strip() if auth.lower().startswith("bearer ") else ""
        parsed = urllib.parse.urlsplit(self.path)
        query = urllib.parse.parse_qs(parsed.query)
        keys = ",".join(sorted(form.keys()))
        self._log("POST", f"form_keys={keys} bearer={'yes' if bearer else 'no'}")

        if parsed.path == "/token":
            self._token(form)
        elif parsed.path == "/method/users.get":
            self._users_get(bearer)
        elif parsed.path == "/method/messages.getConversations":
            self._conversations(bearer, query)
        elif parsed.path == "/method/messages.getLongPollServer":
            self._longpoll_server(bearer)
        elif parsed.path == "/method/messages.getHistory":
            self._history(bearer, form)
        elif parsed.path == "/method/messages.getById":
            self._by_id(bearer, form, query)
        elif parsed.path == "/method/messages.send":
            self._send_message(bearer, form)
        elif parsed.path == "/method/messages.markAsRead":
            self._mark_read(bearer, form)
        else:
            self._json(404, {"error": {"error_code": 3, "error_msg": "Unknown method passed."}})

    def _profile(self):
        return user_profile(
            USER_ID, "Alice", "Tester", "alice", 1, self.server.base_url
        )

    def _avatar(self, path):
        try:
            user_id = int(path.rsplit("/", 1)[-1].split(".", 1)[0])
        except ValueError:
            self._send(404, "not found", "text/plain")
            return

        if user_id not in (USER_ID, 7, 8, COMMUNITY_ID):
            self._send(404, "not found", "text/plain")
            return

        self._send(200, TEST_AVATAR_PNG, "image/png")

    def _conversations(self, bearer, query):
        if bearer != TOKEN:
            self._json(
                401,
                {
                    "error": {
                        "error_code": 5,
                        "error_msg": "User authorization failed: invalid access_token.",
                    }
                },
            )
            return

        try:
            offset = int(query.get("offset", ["0"])[0])
        except ValueError:
            offset = 0

        user_online = 0 if self.server.presence == "online" else 1
        profiles = [
            self._profile(),
            user_profile(7, "Bob", "Online", "bob_online", user_online,
                         self.server.base_url),
            user_profile(8, "Carol", "Offline", "carol_offline", 0,
                         self.server.base_url),
        ]
        groups = [community_profile(self.server.base_url)]
        items = [
            {
                "conversation": {
                    "peer": {"id": 7, "type": "user"},
                    "last_message_id": 1001,
                    "unread_count": 1,
                },
                "last_message": {
                    "id": 1001,
                    "date": 1700000000,
                    "out": 0,
                    "read_state": 0,
                    "body": "Hello from Bob",
                },
            },
            {
                "conversation": {
                    "peer": {"id": -COMMUNITY_ID, "type": "group"},
                    "last_message_id": 1002,
                },
                "last_message": {
                    "id": 1002,
                    "date": 1700000001,
                    "out": 0,
                    "read_state": 0,
                    "body": "Community post",
                },
            },
            {
                "conversation": {
                    "peer": {"id": 2000000000 + CHAT_ID, "type": "chat"},
                    "chat_settings": {
                        "title": "Test chat",
                        "members_count": 2,
                    },
                    "last_message_id": 1003,
                },
                "last_message": {
                    "id": 1003,
                    "date": 1700000002,
                    "out": 0,
                    "read_state": 0,
                    "body": "Hello from the chat",
                },
            },
            {
                "conversation": {
                    "peer": {"id": 8, "type": "user"},
                    "last_message_id": 1004,
                },
                "last_message": {
                    "id": 1004,
                    "date": 1700000003,
                    "out": 0,
                    "read_state": 0,
                    "body": "Hello from Carol",
                },
            },
        ]

        if offset >= len(items):
            page = []
        else:
            page = items[offset:]

        self._json(
            200,
            {
                "response": {
                    "count": len(items),
                    "items": page,
                    "profiles": profiles,
                    "groups": groups,
                }
            },
        )

    def _longpoll_server(self, bearer):
        if bearer != TOKEN:
            self._json(
                401,
                {
                    "error": {
                        "error_code": 5,
                        "error_msg": "User authorization failed: invalid access_token.",
                    }
                },
            )
            return

        self._json(
            200,
            {
                "response": {
                    "server": f"{self.server.base_url}/nim",
                    "key": LONGPOLL_KEY,
                    "ts": 1000,
                    "pts": 2000,
                }
            },
        )


    def _history(self, bearer, form):
        if bearer != TOKEN:
            self._json(401, {"error": {"error_code": 5, "error_msg": "bad token"}})
            return
        try:
            peer_id = int(form.get("peer_id", ["0"])[0])
        except ValueError:
            peer_id = 0
        if peer_id < 0:
            peer_id = -peer_id
        items = MESSAGES.get(peer_id, [])
        profiles = [self._profile(), user_profile(7, "Bob", "Online", "bob_online", 1, self.server.base_url)]
        groups = [community_profile(self.server.base_url)]
        self._json(200, {"response": {"count": len(items), "items": items,
                                      "profiles": profiles, "groups": groups}})

    def _by_id(self, bearer, form, query):
        if bearer != TOKEN:
            self._json(401, {"error": {"error_code": 5, "error_msg": "bad token"}})
            return
        raw_ids = form.get("message_ids", [""])[0]
        ids = [int(x) for x in raw_ids.split(",") if x.strip().isdigit()]
        items = []
        for peer_id, msgs in MESSAGES.items():
            for msg in msgs:
                if msg["id"] in ids:
                    item = dict(msg)
                    item["peer_id"] = peer_id if peer_id > 0 else -peer_id
                    # normalize peer for community? keep 7 for tests
                    items.append({"id": msg["id"], "peer_id": 7, "from_id": msg["from_id"],
                                  "out": msg["out"], "date": msg["date"],
                                  "text": msg["text"], "conversation_message_id": msg["id"]})
        profiles = [self._profile(), user_profile(7, "Bob", "Online", "bob_online", 1, self.server.base_url)]
        groups = [community_profile(self.server.base_url)]
        self._json(200, {"response": {"count": len(items), "items": items,
                                      "profiles": profiles, "groups": groups}})

    def _send_message(self, bearer, form):
        global NEXT_MESSAGE_ID
        if bearer != TOKEN:
            self._json(401, {"error": {"error_code": 5, "error_msg": "bad token"}})
            return
        try:
            peer_id = int(form.get("peer_id", ["0"])[0])
        except ValueError:
            peer_id = 0
        message = form.get("message", [""])[0]
        NEXT_MESSAGE_ID += 1
        mid = NEXT_MESSAGE_ID
        MESSAGES.setdefault(7, []).append({"id": mid, "date": int(time.time()),
                                           "out": 1, "from_id": USER_ID,
                                           "text": message, "read_state": 1})
        self._json(200, {"response": mid})

    def _mark_read(self, bearer, form):
        if bearer != TOKEN:
            self._json(401, {"error": {"error_code": 5, "error_msg": "bad token"}})
            return
        self._json(200, {"response": 1})


    def _longpoll(self, query):
        if query.get("key", [""])[0] != LONGPOLL_KEY:
            self._json(200, {"failed": 2})
            return

        try:
            ts = int(query.get("ts", ["0"])[0])
        except ValueError:
            ts = 0

        updates = []
        if self.server.longpoll_count == 0:
            if self.server.presence == "online":
                updates.append([8, 7, 0])
            elif self.server.presence == "offline":
                updates.append([9, 7, 0, int(time.time())])
        elif self.server.longpoll_count == 1:
            global NEXT_MESSAGE_ID
            NEXT_MESSAGE_ID += 1
            incoming_id = NEXT_MESSAGE_ID
            MESSAGES.setdefault(7, []).append({"id": incoming_id, "date": int(time.time()),
                                             "out": 0, "from_id": 7,
                                             "text": "Incoming from mock", "read_state": 0})
            updates.append([4, incoming_id, 0, 7, int(time.time()), "", "Incoming from mock", {"from": 7, "conversation_message_id": incoming_id}])
        self.server.longpoll_count += 1

        if not updates:
            # Real long-poll servers hold the request open; do the same so
            # the client does not spin through empty responses.
            time.sleep(2)

        self._json(200, {"ts": ts + 1, "updates": updates})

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
            self._json(200, {"response": [self._profile()]})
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
    parser.add_argument("--presence", choices=("online", "offline", "none"),
                        default=os.environ.get("MOCK_PRESENCE", "online"))
    args = parser.parse_args()

    open(args.log, "a", encoding="utf-8").close()

    server = ThreadingHTTPServer((args.host, args.port), Handler)
    server.log_path = args.log
    server.require_2fa = args.require_2fa
    server.presence = args.presence
    server.longpoll_count = 0
    browser_host = "127.0.0.1" if args.host == "0.0.0.0" else args.host
    server.base_url = f"http://{browser_host}:{args.port}"
    print(f"mock OpenVK API on http://{args.host}:{args.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
