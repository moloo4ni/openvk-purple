# M1 test checklist

M1 covers the HTTP/API layer and account authentication. Messaging, history,
chats, presence, and avatars are not part of this milestone and are still
placeholders.

Current status:

- Linux build and unit tests: passing.
- Mock-server login tests: password, token, 2FA, wrong password, wrong 2FA,
  HTML, invalid JSON, IM-disabled error, connection refused, invalid API base,
  30-second timeout, and cancellation: passing.
- Real HTTPS error path: passing against `https://api.openvk.org`.
- Real password login: passed in Pidgin on Windows 7. Pidgin showed
  **Доступен** and the user reported no errors.
- Real token login: not run. Token mode is covered by the mock server.
- Real 2FA: not run. The test account does not have 2FA enabled.
- Windows debug-log leak check and final screenshot: not recorded.
- Exact Windows DLL build used for the real login: not recorded; the then-current
  copy in the development machine's local Windows test share (referred to in
  old notes as `win7share`, not part of this repository) was the latest 32-bit
  build from this repository.

## Linux build and automated tests

```sh
meson setup build
ninja -C build
meson test -C build --print-errorlogs
```

Expected:

- the Meson summary shows the libpurple and GLib versions used for the build;
- `test-json` passes;
- `test-api` passes;
- the build has no compiler warnings.

Install the development plugin:

```sh
scripts/install-dev.sh
```

Expected log line after starting Pidgin:

```text
openvk: plugin initialized (version 0.1.0)
```

## Linux mock-server tests

Start the server:

```sh
python3 tests/mock-server.py --port 18080
```

Use the account settings and scenario table from `tests/README.md`. Check the
following:

- [ ] password login with `alice` / `secret` reaches `PURPLE_CONNECTED`;
- [ ] the display name is `Alice Tester`;
- [ ] token login with `test-access-token-42` reaches `PURPLE_CONNECTED`;
- [ ] wrong password shows a readable authentication error;
- [ ] wrong token shows a readable authentication error;
- [ ] HTML response shows the API-base hint;
- [ ] invalid JSON shows the invalid-response error;
- [ ] token `token-im-disabled` shows the IM-disabled error;
- [ ] connection refused shows a network error;
- [ ] an invalid API base shows an invalid-settings error;
- [ ] username `timeout` shows the 30-second timeout error;
- [ ] closing Pidgin while a request is pending exits without a crash.

For the 2FA cases, restart the server with `--2fa`:

- [ ] `alice` / `secret` opens the two-factor prompt;
- [ ] code `123456` finishes the login;
- [ ] a wrong code opens the prompt again;
- [ ] three wrong codes produce the retry-limit authentication error;
- [ ] cancelling the prompt produces the login-cancelled error.

Expected debug lines include:

```text
openvk: login requested (auth mode password)
openvk: login: password mode, API base http://127.0.0.1:18080
openvk: http: POST http://127.0.0.1:18080/token
openvk: authenticated as user 42
```

The mock server log should show only method paths, form keys, and whether a
bearer token was present. It must not contain `secret`, `test-access-token-42`,
or `123456`.

## Credential-leak checks

With Pidgin debug logging enabled:

```sh
grep -aE 'secret|test-access-token-42|123456|000000' /path/to/pidgin.log
```

Expected: no matches.

The temporary Pidgin profile will contain the test password in `accounts.xml`.
That file is written by Pidgin because **Remember password** is enabled. It is
not written by the plugin. Delete the temporary profile after testing and never
commit it.

The plugin itself must not create any credential files. Check:

```sh
find /tmp/openvk-pidgin-test -maxdepth 2 -type f -print
```

Only Pidgin's normal profile files should appear.

## Real OpenVK account tests

The password item was completed on 2026-10-24 in the Windows 7 VM. The
remaining items need a real token and, for the 2FA item, an account with 2FA
enabled. Use `https://api.openvk.org`, not the mock server.

Recorded result:

