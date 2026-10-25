# Tests

M1 and M2 have two kinds of tests: unit tests for the pure helpers, and manual
Pidgin tests against a local mock OpenVK server. Neither needs a real OpenVK
account.

## Unit tests

```sh
meson test -C build --print-errorlogs
```

The test binaries are built into `build/`:

- `test-json` checks cJSON parsing, the `response` / `error` envelopes,
  `need_validation`, top-level error fields, invalid JSON, HTML detection, and
  numeric helpers.
- `test-api` checks API base normalization, invalid hosts and ports, API version
  validation, local-host detection, and the generic API method URL.
- `test-peers` checks user and community name mapping and parsing:
  `u<id>` / `club<id>`, valid IDs, invalid names, and aliases.

All three tests are registered with Meson, so `meson test` runs them together.

## Mock OpenVK server

Start the server on the loopback interface:

```sh
python3 tests/mock-server.py --port 18080 --presence online
```

For the 2FA flow:

```sh
python3 tests/mock-server.py --port 18080 --2fa
```

Options:

- `--host` — bind address, default `127.0.0.1`
- `--port` — port, default `18080`; also `MOCK_PORT`
- `--log` — log file, default `/tmp/openvk-mock.log`; also `MOCK_LOG`
- `--2fa` — require a two-factor code; also `MOCK_2FA=1`
- `--presence online|offline|none` — long-poll presence event, default
  `online`; also `MOCK_PRESENCE`

`--presence online` starts user 7 offline and sends event 8 (online) on the first
long-poll request. `--presence offline` starts user 7 online and sends event 9
(offline). `--presence none` sends no presence event. Each mock server process
sends the event once; restart it to repeat the check.

Do not bind the mock server to a public interface. It accepts fixed test
credentials and is not a real OpenVK instance.

The log contains only:

```text
timestamp POST /token form_keys=... bearer=yes|no
timestamp POST /method/users.get form_keys=... bearer=yes|no
timestamp POST /method/messages.getConversations form_keys=... bearer=yes|no
timestamp POST /method/messages.getLongPollServer form_keys=... bearer=yes|no
timestamp GET
```

It never logs form values, the password, the 2FA code, the token, the
`Authorization` header value, the long-poll key, or the long-poll query string.
Pidgin's own `util` debug category is different: it logs the full fetch URL, so
a Pidgin debug log can contain the long-poll key. Redact it before sharing.

## Account settings for the mock

Create a test account in Pidgin:

| Setting | Value |
| --- | --- |
| Protocol | OpenVK |
| Username | `alice` (password mode) or `alice` (token mode; only the display fallback) |
| Password | `secret` for password mode; `test-access-token-42` for token mode |
| API base URL | `http://127.0.0.1:18080` |
| Authentication | `Password` or `Access token` |
| API version | `5.131` |
| Client name | `openvk_purple` |

`127.0.0.1` is treated as a local address, so Pidgin does not show the
plain-HTTP warning.

## Mock data

After a successful login the mock returns four conversations:

| Peer | Alias | Kind |
| --- | --- | --- |
| `u42` | `Alice Tester` | the logged-in account |
| `u7` | `Bob Online` | user, controlled by `--presence` |
| `u8` | `Carol Offline` | offline user |
| `club456` | `Test community` | community |
| `#chat123` | `Test chat` | group chat, title from `chat_settings` |

Avatars are served by the mock for user 42, users 7 and 8, and community 456.
The image is a small colored PNG, so a successfully displayed avatar is easy to
recognize. Avatar requests have no bearer token.

Pidgin hides offline buddies and communities by default. Enable
`Buddies -> Show -> Offline Buddies` to see every mock entry.

## Mock scenarios

### Password mode

| Username | Password | Server mode | Expected result |
| --- | --- | --- | --- |
| `alice` | `secret` | normal | connected, display name `Alice Tester` |
| `alice` | `wrong` | normal | authentication error `OpenVK error 28` |
| `alice` | `secret` | `--2fa` | two-factor prompt |
| `alice` | `secret` | `--2fa`, code `123456` | connected |
| `alice` | `secret` | `--2fa`, wrong code | prompt again; after three wrong codes, authentication error |
| `html` | any | normal | HTML response error |
| `badjson` | any | normal | invalid response error |
| `timeout` | any | normal | no answer for 45 s; plugin times out after 30 s |

### Token mode

| Token | Expected result |
| --- | --- |
| `test-access-token-42` | connected, display name `Alice Tester` |
| `token-html` | HTML response error |
| `token-badjson` | invalid response error |
| `token-im-disabled` | `The OpenVK IM service is disabled on this instance.` |
| anything else | authentication error `OpenVK error 5` |

The mock server accepts the token only in the `Authorization: Bearer` header.
The plugin uses it for `users.get`, `messages.getConversations`, and
`messages.getLongPollServer`.

### M2 conversations and presence

With `--presence online`:

- `u7` is initially offline in the profile and the first long-poll response
  changes it to online;
- after `Buddies -> Show -> Offline Buddies` is enabled, `u7`, `u8`, and
  `club456` are visible;
- `u7` shows `Bob Online`, `u8` shows `Carol Offline`, and `club456` shows
  `Test community`;
- the `Test chat` entry is a chat, not a buddy;
- the colored mock avatars appear for the users and the community;
- the room list shows one room named `#chat123` with the title `Test chat`.

With `--presence offline`, the first event changes `u7` to offline and the
buddy list hides it again when offline buddies are not shown.

## Manual Pidgin run

A temporary Pidgin profile keeps the test account separate from your normal
account:

```sh
PROFILE=/tmp/openvk-pidgin-test
mkdir -p "$PROFILE/plugins"
cp build/openvk.so "$PROFILE/plugins/openvk.so"
xvfb-run -a pidgin -c "$PROFILE" -d -l alice --force-online
```

Room list:

1. Open `Tools -> Room List`.
2. Click **Get List**.
3. The list should show `#chat123` and `Test chat`.
4. **Join** is not implemented in M2; it logs `join chat requested: 123` and
   shows the "not implemented yet" notice.

Remove the temporary profile after testing. Pidgin saves the account password
in the profile's `accounts.xml`; this is Pidgin behavior, not a plugin-written
credential file. Do not commit a test profile.

For the 2FA prompt under Xvfb without a window manager, use `xdotool
windowfocus` (not `windowactivate`) and type the code:

```sh
xdotool windowfocus --sync "$WID"
xdotool type --window "$WID" "123456"
xdotool key --window "$WID" Return
```

The real-account checks are described in `docs/m1-test-checklist.md` and
`docs/m2-test-checklist.md`.
