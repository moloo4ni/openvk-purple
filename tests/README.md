# Tests

The project has two kinds of tests: unit tests for the pure helpers and API
contract, and manual Pidgin tests against a local mock OpenVK server. Neither
needs a real OpenVK account. M4 group-chat behavior is covered by unit tests and
the mock server; it has not been verified against a real OpenVK instance.

## Unit tests

```sh
meson test -C build --print-errorlogs
```

The test binaries are built into `build/`:

- `test-json` checks cJSON parsing, the `response` / `error` envelopes,
  `need_validation`, top-level error fields, invalid JSON, HTML detection, and
  numeric helpers (including boolean values).
- `test-api` checks API base normalization, invalid hosts and ports, API version
  validation, local-host detection, the generic API method URL, and the
  `chat_id` / `user_id` parameters used by the chat member and send calls.
- `test-peers` checks user and community name mapping and parsing:
  `u<id>` / `club<id>`, valid IDs, invalid names, and aliases.
- `test-format` checks message formatting and the outgoing markup
  conversion (`openvk_format_outgoing_plain`: NULL and empty input, broken
  markup).
- `test-chat` checks chat ID and peer-ID mapping, member-ID extraction,
  empty-vs-missing member lists, admin/owner flags, message deduplication keys,
  long-poll chat events 51/52, and the version-3 event-4 message layout
  (text at index 6 with index-5 fallback, attachments, outgoing flag, sender),
  the event-4 service actions, and the window-close regression.
- `test-lifecycle` runs the real libpurple 2.14 conversation engine against
  the real plugin callbacks: closing a chat via `purple_conversation_destroy()`
  invokes the plugin's `chat_leave` (the core calls `serv_chat_leave()`),
  which stays local and sends nothing; reopening works; closing a window that
  was already marked left skips `chat_leave` via the core's has_left guard.
- `test-http` drives the real URL fetcher of libpurple 2.14 against a local
  in-process mock server (`tests/mock-http.c`, bound to an OS-assigned
  127.0.0.1 port; no external network): a plain 200 response, a correct JSON
  response larger than libpurple's 512 KiB default cap (the transport is
  started with the explicit 8 MiB plugin limit), an HTTP error response
  body, delayed responses, the request timeout, cancellation before the
  response, a server that closes the connection without answering,
  destroying the connection mid-request, a completion that finishes
  synchronously inside the launch call, POST bodies, and the NULL body path.
  It also checks that callbacks fire exactly once and that live requests are
  removed from `conn->requests`.
- `test-sending` runs the integration paths through a copy of the real prpl
  table against the same local mock server: two chats №5 and №9 sharing
  the human title `Test` open as two distinct windows (`#chat5` / `#chat9`)
  with per-chat members, message routing, and independent read-only state;
  the outgoing conversion of Pidgin markup is asserted from the actual
  `message` parameter of each `messages.send` request (IM and chat: plain
  text, bold, italic, several fragments, line breaks, links with the URL
  suffix libpurple adds, entities without double escaping, non-ASCII text)
  plus the plain text shown in the local window; and the long-poll
  `chat_kick_user` self-kick switches the window read-only, blocking the
  next send without producing a request, until a `chat_invite_user` event
  restores membership and sending, with repeated kicks staying consistent.
  It also covers the whole life of an own `random_id` record in
  `own_random_ids`: a send in flight (or in its retry backoff) keeps its
  record, which never carries a deadline, and the echo racing the send
  response is dropped; a verified success hands the dedup over to
  `seen_messages`; a verified server refusal drops the record at once; an
  ambiguous terminal outcome (a garbled send answer) leaves a bounded
  tombstone (`OpenVkOwnRandomRecord.expires`, window
  `OPENVK_OWN_RANDOM_TOMBSTONE_TTL`) that suppresses the late echo of
  the same send and no message of another peer, releases the random value
  once the window closes (the test ages the record by writing its
  deadline, no real waiting), keeps the table at or below
  `OPENVK_OWN_RANDOM_TOMBSTONE_LIMIT` even under a burst of ambiguous
  outcomes, and is freed safely when the account closes while a retry is
  still armed.