- Password mode connected a real OpenVK account in Pidgin on Windows 7.
- Pidgin showed **Доступен**; the user reported no errors.
- The test account does not have 2FA enabled.
- The exact DLL build used was not recorded. The then-current copy in the
  development machine's local Windows test share (`win7share`, not part of
  this repository) was the latest 32-bit build from this repository.
- Token mode, wrong-password, revoked-token, debug-log, and screenshot checks
  were not part of this run.

Checklist:

- [x] password login succeeds;
- [x] the Pidgin account goes online (status **Доступен**);
- [ ] the display name matches the OpenVK profile (not separately recorded);
- [ ] token login succeeds with a fresh token;
- [ ] password + 2FA succeeds (the test account has no 2FA);
- [ ] a wrong password gives a clear authentication error;
- [ ] a revoked or mistyped token gives a clear authentication error;
- [x] the 30-second timeout is not hit during a normal login;
- [ ] the plugin log contains no password or token (not separately checked).

If the instance has the IM service disabled, record the exact error and whether
the plugin's IM-disabled explanation appears.

## Windows 7 acceptance

Build the latest DLL on Linux:

```sh
scripts/build-win32.sh
file build-win32/openvk.dll
objdump -p build-win32/openvk.dll | grep 'DLL Name'
```

Expected:

```text
PE32 executable for MS Windows 4.00 (DLL), Intel i386
```

The import list must be exactly the expected Pidgin runtime DLLs, usually:

```text
KERNEL32.dll
libglib-2.0-0.dll
libpurple.dll
msvcrt.dll
```

There must be no `libsoup`, `json-glib`, `libgcc`, `ucrt`, or
`api-ms-win-crt-*` import.

In the Windows 7 VM:

1. Close Pidgin.
2. Copy `openvk.dll` to `%APPDATA%\.purple\plugins\openvk.dll`.
3. Install the three exact-size protocol icons (manually, or with your own
   copy command; the development machine used a private test-share script
   that is not part of this repository).
4. Start Pidgin from a command prompt with `pidgin.exe -d`.
5. Add an OpenVK account with `https://api.openvk.org`.
6. Test password login. This passed on 2026-10-24: Pidgin showed **Доступен**.
7. Test token login and password + 2FA when a token or 2FA-enabled account is
   available. Token login was not run; 2FA could not be tested because the
   account has no 2FA.
8. Confirm that the account goes online. Confirmed for password mode.
9. Confirm that the debug log has the `openvk` lines and no password or token.
   Not recorded for the 2026-10-24 run.
10. Take a screenshot of the online account. Do not include credentials or
    private messages in the screenshot. Not recorded for the 2026-10-24 run.

Optional: run the mock server on the Linux host and use
`http://<lan-ip>:18080` from the VM. The wildcard bind alone is not
enough: the mock must also advertise an address the guest can reach, so
start it with both:

```sh
python3 tests/mock-server.py --host 0.0.0.0 --port 18080 \
    --advertise http://<lan-ip>:18080
```

Replacing `<lan-ip>` with your Linux host's actual LAN address shown by
`ip -4 addr show`. This exercises the non-local plain-HTTP warning and
lets the Windows build be tested without a real account. See "Running the
mock for the Windows VM" in `tests/README.md` for the firewall and
guest-side checks. Bind it only on a trusted LAN and stop it after
testing; it accepts fixed test credentials.

## Out of scope for M1

These checks belong to M2 and later:

- opening a personal dialog;
- sending/receiving a message;
- opening a group chat;
- history;
- typing;
- avatars;
- presence changes;
- longpoll.

For M1, the IM and chat callbacks should show a clear "not implemented yet"
notice rather than failing silently.

## Reporting

Include:

- the Pidgin and libpurple versions;
- the plugin version and whether it is the Linux `.so` or Windows `.dll`;
- the API base host (not a token or password);
- the error text shown by Pidgin;
- the relevant `openvk` debug lines, with credentials removed.

Never paste a password, access token, `accounts.xml`, or private message text.
