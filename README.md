# openvk-purple

Native OpenVK protocol plugin for Pidgin 2 / libpurple 2.

The plugin shows personal dialogs as Pidgin IM conversations and OpenVK
group chats as Pidgin multi-user chats. It targets Pidgin 2.14.x and uses only
libpurple, GLib, and a small vendored JSON parser.

## Status

**M4 development snapshot.** Group chats and personal messaging have been
tested with a local mock server. Real-server and Windows client verification
for these features is pending. See the [M4 checklist](docs/m4-test-checklist.md).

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
  list with their title; the conversation window itself is identified by the
  internal name `#chat<id>` and carries the human title separately, so two
  chats with the same title never share a window, history, member list, or
  read-only state;
- a group chat can be joined from the room list, shows its title, members, and
  recent history, and receives new messages from long-poll events;
- the group-chat information pane shows the human title on the first line and
  `ID: <chat_id>` on the second. OpenVK has no separate room topic; entering a
  new name in Pidgin's existing **Topic:** field still renames the chat through
  `messages.editChat`, while the second line keeps showing the ID;
- chat participants use canonical `u<id>` names, so own messages, deduplication,
  and member updates work even when display aliases change;
- chat membership and admin/owner flags come from
  `messages.getConversationMembers` (`response.items` first, with
  `chat_settings` as a fallback); open chats are refreshed by long-poll events
  51 and 52 and by group-chat event-4 service messages (`source_act`:
  `chat_invite_user`, `chat_kick_user`, `chat_title_update`, ...), because the
  OpenVK IM service reports member and title changes only through those
  message events;
- a message for a group chat whose window is closed reopens the window with
  history and members instead of being dropped;
- closing a chat window only closes it locally and does **not** leave the chat
  on OpenVK; opening it again restores members and history;
- a `chat_kick_user` action against the account marks the open window
  read-only, and opening a chat the account left or was kicked from opens a
  read-only history window (the member listing is server-side restricted to
  active members, the past history is not);
- outgoing messages are converted from the Pidgin entry markup to plain text
  with libpurple's own converter (`purple_markup_html_to_xhtml`, plain
  destination) before they go into `messages.send`; bold, italic, links,
  line breaks, and HTML entities arrive at OpenVK as readable text, and the
  local window shows the same plain text;
- API responses can span up to the plugin-wide 8 MiB JSON limit: the URL
  fetcher is started with an explicit maximum length because libpurple
  otherwise reads only 512 KiB and silently truncates large pages such as
  `messages.getConversations`;
- leaving a chat on OpenVK is a separate action: right-click the `#chat<id>`
  entry in the buddy list and choose **Leave OpenVK chat**. It calls
  `messages.removeChatUser` and then closes the window;
- online and offline presence comes from user profiles and long-poll events 8
  and 9;
- user/community and group-chat avatars are downloaded asynchronously, limited
  to JPEG, PNG, and GIF files up to 512 KiB, sharing at most three downloads at
  once; **Download avatars** controls both. Server chat avatars appear in the
  buddy list and tooltips, and update with OpenVK changes. Locally assigned chat
  icons take precedence, including after restarting Pidgin; a server-side removal
  clears only the icon previously installed by the plugin;
- long-poll updates use a separate HTTP request without the bearer token;
- the 32-bit Windows DLL builds and has no libsoup, json-glib, libgcc, or UCRT
  dependency.

What does **not** work yet:

- typing notifications;
- unread counts and attachment previews;
- creating a chat or inviting a user from a dialog (the API helpers exist, but
  there is no Pidgin UI for them);
- a leave confirmation prompt (selecting **Leave OpenVK chat** acts
  immediately);
- real-server verification of M4. See the limits below.

M1 was accepted with a real password login on Windows 7. M2 was exercised
against the local mock server on Linux: the buddy list showed online and offline
users, a community, and a chat; long-poll events changed presence; avatars were
downloaded; and the room list displayed the chat title. M3 and M4 are covered by
unit tests and the local mock server; they have not been checked against a real
OpenVK instance or in the Windows 7 VM. See the checklists in `docs/` for the
remaining acceptance items.

