# Tests

M1 has two kinds of tests: unit tests for the JSON and API helpers, and manual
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
  validation, and local-host detection.

Both tests are also registered with Meson, so `meson test` runs them together.

## Mock OpenVK server

Start the server on the loopback interface:

```sh
python3 tests/mock-server.py --port 18080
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

Do not bind the mock server to a public interface. It accepts fixed test
credentials and is not a real OpenVK instance.

The log contains only:

```text
timestamp POST /token form_keys=... bearer=yes|no
timestamp POST /method/users.get form_keys=... bearer=yes|no
```

It never logs form values, the password, the 2FA code, the token, or the
`Authorization` header value.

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
The plugin uses it for `users.get`.

## Manual Pidgin run

A temporary Pidgin profile keeps the test account separate from your normal
account:

```sh
PROFILE=/tmp/openvk-pidgin-test
mkdir -p "$PROFILE/plugins"
cp build/openvk.so "$PROFILE/plugins/openvk.so"
xvfb-run -a pidgin -c "$PROFILE" -d -l alice --force-online
```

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

The real-account checks are described in `docs/m1-test-checklist.md`.
