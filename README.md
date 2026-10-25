# openvk-purple

Native OpenVK protocol plugin for Pidgin 2 / libpurple 2.

The plugin exposes OpenVK as a normal Pidgin protocol. The plan is to show
personal dialogs as Pidgin IM conversations and OpenVK group chats as Pidgin
multi-user chats. The first release targets Pidgin 2.14.x and uses only
libpurple, GLib, and a small vendored JSON parser.

## Status

This repository is at **M2**: conversations, buddy list, presence, avatars, and
the room list.

What works now:

- the plugin builds and loads in Pidgin 2;
- the OpenVK protocol and its options appear in the account list;
- asynchronous HTTP requests use libpurple's own HTTP client;
- the API base URL is validated and normalized;
- password login through `POST /token` works, including 2FA;
- token login works and the token is checked with `users.get`;
- the account display name is taken from the OpenVK profile;
- API, HTTP, TLS, timeout, and invalid-response errors are shown as readable
  Pidgin connection errors;
- requests are cancelled when the account disconnects;
- personal dialogs are loaded with `messages.getConversations` and appear as
  buddies named `u<id>`;
- communities appear as buddies named `club<id>` and are distinguished from
  users by that name and their profile alias;
- group chats appear as `#chat<id>` in the Pidgin buddy list and in the room
  list with their title;
- online and offline presence comes from user profiles and long-poll events 8
  and 9;
- profile avatars are downloaded asynchronously, limited to JPEG, PNG, and GIF
  files up to 512 KiB, with at most three downloads at once;
- long-poll updates use a separate HTTP request without the bearer token;
- the 32-bit Windows DLL builds and has no libsoup, json-glib, libgcc, or UCRT
  dependency.

What does **not** work yet:

- opening a personal dialog, sending messages, and message history;
- joining and opening a group chat;
- receiving message bodies;
- typing notifications;
- unread counts and attachments;
- per-chat occupant lists.

The IM and chat callbacks are still placeholders. They show a clear "not
implemented yet" notice instead of pretending that a message was sent or a chat
was joined.

M1 was accepted with a real password login on Windows 7. M2 has been exercised
against the local mock server on Linux: the buddy list showed online and offline
users, a community, and a chat; long-poll events changed presence; avatars were
downloaded; and the room list displayed the chat title. M2 has not yet been
tested in the Windows 7 VM or against a real OpenVK instance. See
`docs/m1-test-checklist.md` and `docs/m2-test-checklist.md` for the remaining
acceptance items.

## Target

- Pidgin 2.14.x / libpurple 2.14.x.
- Linux development on Arch.
- Windows 7 SP1 x64 with 32-bit Pidgin 2.14.14 for the final check.
- Pidgin 3 is not supported by this repository.

## Dependencies

- C11 compiler
- GLib 2.28-compatible API
- libpurple 2.14
- Meson and Ninja for the Linux build
- i686 MinGW-w64 for the Windows cross-build
- Python 3 for the mock API server
- vendored cJSON 1.7.18

No libsoup3 or json-glib is required.

## Build on Linux

```sh
meson setup build
ninja -C build
meson test -C build --print-errorlogs
```

The plugin is written to `build/openvk.so`.

Install it into the current Pidgin profile:

```sh
scripts/install-dev.sh
pidgin -d 2>&1 | grep -E 'openvk|OpenVK'
```

The plugin log category is `openvk`.

## Add an account

1. Open `Accounts -> Manage Accounts -> Add`.
2. Select **OpenVK**.
3. Enter the OpenVK login in the **Username** field.
4. Enter the password in the **Password** field.
5. Open the **Advanced** tab and set the **API base URL** if the account is on
   a self-hosted instance.
6. Choose **Password** or **Access token** under **Authentication**.

The default API base is `https://api.openvk.org`. Use the API base, not the web
interface address: `https://api.openvk.org`, not
`https://openvk.org/settings`. A self-hosted API base may include a path, for
example `https://openvk.example/api`.

