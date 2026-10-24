# M0 test checklist (historical)

M0 is the loadable-protocol skeleton. It does not perform any network requests.
This checklist is kept for history. The current acceptance checks are in
`docs/m1-test-checklist.md`.

## Linux

```sh
meson setup build
ninja -C build
scripts/install-dev.sh
pidgin -d
```

Expected:

- the plugin log contains `openvk: plugin initialized (version 0.1.0)`;
- `Accounts -> Manage Accounts -> Add` lists **OpenVK**;
- selecting OpenVK and clicking Add shows:
  `OpenVK login is not implemented yet. This is the M0 skeleton plugin.`
- the protocol icon is visible. Pidgin 2 reads protocol icons from its compiled-in
  data directory; if the icon is missing, run the `doas install` commands printed by
  `scripts/install-dev.sh`.

## Windows 7

Inputs:

- `pidgin-2.14.14-offline.exe`;
- `openvk.dll` (32-bit, built by `scripts/build-win32.sh`);
- `openvk-16.png`, `openvk-22.png`, `openvk-48.png`, and
  `install-openvk-test.cmd` from the test share.

Steps:

1. Install Pidgin 2.14.14.
2. Close Pidgin if it is running.
3. Run `install-openvk-test.cmd`. It copies:
   - `openvk.dll` to `%APPDATA%\.purple\plugins\openvk.dll`;
   - `openvk-16.png`, `openvk-22.png`, and `openvk-48.png` to
     `<Pidgin install>\pixmaps\pidgin\protocols\{16,22,48}\openvk.png`.

   Each file has the exact size of its destination directory. Pidgin does not
   scale protocol icons; a 48x48 file in the `16` directory is displayed at
   48x48.
   Pidgin 2 on Windows uses the Pidgin installation root as its data directory,
   not `%APPDATA%\.purple`. If the script cannot write the icon, run it as
   administrator from the same Windows account, or copy the three files into
   the matching directories manually.
4. Start Pidgin.
5. Open `Accounts -> Manage Accounts -> Add`.
6. Confirm that **OpenVK** appears in the protocol list with the OpenVK logo
   icon.
7. Select OpenVK and click Add. For M0, any non-empty placeholder values are
   enough (for example `testuser` / `testpass`); no network request is made.
8. Confirm the expected M0 error appears.

Useful checks on the DLL:

```sh
file openvk.dll
# PE32 executable for MS Windows 4.00 (DLL), Intel i386

objdump -p openvk.dll | grep 'DLL Name'
# libglib-2.0-0.dll, libpurple.dll, KERNEL32.dll, msvcrt.dll

objdump -p openvk.dll | grep purple_init_plugin
```

The DLL must be 32-bit and must not import libsoup, json-glib, libgcc, UCRT, or
`api-ms-win-crt-*`.

## Reporting

A screenshot of the protocol list and the error dialog is enough. Do not paste
credentials or message contents into the chat or logs.
