<div align="center">

<img src="assets/banner.svg" alt="velloreg" width="100%">

**Pinned clipboard registers for KDE Plasma.**
A tray icon next to Klipper. One click opens it, another click copies.

![C17](https://img.shields.io/badge/C-17-bd93f9?style=flat-square&logo=c&logoColor=white)
![clang](https://img.shields.io/badge/built%20with-clang-282a36?style=flat-square&logo=llvm)
![KDE Plasma](https://img.shields.io/badge/KDE%20Plasma-6%20·%20Wayland-ff79c6?style=flat-square&logo=kde&logoColor=white)
![single file](https://img.shields.io/badge/main.c-single%20file-50fa7b?style=flat-square)
![license](https://img.shields.io/badge/license-MIT-6272a4?style=flat-square)

</div>

<table>
  <tr>
    <td align="center"><img src="assets/screenshots/list.png" width="290" alt="Register list"></td>
    <td align="center"><img src="assets/screenshots/search.png" width="290" alt="Search"></td>
    <td align="center"><img src="assets/screenshots/editor.png" width="290" alt="New secret register"></td>
  </tr>
  <tr>
    <td align="center"><sub>Your registers, with KWin blur.<br>Hover a row for its actions.</sub></td>
    <td align="center"><sub>Type to filter, <kbd>Enter</kbd> copies.<br>Secrets are matched by name only.</sub></td>
    <td align="center"><sub>Secret registers stay hidden<br>and out of Klipper's history.</sub></td>
  </tr>
</table>

## The idea

A CPU keeps what it uses all the time in **registers**: few, fixed, always at
hand. `velloreg` does the same for your clipboard. Klipper keeps the history,
which comes and goes. Registers `r0`, `r1`, `r2`… keep what you **always** need:
emails, commands, addresses, tokens and passwords.

```text
$ velloreg --list
r0   text     personal email
r1   text     ssh prod
r2   secret   github token
```

## Features

- **Tray icon** next to Klipper <img src="assets/screenshots/tray.png" height="24" alt="tray icon">.
  Click to open and close.
- **Native Plasma popup**: anchored to the panel (layer-shell), rounded
  corners, **KWin blur** and the Dracula palette.
- **Search as you type** by name, content or register (`r2`).
  <kbd>↓</kbd> moves to the list, <kbd>Enter</kbd> copies, <kbd>Esc</kbd> closes.
- **Store, edit, reorder and delete** from the popup. Row actions appear on
  hover, and delete asks for a second click.
- **Secret registers**:
  - shown as `••••••••`, and search never looks at their content;
  - copied with the `x-kde-passwordManagerHint=secret` hint, so **Klipper
    keeps them out of its history**;
  - **cleared from the clipboard after 30 seconds**.
- **One data file**: `~/.velloreg`, a JSON array with mode `600`. Edit it by
  hand if you like; the popup reloads on its own.
- **One source file**: `main.c`, C17, built with clang and hardened flags
  (FORTIFY, stack protector, PIE, full RELRO).

## Requirements

| | tested with |
|---|---|
| OS | Debian 13 (trixie) |
| Desktop | KDE Plasma 6.3 on **Wayland** (KWin) |
| Compiler | clang 19 |
| Libraries | GTK 3.24, gtk-layer-shell 0.9, json-glib 1.10, wayland-client 1.23 |

It should work on any distro with Plasma 6 on Wayland. On X11 or another
desktop it still runs, but without the panel-anchored popup and the blur.

## Install

```bash
git clone https://github.com/Colgate13/velloreg.git
cd velloreg
make deps      # install build dependencies (Debian/Ubuntu, uses sudo)
make install   # build, install to ~/.local/bin and start at login
velloreg &     # start it now (later logins start it automatically)
```

`make install` does three things:

1. copies the binary to `~/.local/bin/velloreg`;
2. installs the icons to `~/.local/share/icons/hicolor/scalable/apps/`;
3. creates `~/.config/autostart/velloreg.desktop`, so it starts at login.

Use `make link` instead to symlink the binary to your checkout (handy while
hacking on it), or `make install PREFIX=/opt/velloreg` to install elsewhere.

## Usage

| action | how |
|---|---|
| open / close | click the tray icon, or `velloreg --toggle` |
| copy | click a register, or search and press <kbd>Enter</kbd> |
| store a new one | the `+` button |
| edit / move / delete | hover a register |
| list from a terminal | `velloreg --list` (never prints secret contents) |
| quit | `velloreg --quit` |

Tip: bind `velloreg --toggle` to a shortcut in *System Settings → Shortcuts*.
Without a tray click to place it, the popup opens where it was last shown, or on
the primary monitor.

## The `~/.velloreg` file

```json
[
  { "label": "personal email", "text": "you@example.com", "secret": false },
  { "label": "github token",   "text": "ghp_xxxxxxxx",    "secret": true }
]
```

- `label` and `text` are strings; `secret` is `true` or `false`.
- Writes are atomic (temp file, `fsync`, `rename`) with mode `600`.
- **velloreg never overwrites a file it could not read.** If the JSON is
  invalid, a field has the wrong type (for example `"secret": "true"` in
  quotes) or there is a null character, the popup shows the problem and saves
  nothing until you fix it.
- Changes made elsewhere (an editor, a script, a sync tool) are reloaded before
  anything is written. If the register you were editing changed underneath you,
  your text is saved as a new register, so nothing is lost.

> [!WARNING]
> Contents are stored in **plain text** in your home directory, protected only
> by mode `600`. For passwords that really matter, use a password manager such
> as KeePassXC. Never commit `~/.velloreg` anywhere.

## Security

- Secrets stay out of Klipper's history, are cleared from the clipboard after
  30 s and are wiped from memory (`explicit_bzero`) once no longer needed.
- The process marks itself non-dumpable (`PR_SET_DUMPABLE=0`): no core dumps
  and no `ptrace` from other processes of the same user.
- The tray's D-Bus interface can only open and close the popup. No register
  content ever goes over D-Bus.
- Pastes are written without blocking the UI, so a client that never reads its
  pipe cannot freeze the app.

## Make targets

```text
make            build ./velloreg (release, hardened)
make debug      build ./velloreg-debug with ASan, UBSan and test hooks
make run        build and run in the foreground
make deps       install build dependencies (apt)
make install    install to ~/.local/bin, icons and autostart
make link       same, but symlink the binary to this checkout
make uninstall  remove binary, icons and autostart (keeps ~/.velloreg)
make format     format with clang-format (LLVM style)
make lint       static analysis with clang --analyze
make help       list everything
```

## How it works

Everything lives in `main.c`, split into sections:

| piece | how |
|---|---|
| tray icon | `StatusNotifierItem`, implemented directly on GDBus |
| popup | GTK 3 + `gtk-layer-shell`, placed from the click coordinates |
| blur | KWin's `org_kde_kwin_blur` protocol, with a rounded-corner region |
| copy | `wlr-data-control` (the protocol Klipper uses), with GTK as a fallback |
| data | `json-glib`, atomic writes, `GFileMonitor` to reload |
| single instance | `GApplication` (`com.velloware.velloreg`) |

## Uninstall

```bash
make uninstall
rm ~/.velloreg   # only if you also want to delete your registers
```

## License

[MIT](LICENSE).

The Wayland interface tables in `main.c` are written from the protocol
definitions of KDE's `org_kde_kwin_blur` ([plasma-wayland-protocols](https://invent.kde.org/libraries/plasma-wayland-protocols))
and wlroots' `wlr-data-control` ([wlr-protocols](https://gitlab.freedesktop.org/wlroots/wlr-protocols)).