## Quick start (Arch Linux)

Install the build tools and GLib from the official repositories:

```sh
sudo pacman -S --needed base-devel meson ninja glib2
```

This plugin targets the **classic Pidgin 2 / libpurple 2**, not Pidgin 3.
On today's Arch both live in the AUR (the official repositories no longer
carry a usable Pidgin 2 stack): install `libpurple` 2.14.14 (provides
`purple.pc` and the development headers — everything needed to build and
test this plugin) and, optionally, the `pidgin` 2.14.14 GTK client for the
manual runs below. Use any AUR helper, for example:

```sh
paru -S libpurple          # headers + purple.pc, needed to build and test
paru -S pidgin             # optional: the Pidgin 2 client for manual checks
```

Confirm the versions before building — this is how you tell classic
libpurple 2 from a Pidgin-3-era stack:

```sh
pkg-config --modversion purple    # expect 2.14.x
pkg-config --modversion glib-2.0
```

Then build and run the whole test suite:

```sh
meson setup build
meson compile -C build            # also the rebuild command after any change
meson test -C build --print-errorlogs
```

Expected signs of success:

- `meson compile` ends with no errors and `build/openvk.so` exists;
- `meson test` reports `Ok: 9` with no failures (`json`, `api`, `peers`,
  `format`, `chat`, `lifecycle`, `mock-server`, `http`, `sending`);
- the Meson setup summary under the `OpenVK` section shows the detected
  libpurple version.

To see the plugin inside Pidgin:

```sh
scripts/install-dev.sh
pidgin -d 2>&1 | grep -E 'openvk|OpenVK'
```

Close Pidgin if it is running, restart it after the install, and the debug
log must contain the `openvk: plugin initialized (version 0.1.0)` line.
**OpenVK** must appear in `Accounts -> Manage Accounts -> Add` as an
available protocol.
See `Manage the installed plugin` below for updating, rolling back and
removing.

### libpurple in a non-standard prefix

The steps above work unmodified with packages installed from the AUR. Only if
you built libpurple yourself into a non-standard prefix (for a source build
of `libpurple` 2.14.x, say) point `pkg-config` there before configuring:

```sh
export PKG_CONFIG_PATH="$HOME/prefix/purple/lib/pkgconfig"
meson setup build      # with an already configured dir: meson setup build --wipe
```

The directory in question is the one containing `purple.pc`. If
`pkg-config --modversion purple` already prints 2.14.x, no `PKG_CONFIG_PATH`
is needed at all.

### Test-only dependencies

The plugin links against libpurple and GLib. Several tests use GIO
(`gio-2.0`) for the in-process mock HTTP server in `tests/mock-http.c`.
On Arch the
single `glib2` package provides both GLib and GIO, so there is nothing
to install beyond the packages above.

## Group chat window: close vs leave

Pidgin destroys a chat conversation when its window is closed and calls the
protocol's `chat_leave` callback from `purple_conversation_destroy()`. For OpenVK
this must not be interpreted as "leave the chat": otherwise merely closing the
window would remove the account from the chat for every other participant.

The plugin therefore treats `chat_leave` as local-only. Closing the window
removes the local conversation object, but the OpenVK membership, members,
history, and live messages stay intact. (libpurple 2.14 still calls
`chat_leave` from `purple_conversation_destroy()` whenever the conversation is
not already marked left — the `test-lifecycle` suite pins that chain down
against the real libpurple: the core drives the plugin's `chat_leave`, the
plugin schedules no request, and a window marked left skips the callback.)
Opening the chat again calls only the read-only
`messages.getConversationMembers` / `messages.getHistory` methods to
repopulate the window; it does not call `messages.addChatUser` or any other join
mutation.

An explicit leave is a different operation. Right-click the chat in the buddy
list and select **Leave OpenVK chat**. Only that action calls
`messages.removeChatUser` with the account's own `user_id`. After a successful
API response the conversation is marked as left and destroyed. If the request
fails, the window stays open and Pidgin shows the error.

