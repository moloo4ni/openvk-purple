# Windows 32-bit build

Pidgin 2.14.14 for Windows is a 32-bit PE32 application, even on 64-bit
Windows. Its offline installer bundles GTK+ 2.24.10 with GLib 2.28.8. That
bundle does not contain libsoup3 or json-glib, so the plugin deliberately uses
libpurple's built-in HTTP client and a vendored copy of cJSON instead.

The Windows build is cross-compiled from Linux with MinGW-w64.

M4 includes personal messaging and group chats. The Windows DLL cross-build
has been verified. Messaging and group chats still need testing in Pidgin
on Windows 7. See the [M4 checklist](m4-test-checklist.md).

## Why `_USE_32BIT_TIME_T` is required

`libpurple.dll` in the Pidgin 2.14.14 Windows build imports the 32-bit
`localtime` and `mktime` functions from `msvcrt.dll`. The plugin passes
`time_t` values to libpurple callbacks such as `serv_got_im`. If the plugin
were built with 64-bit `time_t`, the stack/ABI layout would not match and
Pidgin could crash. Always compile the Windows plugin with:

```
-D_USE_32BIT_TIME_T
```

## Inputs

`scripts/fetch-win32-deps.sh` downloads and extracts:

- `pidgin-2.14.14-win32-bin.zip` — `libpurple.dll` and Pidgin binaries;
- `gtk+-bundle_2.24.10-20120208_win32.zip` — GLib 2.28.8 headers and import
  libraries;
- `pidgin-2.14.14.tar.bz2` — libpurple headers.

They are stored in `.deps/win32/` by default (`OPENVK_WIN_DEPS` overrides
the location). The script:

1. checks for every tool it will use this run — `curl` for downloading,
   `7z` for the two zips, `tar` and `bzip2` for the source tarball,
   `sha256sum` for verification — and exits with the missing commands, why
   each is needed and the Arch package names (`curl 7zip tar bzip2`)
   **before** downloading anything. A complete healthy cache skips the
   download/extract tools entirely and only verifies checksums;
2. verifies each archive (cached or freshly downloaded via a temporary
   `*.part` file) against a pinned SHA-256 from the publishers (the pidgin
   files from the official Pidgin `.sha256sum`/`.asc` artifacts, the GTK
   bundle — published by GNOME without checksums — from independent
   third-party pins, see the comments in the script); a mismatch aborts
   with the exact recovery command and never deletes anything itself;
3. extracts each component into a staging directory first and publishes it
   only after the files `scripts/build-win32.sh` really uses are present
   (`libpurple.dll`; the GLib headers roots and the three
   `lib*-2.0.dll.a` import libraries; the libpurple headers). A half-extracted
   directory is detected and rebuilt from the verified archive, its damaged
   old copy is kept as `*.broken-<timestamp>`.

Repairing a damaged cache needs no extra commands: re-run
`scripts/fetch-win32-deps.sh`. It fixes only what is broken, leaves healthy
components and archives untouched, and does not re-download anything
needlessly. To investigate a reported discrepancy in the downloaded archives,
follow the `rm '<archive>'` command the script prints, then re-run.

## Build

```sh
scripts/fetch-win32-deps.sh
scripts/build-win32.sh
```

The build script:

1. generates `libpurple.def` from the export table of `libpurple.dll`;
2. creates `libpurple.dll.a` with `i686-w64-mingw32-dlltool`;
3. compiles the plugin with `-D_USE_32BIT_TIME_T -D_WIN32_WINNT=0x0601`;
4. links with `-static-libgcc -mcrtdll=msvcrt-os` (Arch's MinGW defaults to
   UCRT, while Pidgin 2.14.14 and Windows 7 use `msvcrt.dll`);
5. verifies the PE architecture and runtime imports.

The output is `build-win32/openvk.dll`. The expected runtime imports are
`KERNEL32.dll`, `libglib-2.0-0.dll`, `libpurple.dll`, and `msvcrt.dll`. The
script fails if libsoup, json-glib, libgcc, UCRT, or `api-ms-win-crt-*` appears.

## Install in the VM

1. Install Pidgin 2.14.14 offline in the Windows 7 VM.
2. Copy `openvk.dll` into the VM with any transfer method (shared folder,
   USB drive, download link, ...).
3. Put it in `%APPDATA%\.purple\plugins\openvk.dll`.
4. Start Pidgin from a command prompt:

   ```bat
   pidgin.exe -d
   ```

5. Check that the OpenVK protocol appears in the account type list and that
   the debug log contains the `openvk` lines.
6. Add an account with `https://api.openvk.org` and test password login,
   token login, and password + 2FA. See `docs/m1-test-checklist.md`.
7. Test the M2 buddy list, avatars, presence, and room list with a real account
   or the mock server. See `docs/m2-test-checklist.md`.

### Protocol icon

Pidgin 2 on Windows resolves its compiled-in data directory to the Pidgin
installation root, not to the user profile. Each size directory must contain a
PNG with exactly that size:

```
data/openvk-16.png  ->  <Pidgin install>\pixmaps\pidgin\protocols\16\openvk.png
data/openvk-22.png  ->  <Pidgin install>\pixmaps\pidgin\protocols\22\openvk.png
data/openvk-48.png  ->  <Pidgin install>\pixmaps\pidgin\protocols\48\openvk.png
```

Pidgin loads the file without scaling it. A 48x48 icon in the `16` directory is
displayed at 48x48 and breaks the protocol list layout.

Copy the PNGs into those directories manually (a private test-share helper
script did this on the development machine, but it is not part of this
repository). If Pidgin is
installed under `Program Files`, run as administrator or copy the
files manually. Restart Pidgin after changing the icons. The icon is optional,
but it is included in the test share and should be present for the final test.

## Troubleshooting

- **"The specified module could not be found"** — the DLL was linked against a
  runtime DLL that is not present. Check the import table with
  `objdump -p openvk.dll` and compare it with Pidgin's own DLLs.
- **Pidgin crashes on login** — verify `_USE_32BIT_TIME_T` and that the plugin
  is 32-bit (`file openvk.dll`).
- **Plugin is not listed** — check that the file is in the `plugins`
  directory, has a `.dll` extension, and that Pidgin was restarted.
- **Protocol icon is too large** — the file in the `16` directory is not 16x16.
  Pidgin does not scale protocol icons; install `openvk-16.png` as
  `pixmaps\pidgin\protocols\16\openvk.png`.
- **No `openvk` debug lines** — start Pidgin with `-d` from a command prompt;
  the shortcut may not pass arguments.
- **Invalid API base URL** — use an API base such as
  `https://api.openvk.org`, not a web page URL. Do not add a query, fragment,
  username, or password; the port must be numeric and in range.
- **Login fails with error 28** — check the OpenVK login and password. In token
  mode, the token is invalid or revoked; create a new one.
- **Two-factor prompt keeps appearing** — the code is wrong or expired. TOTP
  codes change every 30 seconds; the plugin allows three attempts.
- **The account goes offline after a timeout** — the API did not answer within
  30 seconds. Check the network and the instance status, then reconnect.
- **Credentials in `accounts.xml`** — Pidgin stores the password or token there
  when **Remember password** is enabled. The plugin does not write credential
  files. Delete the profile after testing or use token mode with a revocable
  token.
