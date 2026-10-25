# M2 test checklist

M2 covers personal-dialog discovery, the buddy list, presence, avatars, and the
room list. Sending and receiving message bodies, opening chats, history, typing,
and attachments are M3 and later.

Current status (2026-10-25):

- Linux build and unit tests: passing (`test-json`, `test-api`, `test-peers`).
- Linux mock-server M2 run under Xvfb: passing.
- Windows 7 M2 run: not run yet.
- Real OpenVK M2 run: not run yet. The real account has not been used to verify
  the conversation list, avatars, presence events, or the room list.

## Linux build and automated tests

```sh
meson setup build
meson compile -C build
meson test -C build --print-errorlogs
```

Expected:

- three tests pass: `json`, `api`, and `peers`;
- the build has no compiler warnings;
- the plugin still loads and M1 login still works.

## M1 regression

Start the mock server and repeat the basic M1 checks from
`docs/m1-test-checklist.md`:

- [x] password login with `alice` / `secret` (M2 mock run);
- [x] token login with `test-access-token-42` (M2 mock run);
- [ ] 2FA with `--2fa` and code `123456`;
- [ ] wrong password (M1 run, not repeated in M2);
- [ ] wrong token (M1 run, not repeated in M2);
- [ ] IM-disabled instance (M1 run, not repeated in M2);
- [ ] HTML response (M1 run, not repeated in M2);
- [ ] invalid JSON (M1 run, not repeated in M2);
- [ ] connection refused (M1 run, not repeated in M2);
- [ ] invalid API base (M1 run, not repeated in M2);
- [ ] 30-second timeout (M1 run, not repeated in M2);
- [ ] close Pidgin while a request is pending (M1 run, not repeated in M2).

The M2 change only adds the conversation request after `users.get`; the mock
server now implements `messages.getConversations` so successful logins still
reach the connected state.

## Linux mock M2 tests

Start the server with an online event:

```sh
python3 tests/mock-server.py --port 18080 --presence online
```

Use the account settings from `tests/README.md`. Check:

- [x] password login reaches the connected state;
- [x] the buddy list contains `u7`, `u8`, `club456`, and the chat `#chat123`;
- [x] `u7` is displayed as `Bob Online`;
- [x] `u8` is displayed as `Carol Offline`;
- [x] `club456` is displayed as `Test community`;
- [x] `#chat123` is displayed as `Test chat`;
- [x] the chat is a chat entry, not a buddy;
- [x] the colored avatars for users 7, 8, and community 456 are downloaded and
      displayed;
- [x] event 8 changes `u7` to online;
- [x] the room list shows `#chat123` with the title `Test chat`;
- [x] the room-list join button passes `chat_id=123` to `openvk_join_chat` and
      still shows the M3 "not implemented" notice.

Repeat with an offline event:

```sh
python3 tests/mock-server.py --port 18080 --presence offline
```

- [x] event 9 changes `u7` to offline;
- [x] Pidgin hides `u7` again when offline buddies are not shown.

Optional check with no presence event:

```sh
python3 tests/mock-server.py --port 18080 --presence none
```

- [ ] the account stays connected and no presence change is applied.

Offline buddies and communities are hidden by default. Enable
`Buddies -> Show -> Offline Buddies` before concluding that an entry is missing.

## Avatars and privacy

- [x] avatar requests are GET requests without an `Authorization` header;
- [ ] responses are accepted only for JPEG, PNG, or GIF magic bytes (code
      review, not separately exercised);
- [ ] responses larger than 512 KiB are rejected (code review, not separately
      exercised);
- [ ] at most three avatar downloads run at once (code review, not separately
      exercised);
- [ ] a failed or invalid avatar does not disconnect the account (not
      separately exercised).

The mock avatars are a small colored PNG. A successful download is visible in
the buddy list; offline icons are dimmed by Pidgin.

## Long-poll checks

- [x] `messages.getLongPollServer` is requested with the bearer token;
- [x] the `/nim` long-poll request carries no `Authorization` header;
- [x] the long-poll key is stripped from the plugin's own `openvk` debug log;
- [ ] the 40-second HTTP timeout is used (not separately exercised; the mock
      answers after two seconds);
- [x] an empty long-poll response is followed by a pause, not a tight request
      loop (observed about one request every three seconds with the mock);
- [x] events 8 and 9 update presence;
- [ ] other event types are ignored without an error (code review only).

## Security and log checks

With Pidgin debug logging enabled, run:

```sh
grep -aE 'secret|test-access-token-42|123456' /path/to/pidgin.log
```

Expected: no matches. This was checked in the M2 mock run. The mock log must not
contain the password, token, 2FA code, long-poll key, request bodies, or message
text.

The long-poll key is necessarily in the `/nim` URL. The plugin's own `openvk`
category logs only the path without the query, but libpurple's `util` category
logs the complete fetch URL. A Pidgin debug log can therefore contain the key:

```text
util: Defaulting max download from http://.../nim?key=...&ts=...
```

Do not share a debug log without redacting it. The key is not the bearer token,
but it is still a live session value until the long-poll restarts.

The avatar and long-poll hosts must not receive the bearer token. The plugin
also never logs raw response bodies or its own copy of the full long-poll URL.

## Windows 7 acceptance

Build the 32-bit DLL with the M2 sources:

```sh
scripts/build-win32.sh
file build-win32/openvk.dll
objdump -p build-win32/openvk.dll | grep 'DLL Name'
```

Expected: PE32 i386, with only `KERNEL32.dll`, `libglib-2.0-0.dll`,
`libpurple.dll`, and `msvcrt.dll` among the runtime imports. There must be no
`libsoup`, `json-glib`, `libgcc`, UCRT, or `api-ms-win-crt-*` import.

In the Windows 7 VM:

- [ ] back up the old DLL, then copy `openvk.dll` to
      `%APPDATA%\.purple\plugins\openvk.dll`;
- [ ] keep the three exact-size protocol icons installed;
- [ ] start Pidgin with `pidgin.exe -d`;
- [ ] log in to the mock server or a real account;
- [ ] the buddy list shows dialogs and chats;
- [ ] avatars appear;
- [ ] a presence event changes a buddy's status;
- [ ] the room list loads and shows chat titles;
- [ ] closing Pidgin while requests are active does not crash;
- [ ] the debug log contains no password, token, 2FA code, long-poll key, or
      message text;
- [ ] take a screenshot without credentials or private messages.

## Real OpenVK acceptance

- [ ] the account connects and loads conversations;
- [ ] personal dialogs appear as `u<id>` buddies with profile aliases;
- [ ] communities appear as `club<id>` buddies;
- [ ] group chats appear as `#chat<id>` and in the room list;
- [ ] avatars download from the instance;
- [ ] a real presence change is reflected after a long-poll event;
- [ ] a long-poll failure keeps the account connected and shows the warning;
- [ ] no token or message text appears in the debug log.

## Out of scope for M2

- opening a personal dialog or loading message history;
- sending or receiving message bodies;
- joining a chat or showing occupants;
- typing notifications;
- unread counters;
- attachments and uploads.

For M2, the IM and chat callbacks must still show a clear "not implemented yet"
notice rather than failing silently.

## Reporting

Include:

- Pidgin and libpurple versions;
- the API base host and protocol (never a token);
- the failing step and the exact safe error text;
- the `openvk` debug lines with tokens and long-poll keys removed;
- whether the issue reproduces against the mock server.
