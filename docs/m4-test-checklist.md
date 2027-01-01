# M4 group chat checklist

M4 adds OpenVK group chats on top of the M3 personal-message support.

## Server contract the code is built against

The checks use [OpenVK](https://github.com/OpenVK/openvk/tree/35158d88)
and [OpenVK-IM](https://github.com/OpenVK/openvk-im/tree/9af1b27)
as references. Deployed instances may differ.

Confirmed from the sources:

- Chat peer ids are `2000000000 + chat_id` on the wire, both in `messages.*`
  parameters and in long-poll events.
- `messages.getConversationMembers(peer_id, extended)` is restricted to
  **active** members by the IM service: a left/kicked user gets OpenVK error
  917. The PHP layer adds `title`, `state`, `members`, and `admin_ids` to
  `chat_settings`.
- `messages.getHistory(peer_id, ...)` stays readable for **past** members and
  requires a member row at all (error 917 for non-members). Default ordering is
  newest first, `count` is capped at 200.
- `messages.removeChatUser(chat_id, user_id)` removes the account itself when
  `user_id` is the caller, writes a `left the chat` service message, and
  answers `response: 1`.
- `messages.addChatUser(chat_id, user_id)` exists, but the PHP frontend also
  requires the invited user to be a **friend** of the inviter (error 15
  otherwise). Inviting strangers fails on real instances.
- Long-poll event 4 (version 3) is
  `[4, message_id, flags, peer_id, ts, "", text, attachments, random_id, extra]`
  with the sender in `attachments.from`. For group chats `peer_id` is the
  2000000123-style id.
- Member and title changes are reported **as event-4 service messages** with
  `attachments.source_act` (`chat_invite_user`, `chat_invite_user_by_link`,
  `chat_kick_user`, `chat_moderator_add`, `chat_moderator_remove`,
  `chat_create`, `chat_title_update`, `chat_photo_update`, `chat_photo_remove`,
  `chat_pin_message`, `chat_unpin_message`) and `source_mid` (the affected
  user id, as a string).
- Event 51 is `[51, chat_peer_id, self]` (the full peer id, not the local chat
  id). It is emitted for pins and moderator changes, **not** for kicks and
  invites. Event 52 is emitted by `messages.editChat`, but as `[52, 0, 0]` on
  the current master (the service pushes a `ChatSomethingChangedEvent` under
  the `chat_update` type, which decodes with zeroed ids). The plugin treats a
  52 event without a usable chat id as a no-op and relies on the event-4
  service messages instead.
- `messages.getLongPollServer(need_pts, lp_version, use_ssl)` returns
  `{key, server, ts, pts, unread_count}`; `server` carries no scheme (the PHP
  frontend strips it). The long-poll transport answers `ts` + `updates`, and
  `failed: 1|2` for stale keys (a new `ts` is attached for `failed: 1`).

Not verified against a real server (see the unchecked items at the bottom):
the exact payload shape on the deployed instance, the event ordering, and the
behavior of instances that do not run the IM service at all.

## Automated coverage

Run:

```sh
meson compile -C build
meson test -C build --print-errorlogs
python3 -m py_compile tests/mock-server.py
```

The `test-chat` binary covers:

- `#chat<id>` parsing and `2000000000 + chat_id` peer mapping;
- member extraction from `response.items` and the `chat_settings.members`
  fallback;
- empty member lists (authoritative) versus missing member data (keep the
  current list);
- `is_admin` / `is_owner` flags, with `admin_ids` as a fallback;
- `state` = `in` / `left` / `kicked`, the boolean flags, and read-only
  `can_write` reasons 915/916;
- version-3 long-poll event-4 layout: text at index 6, attachments at index 7,
  and the older index-5 text fallback;
- event-4 outgoing flag and `attachments.from` sender;
- event 51 (raw or full chat ID) and event 52 chat-ID extraction;
- event-4 service actions: `source_act` extraction, string or numeric
  `source_mid`, member/metadata action classification;
- the chat access-denied codes used for the read-only reopen fallback
  (917, and 15 when the message is not the IM-disabled notification);
- the regression test that closing a chat window stays local: after
  `openvk_chat_window_closed()` no `chat_leave_requests` entry, no HTTP
  request, and the cached chat entry survive; and
- per-message deduplication keys.

The `test-lifecycle` binary drives the **real libpurple 2.14 conversation
engine** linked against the real plugin sources. It registers a protocol
whose `PurplePluginProtocolInfo` is a copy of `openvk_prpl_info` — so
`chat_leave`, `normalize`, `get_chat_name` and the rest ARE the plugin
functions — with only `login`/`close` swapped for offline stubs.  It then
creates a chat with `serv_got_joined_chat()` and closes it with the genuine
`purple_conversation_destroy()`.  This mirrors the chain visible in the
vendored libpurple sources (`#if 0` removed, the active code below calls
`serv_chat_leave()` then `serv_got_chat_left()`) and proves:

- closing a non-left chat **does** run `openvk_chat_leave()` (its debug line
  appears exactly once) **and** the core then emits `chat-left`; the plugin
  callback schedules no request whatsoever (`requests`, `chat_leave_requests`,
  `chat_refresh_requests`, `chat_topic_requests` all stay empty);
- a close/reopen/close cycle works with the same guarantees on each pass;
  `purple_find_chat()` returns NULL after each close;
- closing a chat that was already marked left (an explicit leave or a kick
  sets that flag) skips `openvk_chat_leave()` because of the core's
  `purple_conv_chat_has_left()` guard — no duplicate anything, no leftover
  request.  (Per-conversation plugin data — the history flags and the
  deduplication table — is released via the `deleting-conversation` signal,
  and in-flight requests resolve the conversation by id again at response
  time, so a closed window cannot leave dangling pointers behind.)

The `test-api` binary checks that chat membership, leave, invite, and title
calls send `chat_id` (not `peer_id`) and that chat sends use the
`2000000000 + chat_id` peer ID. `test-json` additionally checks that JSON
booleans are accepted by the numeric helper.

These tests use stubs and pure helpers, with the exception of
`test-lifecycle`, which runs the genuine libpurple conversation engine.
None of them starts a Pidgin UI, so the close/leave behavior still needs the
manual Pidgin runs below in addition to the regression tests above.

The explicit-leave request flow (exactly one `messages.removeChatUser` per
menu click while a leave is in flight, the in-flight guard in
`openvk_chat_leave_remote()`, and the `serv_got_chat_left()` +
`purple_conversation_destroy()` libpurple state update in the response
callback) is verifiable from the sources, but producing a live HTTP request
needs the mock-server runs below — the unit tests cannot fake libpurple's
HTTP fetch layer.

## Manual mock-server run

Start the mock server and Pidgin as described in `tests/README.md`. The
long-poll sequence is one event per request; restart the mock to replay it.
The M4 checks:

- [ ] Joining `#chat123` shows title `Test chat`, members `u42`, `u7`, `u8`;
      `u42` is an operator (admin).
- [ ] Both mock history messages appear in the right order.
- [ ] An outgoing chat message appears exactly once.
- [ ] The mock log shows `messages.send` with `peer_id=2000000123`.
- [ ] Long-poll event 51 changes the title to `Updated chat` and refreshes the
      member list.
- [ ] Closing the window makes **no** `messages.removeChatUser` request (the
      mock log is the evidence).
- [ ] The next group-chat event 4 (`Incoming from the mock chat`, request
      count 3) reopens the window even though it was closed.
- [ ] The `source_act=chat_title_update` event (count 4) renames the chat to
      `Renamed chat` and refreshes members.
- [ ] Reopening a closed window restores members and history.
- [ ] **Leave OpenVK chat** sends `chat_id` and `user_id` to
      `messages.removeChatUser`, then closes the window.
- [ ] A failing leave request keeps the window open and shows an error.
- [ ] After the leave, the member listing answers error 917, and opening
      `#chat123` again shows a **read-only** window with the history and a
      note that the account is not a member; the input must refuse to send.
- [ ] The `source_act=chat_kick_user` / `source_mid=42` event (count 5) marks
      the open window read-only.
- [ ] **Sync repro (M4 follow-up):** with the `u7` dialog window open, the
      own-message event 4 with the outbox flag (`Sent from the web client`,
      request count 6) appears in that window **immediately, once, as the
      account's own outgoing text** — not only after a close/reopen.
- [ ] The same for `#chat123` opened (`Sent from the web chat`, count 7).
- [ ] A message typed **in Pidgin** right after that still appears once:
      its own long-poll echo must not duplicate it.
- [ ] Restarting the mock server replays the sequence; the previously
      shown own-chat message appears once from the history on a reopen.

## Real OpenVK checks (not yet performed)

The project has only been exercised against the local mock for M4. A real
instance is still required for these items:

- [ ] `messages.getConversationMembers` returns `response.items` with
      `member_id`, `is_admin`, and `is_owner`.
- [ ] The configured API version accepts the event-4 layout used here (text at
      index 6, attachments at index 7).
- [ ] Event 51 payloads match the parser (`[51, peer_id, self]`), event-4
      service messages (`source_act`) arrive for member and title changes, and
      the chat window refreshes from them.
- [ ] `messages.addChatUser` / `messages.removeChatUser` accept `chat_id`
      (OpenVK-specific; stock VK uses this form too, but verify the instance).
- [ ] Inviting a non-friend fails with error 15 on the real frontend
      (friend requirement).
- [ ] Removing the account from a chat via **Leave OpenVK chat** succeeds and
      the chat no longer lists the account for another participant.
- [ ] Closing and reopening a window on a real server does not remove the
      account and does restore history.
- [ ] A left chat reopened on a real server opens read-only: the member
      listing answers 917, the history still loads.
- [ ] A kick against the account on a real server turns the window read-only
      via the `chat_kick_user` service message.
- [ ] The Windows 7 VM loads the M4 DLL and can join, send, close, reopen, and
      leave a real chat.

Record the OpenVK version, API version, and Pidgin version with the results.
The local contract check above was done against openvk ~`35158d88` and
openvk-im master `9af1b27`; a deployed server may run different versions. Do
not put tokens, passwords, private messages, or chat titles into a report
unless the participants agree.
