#!/usr/bin/env python3
"""Automated tests for the mock OpenVK server's URL handling.

The mock server binds a socket on one address (the bind host) but tells
about *different* URLs in its API responses: the long-poll `server` field
and the avatar/photo URLs must point to an "advertised base URL" that the
client can actually reach.  This matters when the Windows 7 VM connects to
the Linux host: binding 0.0.0.0 and advertising 127.0.0.1 would advertise
the VM's own loopback and the plugin could never reach the host.

All network traffic in this test stays on 127.0.0.1.  The advertised values
use documentation-reserved addresses (192.0.2.0/24, RFC 5737) and are never
connected to.
"""

import importlib.util
import json
import subprocess
import sys
import tempfile
import threading
import unittest
import urllib.request
from http.server import ThreadingHTTPServer
from pathlib import Path

MOCK_SERVER = Path(__file__).with_name("mock-server.py")
TOKEN = "test-access-token-42"


def load_mock_server():
    """Import tests/mock-server.py (the filename has a dash)."""
    spec = importlib.util.spec_from_file_location("mock_server_under_test", MOCK_SERVER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class AdvertisedBaseURLTests(unittest.TestCase):
    """Unit tests for the bind/advertised URL resolution helper."""

    def test_loopback_default_is_bound_host(self):
        mock = load_mock_server()
        self.assertEqual(
            mock.advertised_base_url("127.0.0.1", 18080),
            "http://127.0.0.1:18080",
        )

    def test_explicit_host_default_advertises_that_host(self):
        mock = load_mock_server()
        self.assertEqual(
            mock.advertised_base_url("192.168.1.5", 18080),
            "http://192.168.1.5:18080",
        )

    def test_port_is_respected(self):
        mock = load_mock_server()
        self.assertEqual(
            mock.advertised_base_url("127.0.0.1", 18123),
            "http://127.0.0.1:18123",
        )

    def test_wildcard_ipv4_without_advertise_is_refused(self):
        mock = load_mock_server()
        with self.assertRaises(ValueError) as ctx:
            mock.advertised_base_url("0.0.0.0", 18080)
        self.assertIn("advertise", str(ctx.exception).lower())

    def test_wildcard_ipv6_without_advertise_is_refused(self):
        mock = load_mock_server()
        with self.assertRaises(ValueError) as ctx:
            mock.advertised_base_url("::", 18080)
        self.assertIn("advertise", str(ctx.exception).lower())

    def test_advertised_url_overrides_bound_host(self):
        mock = load_mock_server()
        self.assertEqual(
            mock.advertised_base_url("0.0.0.0", 18080, "http://192.0.2.10:18081"),
            "http://192.0.2.10:18081",
        )

    def test_advertise_wins_over_concrete_host_too(self):
        mock = load_mock_server()
        self.assertEqual(
            mock.advertised_base_url("127.0.0.1", 18080, "http://192.0.2.10:18081"),
            "http://192.0.2.10:18081",
        )

    def test_advertised_trailing_slash_is_normalized(self):
        mock = load_mock_server()
        self.assertEqual(
            mock.advertised_base_url("0.0.0.0", 18080, "http://192.0.2.10:18080/"),
            "http://192.0.2.10:18080",
        )

    def test_advertise_without_scheme_is_refused(self):
        mock = load_mock_server()
        with self.assertRaises(ValueError):
            mock.advertised_base_url("0.0.0.0", 18080, "192.168.1.5:18080")


class ParseArgsTests(unittest.TestCase):
    """The --advertise option must exist and be reachable from the CLI."""

    def test_advertise_argument_is_parsed(self):
        mock = load_mock_server()
        args = mock.parse_args(["--advertise", "http://192.0.2.10:18081"])
        self.assertEqual(args.advertise, "http://192.0.2.10:18081")

    def test_advertise_default_is_none(self):
        mock = load_mock_server()
        args = mock.parse_args([])
        self.assertIsNone(args.advertise)


class ServerEndpointTests(unittest.TestCase):
    """Integration over loopback: response URLs must use the advertised base.

    The server socket is bound to 127.0.0.1 while the advertised base URL
    points to a documentation-reserved address the test never contacts.
    """

    def setUp(self):
        self.mock = load_mock_server()
        self.log_file = tempfile.NamedTemporaryFile(
            prefix="openvk-mock-test-", suffix=".log", delete=True
        )
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), self.mock.Handler)
        self.server.log_path = self.log_file.name
        self.server.require_2fa = False
        self.server.presence = "none"
        self.server.longpoll_count = 0
        self.server.chat_title = "Test chat"
        self.server.chat_left = False
        # Bind is loopback; advertised is a NAT-test address (never dialed).
        self.advertised = "http://192.0.2.10:18081"
        self.server.base_url = self.mock.advertised_base_url(
            "0.0.0.0", 18081, self.advertised
        )
        self.thread = threading.Thread(
            target=self.server.serve_forever, daemon=True
        )
        self.thread.start()

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)
        self.log_file.close()

    def _url(self, path):
        host, port = self.server.server_address[:2]
        return f"http://{host}:{port}{path}"

    def _post(self, path, data=b""):
        request = urllib.request.Request(
            self._url(path),
            data=data,
            headers={"Authorization": f"Bearer {TOKEN}"},
            method="POST",
        )
        with urllib.request.urlopen(request, timeout=10) as response:
            return json.loads(response.read().decode("utf-8"))

    def test_longpoll_server_url_is_advertised(self):
        payload = self._post("/method/messages.getLongPollServer")
        self.assertEqual(
            payload["response"]["server"], f"{self.advertised}/nim"
        )

    def test_users_get_avatar_url_is_advertised(self):
        payload = self._post("/method/users.get")
        profile = payload["response"][0]
        self.assertTrue(profile["photo_100"].startswith(self.advertised + "/"))
        self.assertEqual(
            profile["photo_100"], f"{self.advertised}/avatar/42.png?v=2"
        )

    def test_conversations_avatar_urls_are_advertised(self):
        payload = self._post(
            "/method/messages.getConversations", b"offset=0&extended=1"
        )
        response = payload["response"]
        for profile in response["profiles"]:
            self.assertTrue(profile["photo_100"].startswith(self.advertised + "/"))
        for group in response["groups"]:
            self.assertTrue(group["photo_100"].startswith(self.advertised + "/"))
        chat = next(item["conversation"] for item in response["items"]
                    if item["conversation"]["peer"]["type"] == "chat")
        self.assertEqual(chat["chat_settings"]["photo_100"],
                         f"{self.advertised}/avatar/123.png?v=2")
        self.assertEqual(chat["chat_settings"]["photo"]["photo_200"],
                         chat["chat_settings"]["photo_200"])

    def test_members_chat_photo_is_advertised(self):
        payload = self._post("/method/messages.getConversationMembers",
                             b"peer_id=2000000123&extended=1")
        settings = payload["response"]["chat_settings"]
        self.assertEqual(settings["photo_100"],
                         f"{self.advertised}/avatar/123.png?v=2")
        self.assertEqual(settings["photo"], {
            key: settings[key] for key in ("photo_50", "photo_100", "photo_200")
        })
        with urllib.request.urlopen(self._url("/avatar/123.png"), timeout=10) as response:
            self.assertEqual(response.read(), self.mock.TEST_AVATAR_PNG)

    def test_bound_loopback_still_serves_traffic(self):
        # The bind side must keep working independently of the advertised
        # URL: the requests above already went to 127.0.0.1, prove it once
        # via the plain avatar endpoint.
        with urllib.request.urlopen(
            self._url("/avatar/42.png"), timeout=10
        ) as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(response.headers["Content-Type"], "image/png")