- `test-diagnostics` (DX-06..DX-10) pins the diagnostics and
  error-reporting contracts with three capture layers over the real plugin
  sources and the same local mock server: a `PurpleDebugUiOps` that records
  every `openvk` debug line, a `PurpleNotifyUiOps` that records every
  popup, and a `PurpleConversationUiOps` that records every conversation
  row with its message flags.  It proves: the per-account **Debug
  logging** switch hides the verbose trace (`http: …`) while failures
  stay as warnings, one verbose line per request appears when the switch
  is on, and two accounts log independently with equal functional
  results; every debug line of each exercised path ends with a newline;
  the password, token, message text, `Authorization`, and the long-poll
  key never appear in the log in either switch position (the traced login
  flows, IM sends, long polls, and the mock's scripted answers all carry
  recognizable secrets, and plugin.c is linked as the static-prpl variant
  so the one-time init line is checked too); a failed history load
  produces exactly one classified system row -- network error (a refused
  port: libpurple 2.14 delivers a closed connection as an empty body,
  which the plugin classifies as invalid response), an OpenVK error code
  with the server text, invalid response -- with live messages still
  arriving, a close-and-reopen retry that succeeds exactly once, and
  a window closed during a load that produces no notice at all; send
  retries log `attempt N of 7` with cause and delay (transport and API
  error 29), succeed without a single popup, and the exhausted retry
  chain ends in exactly one clear popup after the real backoff
  (1+2+4+8+16+32 s); the long-poll outage produces ONE user warning for
  the whole episode, verbose attempt/delay lines, exactly one recovery
  notice, and no key in the log; every group operation failure names the
  operation, the chat id, the class marker, and the OpenVK code together
  with the server text -- join, leave, invite, title change, and member
  refresh across API, unknown-code, transport, and invalid classes (with
  the 917 read-only conversion of the previous stage kept).

### Initial history versus live messages (A–H)

`test-sending` also drives delayed `messages.getHistory`, real Long Poll and
out-of-order `messages.getById` through libpurple 2.14.14, for both IM and chats:

| Scenario | Assertion on actual displayed rows |
| --- | --- |
| A / B | Auto-opened IM / chat: chronological history, then live message |
| C / H | Manual open buffers live messages; after loading, delivery is immediate |
| D | History × LP overlap and repeated live events appear exactly once |
| E | Reversed getById completions sort by server date, then cmid / ID; fallback preserves LP metadata |
| F | Empty history, invalid JSON, API/transport errors and failed launch do not block live delivery |
| G | Close before completion, reopen before an old callback, and late getById are safe and restore messages |

The assertions check row order, IDs, timestamps, send/receive flags and counts,
not just the loading marker. Extra cases cover separate peers with equal chat
titles, distinct global-ID/cmid namespaces, own sends overlapping history
(including a send response arriving last), a finite initial fetch batch, and
account shutdown with queued messages and pending history/getById requests.
Reversed getById replies are checked before auto-opening and after history has
loaded as well. An early own-chat LP echo must not mark an undisplayed row seen.
The shutdown case shares the existing armed-send-retry test.

The initial batch waits only for this peer's getById requests already in flight
when history completes; later LP traffic cannot prolong that barrier forever.
A failed history attempt still finishes initial loading and releases live
messages; reopening starts a fresh history attempt. No periodic refresh is used.

### Eight review regressions

These tests fail against the pre-fix sources and run with the existing suite:

| Finding | Regression |
| --- | --- |
| 1 | `/lifecycle/foreign-conversation-and-shutdown`: a second protocol with one byte of private data creates a real conversation while OpenVK is connected and after its connection is freed; ASan catches the old foreign-data read. |
| 2 | `/review/post-form-roundtrip`: real libpurple POST and mock-side form decoding preserve short text, 600 ASCII bytes, UTF-8, special characters/entities and exact `random_id`; the URL has no parameters. Existing HTTP tests retain GET coverage. |
| 3 | `/review/early-chat-echo-bad-reply`: matched LP echo, then corrupt/non-object/id-less HTTP answer, one displayed row and no duplicate on replay. `/review/early-chat-echo-during-backoff` covers a confirmed echo while a retry is waiting, and `/review/early-chat-echo-with-history` the same echo with the initial history finishing before and after the garbled send answer. |
| 4 | `/history-order/{im,chat}/interleaved-live-history`: an older live message whose getById completes last is inserted between history rows, not after them. |
| 5 | `/review/closed-chat-kick-917`: close, self-kick, 917 refresh, read-only window with empty member list, blocked send and exactly one member refresh; a subsequent 917 refresh also restores read-only state. |
| 6 | `/review/chat-name-callback-lookup`: the actual `get_chat_name` result finds each of two created, same-title conversations. |
| 7 | `/review/chat-literal-display`: literal `<b>literal</b> &lt;` survives local display and the API receives unchanged plain text. The existing outgoing matrix checks displayed text as well. |
| 8 | `/history-order/{im,chat}/sender-literal-display`: account alias and remote/self profile names retain literal tags and entities in displayed history, without changing the stored names. |