### Password mode

In password mode, Pidgin's username and password are sent to the OpenVK
`/token` endpoint. If OpenVK asks for a second factor, the plugin shows a
two-factor authentication prompt. Enter the code from the authenticator app and
click **Continue**.

The plugin allows three 2FA attempts. Invalid credentials, a blocked or
unactivated account, an expired token, a rate limit, an HTML response, invalid
JSON, a network error, and a 30-second timeout all produce a connection error
without exposing the password or token in the log or in the error text.

### Token mode

In token mode, the Pidgin password field contains an existing OpenVK access
token. This is useful when you do not want the plugin to use your password. The
token is checked with `users.get` before the account goes online.

A token can be created with the OpenVK `/token` password grant:

```sh
curl -sS -X POST 'https://api.openvk.org/token' \
  --data-urlencode 'grant_type=password' \
  --data-urlencode 'username=YOUR_LOGIN' \
  --data-urlencode 'password=YOUR_PASSWORD' \
  --data-urlencode 'client_name=openvk_purple' \
  --data-urlencode 'v=5.131'
```

The password is visible in your shell history and process list while `curl`
runs, so use a private machine. The response contains `access_token`,
`user_id`, and `expires_in`. Put `access_token` into the Pidgin password field
and select **Access token** as the authentication mode. Do not use a token from
an untrusted client, and revoke it in OpenVK settings if it is exposed. A token
is a credential: do not put a real token in a bug report, a screenshot, or a
log.

If the instance offers an OAuth authorization flow, a token created there also
works as long as it is valid for the API.

## Build for Windows 7 (32-bit)

The Pidgin 2.14.14 Windows build is 32-bit and bundles GLib 2.28.8. The plugin
must be built as a 32-bit DLL with the same `time_t` ABI (`_USE_32BIT_TIME_T`).

Fetch the build inputs:

```sh
scripts/fetch-win32-deps.sh
```

Build:

```sh
scripts/build-win32.sh
```

The result is `build-win32/openvk.dll`. The script checks that the DLL is PE32
i386 and that it does not import libsoup, json-glib, libgcc, or UCRT. The
expected runtime imports are `KERNEL32.dll`, `libglib-2.0-0.dll`,
`libpurple.dll`, and `msvcrt.dll`.

Copy it to the Windows VM through `win7share`, then place it in:

```
%APPDATA%\.purple\plugins\openvk.dll
```

Pidgin 2 on Windows reads protocol icons from its installation root. Each size
directory must contain a PNG of exactly that size:

```
data/openvk-16.png  ->  <Pidgin install>\pixmaps\pidgin\protocols\16\openvk.png
data/openvk-22.png  ->  <Pidgin install>\pixmaps\pidgin\protocols\22\openvk.png
data/openvk-48.png  ->  <Pidgin install>\pixmaps\pidgin\protocols\48\openvk.png
```

Pidgin does not scale these files: a 48x48 image in the `16` directory is
displayed at 48x48. The icon is optional, but without it Pidgin shows a generic
protocol icon. Restart Pidgin after installing it. The test share's
`install-openvk-test.cmd` installs both the plugin and the icon.

Run Pidgin with debug output:

```bat
pidgin.exe -d
```

See `docs/windows-build.md` for the full explanation and
`docs/m1-test-checklist.md` for the current acceptance checks.

## Tests

Run the unit tests with Meson:

```sh
meson test -C build --print-errorlogs
```

The mock OpenVK server is used for end-to-end login and M2 tests:

```sh
python3 tests/mock-server.py --port 18080 --presence online
```

Set the account's API base to `http://127.0.0.1:18080` and use the test
credentials from `tests/README.md`. Add `--2fa` to test the two-factor prompt.
Use `--presence offline` to check event 9, or `--presence none` to leave
presence unchanged. The mock server never logs request bodies, the
`Authorization` header value, or the long-poll key.