class CommandLineTests(unittest.TestCase):
    """The real CLI must refuse a wildcard bind without an advertised URL."""

    def test_wildcard_without_advertise_exits_with_error(self):
        try:
            proc = subprocess.run(
                [
                    sys.executable,
                    str(MOCK_SERVER),
                    "--host",
                    "0.0.0.0",
                    "--port",
                    "0",
                ],
                capture_output=True,
                text=True,
                timeout=10,
            )
        except subprocess.TimeoutExpired:
            self.fail(
                "mock-server started serving on a wildcard bind without an "
                "advertised URL; it must refuse to start instead"
            )
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("advertise", (proc.stderr + proc.stdout).lower())

    def test_loopback_still_allowed_without_advertise(self):
        # Legacy single-machine use must keep working.
        try:
            proc = subprocess.Popen(
                [
                    sys.executable,
                    str(MOCK_SERVER),
                    "--host",
                    "127.0.0.1",
                    "--port",
                    "0",
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
        except OSError as exc:
            self.fail(f"failed to launch mock-server: {exc}")
        try:
            line = proc.stdout.readline()
            self.assertIn("127.0.0.1", line)
            self.assertIn("http://127.0.0.1", line)
        finally:
            proc.stdout.close()
            proc.stderr.close()
            proc.terminate()
            proc.wait(timeout=10)


if __name__ == "__main__":
    unittest.main()