Display assertions consume the real `PurpleConversationUiOps.write_conv` output
and interpret its HTML with libpurple's HTML-to-text parser in a headless UI.
They do not use stored markup as a substitute for displayed text. GTK/Pidgin
widget rendering still needs a manual GUI run.

Initial history and queued live rows now share one chronological batch. The
initial fetch barrier remains finite. Two existing timing scenarios are updated
to close while that barrier is active and to start a later fetch after the
history response, rather than relying on the old premature history insertion.
A self-kick with no window opens the existing read-only view; no separate local
membership cache or extra member refresh is introduced.

All tests are registered with Meson, so `meson test` runs them together.

### Request data lifecycle (Bugfix 2.1 audit)

`test-request-lifecycle` runs the real plugin callbacks against the mock
server with one isolated account per test, and pins down the audited
lifecycle of the per-operation request data:

| Scenario | Proof |
| --- | --- |
| `/requests/duplicate-join-converges` | A second join while the first members request is still in flight issues a second request; both answers converge into one conversation object, the latest answer defines the title and the member set, exactly one history load runs, and a further join with the window open issues no request. |
| `/requests/reopen-after-close-before-history` | Closing the window before the history answer drops the late answer untouched; a rejoin reloads the history into the new conversation exactly once. |
| `/requests/logout-mid-join` | Logging out (`openvk_close`) while the members request is held by the mock cancels it; the held answer lands nowhere and no conversation appears. |
| `/requests/logout-mid-history` | Logging out while the chat history request is in flight clears the conversation's `openvk-history-loading` pointer and leaves the history table empty; the held answer cannot apply. |
| `/requests/logout-mid-topic-refresh` | A title change and a member refresh in flight are both tracked (`chat_topic_requests`, `chat_refresh_requests`) right until the logout cancels them; the lists hold one request each, the connection frees them exactly once, and the cancelled title change never reaches the conversation. |

The wrapper-level half of the contract (a cancelled request can never call
back, one free per request) is covered by `test-http` on the same mock
server; `join`/`invite`/`leave` need no tracking lists because their user data
is an integer (`GINT_TO_POINTER(chat_id)`), so only the topic, refresh,
history, fetch-by-id, send and long-poll data needs ownership rules.

The audit's own defect fix: the `openvk-history-inserted` dedup tables the
plugin attaches to conversations were freed only by the per-connection
`deleting-conversation` handler; once the account logged out with windows
still open, closing those windows later leaked the tables forever (libpurple
keeps conversations across a logout and frees `conv->data` values with no
destructor). `openvk_messages_free()` now releases the tables of the
account's conversations during the connection teardown. The suite found
this live under LeakSanitizer (`241 byte(s) leaked`) and stays red without
the fix; defect-injection builds (stale `join` callback, dangling
`openvk-history-loading` pointer, missing tracked-data frees) also fail the
corresponding test from the table above.

### Group-chat ID subtitle (real libpurple 2.14.14)

`test-request-lifecycle` also checks that chat topics contain `ID: <chat_id>`
independently of human titles: new and repeated joins, concurrent join replies,
reopen, incoming-message auto-open (before and after its refresh), read-only
views, metadata refreshes, and reconnect with a saved alias. Existing title
lookup and `Беседа <ID>` fallback tests remain in place.

`/chat-id-topic/rename` and `/chat-id-topic/rename-closed` exercise the real
`set_chat_topic` callback and capture the actual `messages.editChat` POST:
`chat_id` is the local chat ID and `title` is the user's new UTF-8 name, not the
ID subtitle. A successful reply updates the saved alias, title component,
cache and main conversation title, including when the window is closed. Repeated
refresh and `purple_conversation_autoset_title()` on multiple chats keep their
ID topics and the IM title unchanged; a rejected rename changes neither name
nor topic. `/chat-id-topic/reconnect` recreates the connection and restores the
saved human title and ID topic.

These are headless **libpurple** checks, not a GTK tab-switch/rendering test.
Manual Pidgin verification is still required as described below.

### Group-chat avatars (real HTTP and libpurple custom icons)

`test-request-lifecycle` includes `/chat-avatars/*` regressions using the same
loopback HTTP server and real `PurpleChat` custom-icon APIs. They inspect actual
image bytes, not just callback invocations, and count the captured image GETs:

- initial conversation list, join, incoming-message auto-open and read-only chats;
- same-title chats with different IDs, separate accounts and the correct nodes;
- unchanged URLs, changed URLs, missing/empty/malformed partial photo fields,
  confirmed absence in the full list, explicit deletion and Long Poll
  `chat_photo_update` / `chat_photo_remove`;