After login, the mock buddy list contains:

- `u7` (`Bob Online`) — starts offline and becomes online with
  `--presence online`;
- `u8` (`Carol Offline`);
- `club456` (`Test community`);
- the chat `#chat123` (`Test chat`).

Pidgin hides offline buddies and communities when **Show Offline Buddies** is
off. Enable `Buddies -> Show -> Offline Buddies` to see all of them. Open
`Tools -> Room List`, click **Get List**, and the mock chat `#chat123` should
appear with the title `Test chat`. Joining is still M3, so the join button only
shows the "not implemented yet" notice and logs the parsed `chat_id`.

The tests do not need a real OpenVK account. Real-account tests are described
in `docs/m1-test-checklist.md` and `docs/m2-test-checklist.md`.

## Security and privacy

- HTTPS is the default. A plain `http://` API base is accepted for local
  development, but the plugin shows a warning for a non-local host.
- The plugin never logs the password, token, request body, or message text.
  Server error text is truncated, stripped of control characters, and checked
  against the password and token before it is shown. Raw response bodies are
  never shown.
- The bearer token is sent only to the OpenVK API host for API methods. Avatar
  downloads and long-poll requests carry no `Authorization` header. The
  long-poll key is part of the long-poll URL by the API design, and the plugin
  strips the query string from its own debug log. However, libpurple's `util`
  debug category logs the complete fetch URL, so a debug log may still contain
  the long-poll key. Treat debug logs as sensitive and redact that key before
  sharing them.
- The plugin does not write credential files. The password or token exists only
  in Pidgin's account password field. Pidgin itself may save it in
  `accounts.xml` when **Remember password** is enabled. On Windows and on Linux
  systems without a keyring this can be plaintext. Use a throwaway profile for
  testing and do not share `accounts.xml`.
- Use token mode when you want a revocable credential. If a token is exposed,
  revoke it in OpenVK settings.
- Do not paste credentials, tokens, or private messages into bug reports or
  screenshots.

## Troubleshooting

- **`Invalid API base URL`** — use only `http://` or `https://`, a host, an
  optional port, and an optional path. Do not include a query, fragment,
  username, or password. The default is `https://api.openvk.org`.
- **`OpenVK IM service is disabled`** — the instance has the IM service
  disabled. Ask its administrator to enable it. This message is shown when the
  API returns the matching OpenVK error.
- **`OpenVK rejected the username or password`** — check the login and password.
  In token mode, create a new token.
- **Two-factor prompt keeps returning** — check that the authenticator code is
  current. A code can be used only once and the plugin allows three attempts.
- **`OpenVK did not respond within 30 seconds`** — check the API base, the
  network, and the instance status.
- **The buddy list is empty or shorter than expected** — Pidgin hides offline
  buddies by default. Communities have no presence, so enable
  `Buddies -> Show -> Offline Buddies` to see every loaded dialog and
  community.
- **The room list is empty** — open `Tools -> Room List` and click
  **Get List**. The list is loaded from the conversations that were fetched
  when the account connected.
- **Pidgin does not list the plugin** — check that `openvk.so` is in
  `~/.purple/plugins/` (or `.dll` in `%APPDATA%\.purple\plugins\`), that the
  file matches the Pidgin architecture, and that Pidgin was restarted.
- **Pidgin shows a generic protocol icon** — install the three exact-size PNGs
  in Pidgin's data directory. See `data/README.md`.

## Layout

```
src/          plugin, protocol callbacks, HTTP, API, JSON, authentication,
              peers, conversations, long-poll
data/         protocol icon
scripts/      development install, Windows dependency fetch, Windows build
docs/         build and testing notes
tests/        unit tests and the mock OpenVK server
third_party/  vendored cJSON
```

## License

GPL-2.0-or-later. See `LICENSE`.

The OpenVK API is a VK-compatible API. This project is not affiliated with
OpenVK or the Pidgin project.