Two server-side facts behind the later steps:

- The OpenVK IM service restricts `messages.getConversationMembers` to active
  members (error 917 otherwise), but keeps `messages.getHistory` readable for
  past members. Therefore reopening a chat the account left or was kicked
  from opens a **read-only** window: it shows the saved title, a note that the
  account is not a member, and the available history, and it refuses to send.
- Member and title changes are reported as ordinary chat messages with a
  `source_act` attachment (like `chat_kick_user`). The plugin refreshes the
  member list and the title from these messages; a `chat_kick_user` action
  against the account itself marks the window read-only. Events 51/52 are
  handled too, but on the current service a kick or an invite does not produce
  them, and `messages.editChat` produces a 52 event with zeroed ids, so the
  message events are the reliable signal.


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

The plugin log category is `openvk`. For updating, rolling back,
removing and non-standard profiles see
[manage the installed plugin](#manage-the-installed-plugin) below.

## Manage the installed plugin

`scripts/install-dev.sh` is the one command for local install, update,
rollback and removal:

```sh
scripts/install-dev.sh             # install or update; backs up the previous copy
scripts/install-dev.sh restore     # make the backed-up previous copy active again
scripts/install-dev.sh uninstall   # remove openvk.so and the icons this script installs
```

**Close Pidgin before running any of these.** A running Pidgin keeps the
loaded module in memory: the file changes take effect only after a
restart, and the script prints an extra warning when it detects a running
Pidgin. To make replacing safe, the script never overwrites the installed
file in place: it copies the new module to a temporary file next to it,
checks the copy, and switches to it with atomic renames — a failed copy
leaves the installed module untouched.

Locations:

- Standard destination: `~/.purple/plugins/openvk.so`.
- Different destination: `PURPLE_PLUGIN_DIR`. For a non-standard profile
  started as `pidgin -c /path/to/profile`, set
  `PURPLE_PLUGIN_DIR=/path/to/profile/plugins`; the profile-side icons are
  then installed into that same profile's `pixmaps/pidgin/protocols` tree,
  so a `-c` profile gets a complete install too.
- Your actual profile directory is the one containing `accounts.xml`: by
  default `~/.purple`, changed only by the `-c <dir>` argument your
  launcher passes. The script cannot discover that argument, so with a
  custom launcher pass the matching `-c` profile through
  `PURPLE_PLUGIN_DIR`.
- System protocol icons go to `<pidgin datadir>/pixmaps/pidgin/protocols`
  (from `pkg-config --variable=datadir pidgin`, `/usr/share` by default).
  If that tree is not writable, the script prints the equivalent `doas
  install ...` commands. `OPENVK_ICON_DIR` overrides the location.
- Build output comes from `OPENVK_BUILD_DIR` (default: `build`).

The update keeps exactly one backup copy, with a fixed name and a one-step
restore:

- `~/.purple/plugins/openvk.so.bak` — the previous version, replaced by
  each update;
- restore it with `scripts/install-dev.sh restore` (the backup file is
  consumed);
- delete it manually with `rm ~/.purple/plugins/openvk.so.bak` when you no
  longer want it.

`uninstall` removes only `openvk.so` and the `openvk.png` icons this script
installs (profile and system). It never touches anything else in
`~/.purple` — not `accounts.xml`, not logs, not settings of other plugins —
and it keeps the .bak file, so you can still `restore` the previous version
after an uninstall.

## Add an account

1. Open `Accounts -> Manage Accounts -> Add`.
2. Select **OpenVK**.
3. Enter the OpenVK login in the **Username** field.
4. Enter the password in the **Password** field.
5. Open the **Advanced** tab and set the **API base URL** if the account is on
   a self-hosted instance.
6. Choose **Password** or **Access token** under **Authentication**.
7. **Download avatars** applies to users, communities, and group chats. Turning
   it off prevents image downloads; it does not erase already cached icons.
8. Leave **Debug logging** off unless you are preparing a bug report; see
   [Diagnostics and error reporting](#diagnostics-and-error-reporting).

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

The script checks for the tools it will need this run (`curl` for downloads,
`7z` for the two `.zip` archives, `tar` + `bzip2` for the Pidgin source
`.tar.bz2`, `sha256sum` for verification — on Arch: `sudo pacman -S --needed
curl 7zip tar bzip2`) **before** downloading anything, verifies every archive
against a pinned SHA-256, extracts into a staging directory, and publishes
a component only after checking that the files `scripts/build-win32.sh`
actually uses are present. Re-running is the repair command: complete
components are left untouched, a damaged archive or a truncated extraction
is reported with exact recovery steps, and old damaged directories are kept
as `*.broken-<timestamp>` copies. See `docs/windows-build.md`.

Build:

```sh
scripts/build-win32.sh
```

The result is `build-win32/openvk.dll`. The script checks that the DLL is PE32
i386 and that it does not import libsoup, json-glib, libgcc, or UCRT. The
expected runtime imports are `KERNEL32.dll`, `libglib-2.0-0.dll`,
`libpurple.dll`, and `msvcrt.dll`.

Copy it to the Windows VM — a shared folder, a USB drive or any other
transfer method works — and place it in:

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
protocol icon. Restart Pidgin after installing it.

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

The mock OpenVK server is used for end-to-end login and M2-M4 tests:

```sh
python3 tests/mock-server.py --port 18080 --presence online
```

Set the account's API base to `http://127.0.0.1:18080` and use the test
credentials from `tests/README.md`. Add `--2fa` to test the two-factor prompt.
Use `--presence offline` to check event 9, or `--presence none` to leave
presence unchanged. The mock server never logs request bodies, the
`Authorization` header value, or the long-poll key.

For a plain loopback mock run nothing changed: the advertised URL defaults
to the bound address. To test the Windows build without a real account, bind
the wildcard address and advertise the host's LAN address:

```sh
python3 tests/mock-server.py --host 0.0.0.0 --port 18080 \
    --advertise http://<linux-host-lan-ip>:18080
```

with `<linux-host-lan-ip>` from `ip -4 addr show`. The bind socket and the
URL told to clients are deliberately separate (a wildcard bind advertises
nothing usable by itself and is refused without `--advertise`); see
"Running the mock for the Windows VM" in `tests/README.md` for the firewall
and guest-side checks.

After login, the mock buddy list contains:

- `u7` (`Bob Online`) — starts offline and becomes online with
  `--presence online`;
- `u8` (`Carol Offline`);
- `club456` (`Test community`);
- the chat `#chat123` (`Test chat`).

Pidgin hides offline buddies and communities when **Show Offline Buddies** is
off. Enable `Buddies -> Show -> Offline Buddies` to see all of them. Open
`Tools -> Room List`, click **Get List**, and join `#chat123`. The window should
show the title `Test chat`, members `u42`, `u7`, and `u8`, and the two mock
history messages. The mock's long-poll sequence (one event per request; restart
the mock to replay it) then covers M4: event 51 renames the chat to
`Updated chat`, the following group-chat message reopens a closed window, a
`source_act=chat_title_update` message renames it again, and after a self-leave
the chat reopens read-only because the member listing starts answering error
917 like the real service. See `tests/README.md` for the full table.

Closing that window must not produce a `messages.removeChatUser` line in the
mock log. To leave explicitly, right-click `#chat123` in the buddy list and
choose **Leave OpenVK chat**; the log must show
`messages.removeChatUser form_keys=chat_id,user_id` (plus `v`) and the window
must close.

Tests do not need a real OpenVK account. Real-account checks are described in
`docs/m1-test-checklist.md`, `docs/m2-test-checklist.md`, and
`docs/m4-test-checklist.md`.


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

## Diagnostics and error reporting

### The Debug logging setting

Each OpenVK account has a **Debug logging** switch in **Advanced**:

- **Off (default)** — the plugin logs only important lines: errors,
  warnings, and connection state changes (sign-in, sign-off, long-poll
  start/stop).
- **On** — the plugin additionally logs verbose detail that helps
  diagnosing a problem: the HTTP method and path of every request, send
  retry attempts with their cause and delay, and the long-poll retry
  cycle.

The switch changes only logging. It never changes what the plugin does,
it applies to that one account only (two accounts in the same Pidgin
window log independently), and Pidgin's global debug settings are not
touched.

### Collecting a safe debug log

1. Enable **Debug logging** on the OpenVK account and reproduce the
   problem.
2. Open the debug window (`Help -> Debug Window`) and save the log from
   its **Save** button, or copy the `openvk` lines.
3. Attach the log fragment to the report and disable the switch again.

The plugin never logs the password, the access token, an `Authorization`
header, a request body, message text, or attachment contents, and it
strips the query string from URLs (which is where the long-poll key
lives). This is enforced by the `test-diagnostics` suite, in both switch
positions. Two things remain sensitive even so: other categories of the
debug window may contain the complete long-poll URL — redact the `key=`
value before sharing — and your buddy names and chat titles are visible
in the log.

> Never use `PURPLE_UNSAFE_DEBUG` for a normal bug report. That variable
> disables libpurple's URL and account-name redaction in every category at
> once and is meant for developers debugging a specific crash. It can put
> the long-poll key and other account data into the log. The per-account
> **Debug logging** switch plus a normal debug log captures everything the
> plugin records on its own, with the plugin's redaction intact.

### What to include in a bug report

- the plugin version and the platform (Pidgin version, OS, 32/64-bit);
- a self-hosted instance link if the bug only happens there;
- the exact steps that reproduce the problem;
- the debug log fragment of the failing moment, with **Debug logging**
  enabled (see above), with the `key=` part of any long-poll URL removed;
- for connection problems: whether the browser can reach the instance.

### History loading errors

When the server history of a conversation cannot be loaded, the window
gets a single system row instead of a silent, empty history:

`Could not load the OpenVK history (network error): …` — the instance is
unreachable right now;
`Could not load the OpenVK history (OpenVK error 15): Access denied` —
the API returned a numbered error;
`Could not load the OpenVK history (invalid server response)` — the
answer was not valid JSON.

Every variant ends with the same hint: **close and reopen the
conversation to try again** — reopening always retries the load and the
retry is fresh (a failed load never poisons the next attempt). Live
messages keep arriving while history is broken, and closing the window
during a load is not an error at all: no notice is written.

### Message retries and Long Poll recovery

- Sending a message retries automatically on transport errors and the
  OpenVK flood limit (error 29), up to seven attempts with a growing
  pause between them. The retry loop itself is silent to the user: a
  paused or failed-once-then-delivered message produces no popup. When
  all attempts fail, the account sees exactly one clear message,
  `Could not send the message (OpenVK error 29): …` or the network
  variant of it. With **Debug logging** on every attempt appears in the
  debug log with its number and delay.
- The long-poll connection carries live updates. When it fails, the
  user gets **one** "Live updates are unavailable" warning for the whole
  outage — not one per retry — and the log keeps scheduling entries
  with a growing backoff (again, verbose only). As soon as the connection
  recovers, one "Live updates restored" notice appears.

### Group chat operation errors

Every group operation (join, leave, invite, title change, member refresh)
reports failures in one form:

```
Could not join chat #123 (OpenVK error 917): access denied
Could not leave chat #123 (network error): Unable to connect to host
Could not change the title of chat #123 (invalid server response)
Could not refresh chat #123 (request error): The OpenVK access token is empty.
```

The numeric OpenVK code is always kept when the server sent one, together
with the server's message when it sent one; an unknown code is never
given an invented meaning, and raw JSON is never shown. The markers are:
`(OpenVK error N)` — a valid API answer with an error envelope;
`(network error)` — transport failure; `(invalid server response)` —
unparseable answer; `(request error)` — the request could not be started
locally. Join refusals that report "access denied" (917, or 15 for chats
the account left) are not failures: the window opens read-only instead,
as before.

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