- pre-existing local icons, manual replacement after a server icon, replacement
  during a request, and disabled/re-enabled downloads;
- HTTP 503 carrying valid image bytes, invalid image signatures, images over
  512 KiB, failed URL validation and safe retry on the next refresh;
- stale URL/removal results, duplicate in-flight updates, node deletion, logout
  with active and queued downloads, and the shared three-download limit with a
  user avatar and several chat avatars.

`/chat-avatars/restart-local-override` starts two separate test processes. The
first installs a server icon and saves the real `blist.xml` and libpurple icon
cache. The second loads them, verifies that the same URL causes no download,
assigns a local icon and checks that server update/removal preserve it. Local
assignment uses `purple_buddy_icons_node_set_custom_icon_from_file()`, the API
Pidgin 2.14.14's file chooser calls; the automated tests do not drive GTK.

Run only these checks with:

```sh
meson compile -C build
build/test-request-lifecycle -p /chat-avatars
```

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

## Running the mock for the Windows VM

Two addresses play different roles:

- the **bind address** (`--host`) is where the server's socket listens;
- the **advertised base URL** (`--advertise`) is what the server tells
  clients to connect to — it goes into the long-poll `server` field and all
  avatar URLs, so it is the address the Pidgin account's **API base URL**
  should use.

Binding `0.0.0.0` and advertising `127.0.0.1` would tell the Windows guest
(whose loopback is not the Linux host) to connect to itself. A wildcard
bind therefore requires an explicit advertised URL: the server refuses
to start without one.

For a Windows VM that reaches the Linux host over the LAN:

1. Find the Linux host's LAN address:

   ```sh
   ip -4 addr show
   # or, on minimal systems without iproute2:
   hostname -I
   ```

   Use your machine's actual address; `192.168.1.5` below is an example
   only.

2. Start the mock bound to all interfaces, advertising the LAN address:

   ```sh
   python3 tests/mock-server.py \
       --host 0.0.0.0 --port 18080 \
       --advertise http://192.168.1.5:18080
   ```

   The startup line then reads
   `mock OpenVK API on http://0.0.0.0:18080, advertising http://192.168.1.5:18080`.

3. Allow the port through the firewall, if one is active:

   ```sh
   firewall-cmd --add-port=18080/tcp            # firewalld, current session
   firewall-cmd --permanent --add-port=18080/tcp  # firewalld, persisted
   ufw allow 18080/tcp                           # ufw
   ```

   Arch installs no firewall by default; if you use firewalld, ufw, or
   nftables rules, let TCP port 18080 in.

