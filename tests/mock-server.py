#!/usr/bin/env python3
"""Small mock OpenVK API server used by the manual and automated tests.

The server binds a socket on one address (``--host``) but hands out a
different "advertised base URL" to its clients: the long-poll ``server``
field and all avatar/photo URLs point to ``--advertise`` when it is set.
This matters when a Windows VM runs the plugin and connects to the Linux
host: a wildcard bind with a 127.0.0.1 base URL would advertise the VM's
own loopback and no request would ever reach the host.

It deliberately never logs request bodies or Authorization header values.
"""

import argparse
import base64
import json
import os
import sys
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
    2000000123: [
        {"id": 3000, "date": 1700000010, "out": 1, "from_id": USER_ID,
         "text": "Hi chat", "read_state": 1},
        {"id": 3001, "date": 1700000011, "out": 0, "from_id": 7,
         "text": "Hello from chat", "read_state": 0},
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


def chat_photo(base_url):
    photo = {f"photo_{size}": f"{base_url}/avatar/{CHAT_ID}.png?v=2"
             for size in (50, 100, 200)}
    return {**photo, "photo": photo}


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
        query = urllib.parse.parse_qs(parsed.query, keep_blank_values=True)
        # The plugin sends POST parameters in the form body; accept legacy
        # query parameters too so every handler still sees one map.
        params = dict(query)
        params.update(form)
        keys = ",".join(sorted(params.keys()))
        self._log("POST", f"form_keys={keys} bearer={'yes' if bearer else 'no'}")

        if parsed.path == "/token":
            self._token(params)
        elif parsed.path == "/method/users.get":
            self._users_get(bearer)
        elif parsed.path == "/method/messages.getConversations":
            self._conversations(bearer, params)
        elif parsed.path == "/method/messages.getLongPollServer":
            self._longpoll_server(bearer)
        elif parsed.path == "/method/messages.getHistory":
            self._history(bearer, params)
        elif parsed.path == "/method/messages.getById":
            self._by_id(bearer, params)
        elif parsed.path == "/method/messages.send":
            self._send_message(bearer, params)
        elif parsed.path == "/method/messages.markAsRead":
            self._mark_read(bearer, params)
        elif parsed.path == "/method/messages.getConversationMembers":
            self._conversation_members(bearer, params)
        elif parsed.path == "/method/messages.removeChatUser":
            self._remove_chat_user(bearer, params)
        elif parsed.path == "/method/messages.addChatUser":
            self._add_chat_user(bearer, params)
        elif parsed.path == "/method/messages.editChat":
            self._edit_chat(bearer, params)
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

        if user_id not in (USER_ID, 7, 8, COMMUNITY_ID, CHAT_ID):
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
                        "title": self.server.chat_title,
                        "members_count": 2,
                        **chat_photo(self.server.base_url),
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

    def _by_id(self, bearer, form):
        if bearer != TOKEN:
            self._json(401, {"error": {"error_code": 5, "error_msg": "bad token"}})
            return
        raw_ids = form.get("message_ids", [""])[0]
        ids = [int(x) for x in raw_ids.split(",") if x.strip().isdigit()]
        items = []
        for peer_id, msgs in MESSAGES.items():
            for msg in msgs:
                if msg["id"] in ids:
                    items.append({"id": msg["id"], "peer_id": peer_id, "from_id": msg["from_id"],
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
        peer_key = peer_id if peer_id != 0 else 7
        if peer_key < 0:
            peer_key = -peer_key
        MESSAGES.setdefault(peer_key, []).append(
            {"id": mid, "date": int(time.time()), "out": 1,
             "from_id": USER_ID, "text": message, "read_state": 1})
        self._json(200, {"response": mid})

    def _mark_read(self, bearer, form):
        if bearer != TOKEN:
            self._json(401, {"error": {"error_code": 5, "error_msg": "bad token"}})
            return
        self._json(200, {"response": 1})



    def _conversation_members(self, bearer, form):
        if bearer != TOKEN:
            self._json(401, {"error": {"error_code": 5, "error_msg": "bad token"}})
            return
        try:
            peer_id = int(form.get("peer_id", ["0"])[0])
        except ValueError:
            peer_id = 0
        # The real server refuses the member listing once the account has
        # left the chat (error 917), while past members keep history access.
        if peer_id == 2000000000 + CHAT_ID and self.server.chat_left:
            self._json(200, {"error": {"error_code": 917,
                                       "error_msg": "You don't have access to this chat"}})
            return
        profiles = [self._profile(), user_profile(7, "Bob", "Online", "bob_online", 1, self.server.base_url),
                    user_profile(8, "Carol", "Offline", "carol_offline", 0, self.server.base_url)]
        if self.server.chat_left:
            items = []
        else:
            items = [{"member_id": USER_ID}, {"member_id": 7}, {"member_id": 8}]
        self._json(200, {
            "response": {
                "count": len(items),
                "items": items,
                "profiles": profiles,
                "groups": [],
                "chat_settings": {
                    "title": self.server.chat_title,
                    "members_count": 3,
                    **chat_photo(self.server.base_url),
                    "admin_ids": [USER_ID],
                    "members": [USER_ID, 7, 8],
                },
            }
        })



    def _remove_chat_user(self, bearer, form):
        if bearer != TOKEN:
            self._json(401, {"error": {"error_code": 5, "error_msg": "bad token"}})
            return
        if "chat_id" not in form or "user_id" not in form:
            self._json(200, {"error": {"error_code": 100,
                                       "error_msg": "chat_id and user_id are required"}})
            return
        try:
            user_id = int(form["user_id"][0])
        except ValueError:
            user_id = 0
        # A self-leave removes the account from the chat: the member
        # listing starts refusing access, but the history stays readable,
        # matching the real OpenVK IM behaviour.
        if user_id == USER_ID:
            self.server.chat_left = True
        self._json(200, {"response": 1})

    def _add_chat_user(self, bearer, form):
        if bearer != TOKEN:
            self._json(401, {"error": {"error_code": 5, "error_msg": "bad token"}})
            return
        if "chat_id" not in form or "user_id" not in form:
            self._json(200, {"error": {"error_code": 100,
                                       "error_msg": "chat_id and user_id are required"}})
            return
        self._json(200, {"response": 1})

    def _edit_chat(self, bearer, form):
        if bearer != TOKEN:
            self._json(401, {"error": {"error_code": 5, "error_msg": "bad token"}})
            return
        title = form.get("title", [""])[0]
        if title:
            self.server.chat_title = title
        self._json(200, {"response": 1})


    def _longpoll(self, query):
        if query.get("key", [""])[0] != LONGPOLL_KEY:
            self._json(200, {"failed": 2})
            return

        global NEXT_MESSAGE_ID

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
            NEXT_MESSAGE_ID += 1
            incoming_id = NEXT_MESSAGE_ID
            MESSAGES.setdefault(7, []).append({"id": incoming_id, "date": int(time.time()),
                                             "out": 0, "from_id": 7,
                                             "text": "Incoming from mock", "read_state": 0})
            updates.append([4, incoming_id, 0, 7, int(time.time()), "", "Incoming from mock", {"from": 7, "conversation_message_id": incoming_id}])
        elif self.server.longpoll_count == 2:
            # Title change.  The real service reports the chat with the full
            # peer id (2000000000 + chat_id).
            self.server.chat_title = "Updated chat"
            updates.append([51, 2000000000 + CHAT_ID, 0])
        elif self.server.longpoll_count == 3:
            # A group-chat message for a chat whose window may be closed.
            NEXT_MESSAGE_ID += 1
            chat_msg_id = NEXT_MESSAGE_ID
            MESSAGES.setdefault(2000000000 + CHAT_ID, []).append(
                {"id": chat_msg_id, "date": int(time.time()), "out": 0,
                 "from_id": 7, "text": "Incoming from the mock chat",
                 "read_state": 0})
            updates.append([4, chat_msg_id, 1, 2000000000 + CHAT_ID,
                            int(time.time()), "", "Incoming from the mock chat",
                            {"from": 7, "conversation_message_id": chat_msg_id}])
        elif self.server.longpoll_count == 4:
            # A title-edit action message: the real service reports member and
            # title changes as ordinary message events with source_act.
            NEXT_MESSAGE_ID += 1
            action_id = NEXT_MESSAGE_ID
            self.server.chat_title = "Renamed chat"
            updates.append([4, action_id, 1, 2000000000 + CHAT_ID,
                            int(time.time()), "",
                            "changed conversation title to «Renamed chat»",
                            {"from": 7, "source_act": "chat_title_update",
                             "source_mid": "7"}])
        elif self.server.longpoll_count == 5 and self.server.chat_left:
            # The kick notification for the account itself, delivered after
            # the account left: the window must turn read-only.
            NEXT_MESSAGE_ID += 1
            kick_id = NEXT_MESSAGE_ID
            updates.append([4, kick_id, 1, 2000000000 + CHAT_ID,
                            int(time.time()), "", "kicked user 42",
                            {"from": 7, "source_act": "chat_kick_user",
                             "source_mid": "42"}])
        elif self.server.longpoll_count == 6:
            # Own message "sent from the web client": every client of the
            # same account receives its own messages back through long
            # poll, with the outbox flag set and the random_id of the
            # client that sent it (here a value the plugin never issued).
            # This is the M4 sync repro: the message must appear in the
            # already open u7 window as the user's own outgoing text.
            NEXT_MESSAGE_ID += 1
            web_id = NEXT_MESSAGE_ID
            MESSAGES.setdefault(7, []).append(
                {"id": web_id, "date": int(time.time()),
                 "out": 1, "from_id": USER_ID,
                 "text": "Sent from the web client", "read_state": 1})
            updates.append(
                [4, web_id, 2, 7, int(time.time()), "",
                 "Sent from the web client",
                 {"from": USER_ID, "conversation_message_id": web_id},
                 333333306])
        elif self.server.longpoll_count == 7:
            # Same repro for a group chat: the own web message must land
            # in an open #chat123 window exactly once.
            NEXT_MESSAGE_ID += 1
            web_chat_id = NEXT_MESSAGE_ID
            MESSAGES.setdefault(2000000000 + CHAT_ID, []).append(
                {"id": web_chat_id, "date": int(time.time()),
                 "out": 1, "from_id": USER_ID,
                 "text": "Sent from the web chat", "read_state": 1})
            updates.append(
                [4, web_chat_id, 18, 2000000000 + CHAT_ID, int(time.time()),
                 "", "Sent from the web chat",
                 {"from": USER_ID, "conversation_message_id": web_chat_id},
                 333333307])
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


def advertised_base_url(host, port, advertise=None):
    """Return the base URL reported to clients in API responses.

    The bind host (where the socket listens) and the advertised base URL
    (what clients connect to, as returned by ``messages.getLongPollServer``
    and the profile photo URLs) are two independent things.

    - Without ``advertise`` the bound host itself is used: this keeps the
      single-machine loopback startup identical to earlier behaviour.
    - A wildcard bind (``0.0.0.0``, ``::``) matches every interface, so no
      single host address can be derived from it.  Advertising 127.0.0.1
      behind a wildcard bind silently breaks every non-local client, so
      the call is refused instead: the caller must pass a concrete,
      reachable ``advertise`` URL.
    """
    if advertise:
        base = advertise.strip().rstrip("/")
        if not base.startswith(("http://", "https://")):
            raise ValueError(
                "advertised base URL must start with http:// or https://, "
                f"got: {advertise!r}"
            )
        return base

    if host in ("0.0.0.0", "::"):
        raise ValueError(
            f"bind host {host!r} listens on every interface, but the base "
            "URL returned to clients (long-poll server and avatars) must be "
            "a concrete reachable address. Pass --advertise BASE_URL, for "
            "example --advertise http://192.168.1.5:18080 for a Windows VM "
            "on the LAN."
        )

    return f"http://{host}:{port}"


def parse_args(argv=None):
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=int(os.environ.get("MOCK_PORT", "18080")))
    parser.add_argument("--log", default=os.environ.get("MOCK_LOG", "/tmp/openvk-mock.log"))
    parser.add_argument("--2fa", action="store_true", dest="require_2fa",
                        default=os.environ.get("MOCK_2FA") == "1")
    parser.add_argument("--presence", choices=("online", "offline", "none"),
                        default=os.environ.get("MOCK_PRESENCE", "online"))
    parser.add_argument("--advertise", metavar="BASE_URL",
                        default=os.environ.get("MOCK_ADVERTISE"),
                        help=(
                            "base URL returned to clients in API responses "
                            "(long-poll server, avatar links). Default: "
                            "http://HOST:PORT. Required when --host is a "
                            "wildcard address (0.0.0.0 or ::), because a "
                            "wildcard bind has no single reachable address "
                            "to advertise. Example for a Windows VM: "
                            "--advertise http://192.168.1.5:18080"
                        ))
    return parser.parse_args(argv)


def main():
    args = parse_args()

    try:
        base_url = advertised_base_url(args.host, args.port, args.advertise)
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        raise SystemExit(2)

    open(args.log, "a", encoding="utf-8").close()

    server = ThreadingHTTPServer((args.host, args.port), Handler)
    server.log_path = args.log
    server.require_2fa = args.require_2fa
    server.presence = args.presence
    server.longpoll_count = 0
    server.chat_title = "Test chat"
    server.chat_left = False
    server.base_url = base_url
    print(
        f"mock OpenVK API on http://{args.host}:{args.port}, "
        f"advertising {base_url}",
        flush=True,
    )
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