4. Check reachability **from the guest**: open
   `http://192.168.1.5:18080/` in the VM's browser. Any HTTP answer
   (even the mock's plain `not found`) proves the guest reaches the host;
   "connection refused" or a timeout means a firewall or the wrong IP.

5. In the guest's Pidgin account, set the **API base URL** to the same
   advertised address: `http://192.168.1.5:18080`.

Stop the mock server after testing and do not leave it bound to a shared
interface: it accepts fixed test credentials and is not a real OpenVK
instance.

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

After a successful login the mock returns these conversations:

| Peer | Alias | Kind |
| --- | --- | --- |
| `u42` | `Alice Tester` | the logged-in account |
| `u7` | `Bob Online` | user, controlled by `--presence` |
| `u8` | `Carol Offline` | offline user |
| `club456` | `Test community` | community |
| `#chat123` | `Test chat` | group chat, title from `chat_settings` |

The mock also serves chat members (`u42`, `u7`, `u8`), two history messages for
`#chat123`, and a sequence of long-poll chat events. The sequence runs once
per mock process, one event per long-poll request:

| Long-poll request | Event | Expected plugin behavior |
| --- | --- | --- |
| 1st (count 0) | presence 8/9 or none (per `--presence`) | presence bubble |
| 2nd (count 1) | DM event 4 from `u7` | message in the `u7` dialog |
| 3rd (count 2) | `51` with the full chat peer id | title becomes `Updated chat`, member list refreshes |
| 4th (count 3) | group-chat event 4 (`Incoming from the mock chat`) | the `#chat123` window opens even if it was closed and shows the message |
| 5th (count 4) | group-chat event 4 with `source_act=chat_title_update` | title becomes `Renamed chat` and the member list refreshes |
| 6th (count 5, only after a self-leave) | group-chat event 4 with `source_act=chat_kick_user`, `source_mid=42` | the open `#chat123` window turns read-only |
| 7th (count 6) | own DM event 4 from the account itself: `out` flag set, `from=42`, a `random_id` the plugin never sent (`Sent from the web client`) | the message appears in the **already open** `u7` window once, rendered as the account's own outgoing text |
| 8th (count 7) | own group-chat event 4 from the account itself (`Sent from the web chat`) | the message appears in the open `#chat123` window once |

After a self-leave (`messages.removeChatUser` with the account's own id) the
member listing starts answering OpenVK error 917, exactly like the real
service. Past members keep history access, so the plugin falls back to a
read-only window when `#chat123` is opened again. The chat history request
keeps working, which mirrors the real OpenVK IM behaviour for chats the
account left or was kicked from.

Avatars are served by the mock for user 42, users 7 and 8, community 456, and
chat 123. Both conversation-list and member replies include the chat's
`photo_50`, `photo_100`, `photo_200` and nested `photo` fields, pointing to the
existing `/avatar/123.png?v=2` endpoint. The image is a small colored PNG, so a
successfully displayed avatar is easy to recognize. Avatar requests have no
bearer token.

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
4. Select it and click **Join**.

### M4 group chat checks

1. The chat window opens with the title `Test chat`, the subtitle `ID: 123`,
   and members `u42`, `u7`, and `u8`.
2. The two mock history messages appear:
   `Hi chat` (outgoing) and `Hello from chat` (incoming).
3. Send a message. It appears once, as the account's own message, and the mock
   log shows `messages.send form_keys=message,peer_id,random_id,v` with
   `peer_id=2000000123`.
4. Wait for about two long-poll cycles. The mock sends event 51, the title
   becomes `Updated chat`, and the member list is refreshed.
5. Close the chat window. The mock log must **not** contain
   `messages.removeChatUser`. The chat stays in the OpenVK buddy list.
6. Open the chat again. Members and history are restored from the server; the
   mock log shows `messages.getConversationMembers` and `messages.getHistory`.
7. Right-click `#chat123` in the buddy list and choose **Leave OpenVK chat**.
   The mock log must show `messages.removeChatUser form_keys=chat_id,user_id,v`
   and the window must close with an information notice.
8. Stop the mock server (or return an API error for `removeChatUser`) and try
   **Leave OpenVK chat** again: the window must stay open and an error must be
   shown.

### Chat avatars: manual Pidgin 2 check

1. Start the mock as above and connect with **Download avatars** enabled. Check
   the `Test chat` image in the buddy list and its tooltip, without opening a
   chat window. The mock log must show `GET /avatar/123.png`; opening/refreshing
   the chat must not download that same image again.
2. Turn **Download avatars** off and reconnect: no `/avatar/` GETs should appear.
   Existing cached icons are intentionally retained.
3. Enable downloads again. On a real/test OpenVK instance, change the chat photo
   and then remove it: the buddy-list/tooltip image should update and disappear.
   Include a read-only chat if its conversation-list response contains a photo.
4. Assign a different local image using Pidgin's chat **Set Custom Icon** action.
   Update/remove the server photo: the local image must stay. Repeat after a
   Pidgin restart, especially server icon → restart → local assignment → server
   update/removal. Use a throwaway profile, not a real account's saved profile.
5. Log out during an image download; Pidgin must remain stable. Check equal-title
   chats and a second account if available. No avatar inside the chat window,
   tab or information pane is promised by this feature.

The mock serves a fixed chat photo; update/removal events and HTTP failures are
scripted by the automated suite. This manual GTK checklist has not been executed
as part of the automated run.

### ID subtitle: manual GTK check (not covered by headless tests)

1. Open a group chat; check its human-readable main title and the second
   information-pane line `ID: <chat_id>` (for the mock, `ID: 123`).
2. Switch to another chat or IM tab and back: neither title nor ID changes.
3. Enter a new chat name in the existing **Topic:** field and submit it.
   Verify that the main title and buddy-list alias update after success, but
   the second line still shows only the ID, not the new name.
4. Switch tabs again, refresh the chat information, close/reopen the chat,
   and reconnect: the ID stays correct and the human title is retained.
5. Check an incoming-message auto-open and a read-only chat too; an IM must
   still look and behave as before.

Pidgin 2.14.14 shares the topic with its subtitle: the **Topic:** entry initially
contains the ID, so replace that text with the desired name to rename the chat.
This checklist has not been executed as part of the headless automated run.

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

The real-account checks are described in `docs/m1-test-checklist.md`,
`docs/m2-test-checklist.md`, and `docs/m4-test-checklist.md`.
