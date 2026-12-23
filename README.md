<div align="center">

<img src="assets/banner.svg" alt="velloreg" width="100%">

**Pinned clipboard registers for KDE Plasma and GNOME.**
One program, no extension: a tray icon or a shortcut opens it, another click
copies.

![C17](https://img.shields.io/badge/C-17-bd93f9?style=flat-square&logo=c&logoColor=white)
![clang](https://img.shields.io/badge/built%20with-clang-282a36?style=flat-square&logo=llvm)
![KDE Plasma](https://img.shields.io/badge/KDE%20Plasma-6%20·%20Wayland-ff79c6?style=flat-square&logo=kde&logoColor=white)
![GNOME](https://img.shields.io/badge/GNOME-Wayland-ff79c6?style=flat-square&logo=gnome&logoColor=white)
![single file](https://img.shields.io/badge/main.c-single%20file-50fa7b?style=flat-square)
![license](https://img.shields.io/badge/license-MIT-6272a4?style=flat-square)
[![ci](https://img.shields.io/github/actions/workflow/status/Colgate13/velloreg/ci.yml?branch=main&style=flat-square&label=ci)](https://github.com/Colgate13/velloreg/actions/workflows/ci.yml)

<img src="assets/demo.gif" width="460" alt="velloreg demo: pin what you copied, search, open at the mouse">

</div>

<table>
  <tr>
    <td align="center"><img src="assets/screenshots/list.png" width="290" alt="Register list"></td>
    <td align="center"><img src="assets/screenshots/search.png" width="290" alt="Search"></td>
    <td align="center"><img src="assets/screenshots/editor.png" width="290" alt="New secret register"></td>
  </tr>
  <tr>
    <td align="center"><sub>Text, images and files, with KWin blur.<br>Hover a row for its actions.</sub></td>
    <td align="center"><sub>Type to filter, <kbd>Enter</kbd> copies.<br>Secrets are matched by name only.</sub></td>
    <td align="center"><sub>Secret registers stay hidden<br>and out of Klipper's history.</sub></td>
  </tr>
  <tr>
    <td align="center"><img src="assets/screenshots/pin.png" width="290" alt="Pinning the clipboard"></td>
    <td align="center"><img src="assets/screenshots/settings-look.png" width="290" alt="Settings: look"></td>
    <td align="center"><img src="assets/screenshots/settings-shortcuts.png" width="290" alt="Settings: shortcuts"></td>
  </tr>
  <tr>
    <td align="center"><sub>What you copied last sits on top:<br>one click pins it as a register.</sub></td>
    <td align="center"><sub>The gear opens the settings:<br>icon, colors, size, blur…</sub></td>
    <td align="center"><sub>Global shortcuts, also listed in<br>System Settings.</sub></td>
  </tr>
</table>

## The idea

A CPU keeps what it uses all the time in **registers**: few, fixed, always at
hand. `velloreg` does the same for your clipboard. Klipper keeps the history,
which comes and goes. Registers `r0`, `r1`, `r2`… keep what you **always** need:
emails, commands, addresses, tokens, passwords, a logo, the files you attach
every week.

```text
$ velloreg --list
r0   text     personal email
r1   text     ssh prod
r2   secret   github token
r3   image    logo
r4   files    q1 planning
```

## KDE Plasma and GNOME

The same program runs on both and uses what each desktop offers. It is not a
Plasma widget or a GNOME extension.

| | KDE Plasma 6 | GNOME |
|---|---|---|
| register list, search, copy, edit, images, files, secrets | yes | yes |
| popup | next to the tray or **at the mouse**, with KWin blur | a window that GNOME places |
| what you copied (the bar on top) | read in the background | read when the popup opens |
| global shortcuts | KDE shortcuts, recorded in the settings | GNOME 48+: GNOME asks once to confirm them (change them in *Settings › Apps › velloreg*). Any version: a custom shortcut that runs `velloreg --toggle` |
| tray icon | next to Klipper | with the AppIndicator extension (built into Ubuntu); a click opens a small menu |
| open from the app menu | yes | yes |

Why the differences: GNOME lets an app read the clipboard only while one of
its windows has the focus, and does not let apps place their own windows or
know where the mouse is. KDE offers all three.

## Features

- **Tray icon** next to Klipper <img src="assets/screenshots/tray.png" height="24" alt="tray icon">.
  Left click opens the popup, middle click pins the clipboard, right click
  opens the settings.
- **Global shortcuts** (regular KDE shortcuts, also in *System Settings*):
  - <kbd>Meta</kbd>+<kbd>Ctrl</kbd>+<kbd>V</kbd> opens the popup next to the tray;
  - <kbd>Meta</kbd>+<kbd>Alt</kbd>+<kbd>V</kbd> opens it **at the mouse pointer**;
  - pin the clipboard without opening anything (unset by default).
- **Pin the clipboard**: what you copied last is shown at the top of the
  popup; one click (or <kbd>Ctrl</kbd>+<kbd>P</kbd>) turns it into a register.
  Things a password manager marks as secret are pinned as secret registers and
  never shown.
- **Text, images and files**:
  - images (PNG, or JPEG converted to PNG) are kept as PNG and pasted back as
    `image/png`;
  - files are kept as references (`file://` URIs) and pasted back as a file
    list, so <kbd>Ctrl</kbd>+<kbd>V</kbd> in Dolphin copies them again.
- **Native Plasma popup**: layer-shell, rounded corners, **KWin blur** and the
  Dracula palette.
- **Search as you type** by name, content, file path or register (`r2`).
  <kbd>↓</kbd> moves to the list, <kbd>Enter</kbd> copies, <kbd>Esc</kbd> closes.
- **Store, edit, reorder and delete** from the popup. Row actions appear on
  hover, and delete asks for a second click.
- **Secret registers**:
  - shown as `••••••••`, and search never looks at their content;
  - copied with the `x-kde-passwordManagerHint=secret` hint, so **Klipper
    keeps them out of its history**;
  - **cleared from the clipboard after 30 seconds** (configurable).
- **Settings window** (the gear, right click on the tray icon, or
  `velloreg --settings`), applied live:

  | page | what |
  |---|---|
  | general | start at login, close after copying, ask before deleting, clipboard bar, notifications, secret timeout, largest item to pin |
  | look | tray icon (monochrome, purple, dark, logo or any icon/file), accent color, opacity, blur, corner radius, size, distance from the panel |
  | shortcuts | record the three global shortcuts, or clear them |
  | storage | where the registers file lives (moved for you), its size and mode |

- **Plain files**: registers in `~/.velloreg` (mode `600`), settings in
  `~/.config/velloreg/config.json`. Both are reloaded when edited by hand.
- **One source file**: `main.c`, C17, built with clang and hardened flags
  (FORTIFY, stack protector, PIE, full RELRO).

## Requirements

| | tested with |
|---|---|
| OS | Debian 13 (trixie) |
| Desktop | KDE Plasma 6.3 on **Wayland** (KWin), GNOME 48 on Wayland |
| Compiler | clang 19 |
| Libraries | GTK 3.24, gtk-layer-shell 0.9, json-glib 1.10, wayland-client 1.23 |

It should work on any distro with Plasma 6 on Wayland, and on GNOME on
Wayland (tested with GNOME 48: shortcuts, clipboard, tray menu through the
AppIndicator extension). On other desktops it falls back the same way as on
GNOME.

## Install

### Debian 13, Ubuntu 24.04+, KDE neon

Download the `.deb` from the [latest release](https://github.com/Colgate13/velloreg/releases/latest), then:

```bash
sudo apt install ./velloreg_*_amd64.deb
```

Open **velloreg** from the app menu, then the gear › *start at login*. On
GNOME 48+ the first start asks you to confirm its shortcut
(<kbd>Ctrl</kbd>+<kbd>Super</kbd>+<kbd>V</kbd>). On older GNOME, such as
Ubuntu 24.04, add a custom shortcut in *Settings › Keyboard* that runs
`velloreg --toggle`.

### From source

```bash
git clone https://github.com/Colgate13/velloreg.git
cd velloreg
make deps      # install build dependencies (Debian/Ubuntu, uses sudo)
make install   # build, install to ~/.local/bin and start at login
velloreg &     # start it now (later logins start it automatically)
```

`make install` does four things:

1. copies the binary to `~/.local/bin/velloreg`;
2. installs the icons to `~/.local/share/icons/hicolor/scalable/apps/`;
3. adds velloreg to the app menu
   (`~/.local/share/applications/com.velloware.velloreg.desktop`; GNOME needs
   it for the shortcuts);
4. creates `~/.config/autostart/velloreg.desktop`, so it starts at login
   (the *start at login* switch in the settings turns this on and off).

Use `make link` instead to symlink the binary to your checkout (handy while
hacking on it), or `make install PREFIX=/opt/velloreg` to install elsewhere.

## Usage

| action | how |
|---|---|
| open / close | click the tray icon, <kbd>Meta</kbd>+<kbd>Ctrl</kbd>+<kbd>V</kbd> (GNOME: <kbd>Ctrl</kbd>+<kbd>Super</kbd>+<kbd>V</kbd>), the app menu, or `velloreg --toggle` |
| open / close at the mouse (KDE) | <kbd>Meta</kbd>+<kbd>Alt</kbd>+<kbd>V</kbd>, or `velloreg --pointer` |
| copy | click a register, or search and press <kbd>Enter</kbd> |
| pin the clipboard | click the bar at the top, <kbd>Ctrl</kbd>+<kbd>P</kbd>, middle click the tray icon, or `velloreg --pin` |
| store a new one | the `+` button |
| edit / move / delete | hover a register |
| settings | the gear, <kbd>Ctrl</kbd>+<kbd>,</kbd>, right click the tray icon, or `velloreg --settings` |
| list from a terminal | `velloreg --list` (never prints secret contents) |
| quit | `velloreg --quit` |

## The `~/.velloreg` file

```json
[
  { "label": "personal email", "text": "you@example.com", "secret": false },
  { "label": "github token",   "text": "ghp_xxxxxxxx",    "secret": true },
  { "label": "logo",  "kind": "image", "png": "iVBORw0KGgo…" },
  { "label": "q1",    "kind": "files", "uris": [ "file:///home/you/q1.pdf" ] }
]
```

- `label` and `text` are strings; `secret` is `true` or `false`.
- `kind` is `text` (the default), `image` (base64 PNG in `png`) or `files`
  (`file://` URIs in `uris`).
- Writes are atomic (temp file, `fsync`, `rename`) with mode `600`.
- **velloreg never overwrites a file it could not read.** If the JSON is
  invalid, a field has the wrong type (for example `"secret": "true"` in
  quotes), an image is not a PNG, or there is a null character, the popup
  shows the problem and saves nothing until you fix it.
- Changes made elsewhere (an editor, a script, a sync tool) are reloaded before
  anything is written. If the register you were editing changed underneath you,
  your version is saved as a new register, so nothing is lost.
- The location is a setting: pick an existing file and velloreg uses it; pick
  a new path and your registers are moved there.

> [!WARNING]
> Contents are stored in **plain text** in your home directory, protected only
> by mode `600`. For passwords that really matter, use a password manager such
> as KeePassXC. Never commit `~/.velloreg` anywhere.

## The settings file

`~/.config/velloreg/config.json` is written with every option and its default
the first time velloreg starts. The settings window edits it, and velloreg
picks up changes you make by hand. A value that is out of range or of the
wrong type falls back to its default; a file that cannot be parsed is kept as
`config.json.broken` the next time the settings are saved.

```json
{
  "store" : "~/.velloreg",
  "tray_icon" : "velloreg-tray",
  "accent" : "#bd93f9",
  "close_after_copy" : true,
  "confirm_delete" : true,
  "show_clipboard" : true,
  "notify_on_pin" : true,
  "blur" : true,
  "secret_seconds" : 30,
  "max_item_mib" : 8,
  "opacity" : 62,
  "radius" : 12,
  "width" : 400,
  "height" : 460,
  "gap" : 4
}
```

Shortcuts are not in this file: like every KDE app's, they live in
`~/.config/kglobalshortcutsrc`.

## Security

- Secrets stay out of Klipper's history, are cleared from the clipboard after
  30 s (configurable) and are wiped from memory (`explicit_bzero`) once no
  longer needed.
- The clipboard is read only while the popup is open or when you pin. Content
  a password manager marks as secret is not read for the preview at all.
- Reads from the clipboard never block the UI, give up after 3 s and stop at
  the size limit (8 MiB by default). Image sizes are read from the file
  header before anything is decoded, and images over 40 megapixels are not
  previewed or pinned, so a tiny "decompression bomb" cannot eat the memory.
- The process marks itself non-dumpable (`PR_SET_DUMPABLE=0`): no core dumps
  and no `ptrace` from other processes of the same user. Outside KDE it stays
  dumpable at startup only until the desktop portal has identified it (it
  reads `/proc/<pid>/root` once), at most 5 seconds.
- Nothing on D-Bus exposes register contents. The tray interface (and its
  menu, outside KDE) only opens the popup, pins, opens the settings or quits; the pointer callback only moves the
  popup, and only while velloreg is waiting for it.
- Pastes are written without blocking the UI, so a client that never reads its
  pipe cannot freeze the app.

## Make targets

```text
make            build ./velloreg (release, hardened)
make debug      build ./velloreg-debug with ASan, UBSan and test hooks
make run        build and run in the foreground
make deps       install build dependencies (apt)
make install    install to ~/.local/bin, icons, app menu and autostart
make link       same, but symlink the binary to this checkout
make menu       add velloreg to the app menu only
make uninstall  remove binary, icons, menu entry and autostart (keeps your data)
make deb        build a .deb package (needs dpkg-dev)
make pkg-install  install under DESTDIR/PREFIX, for distro packages
make format     format with clang-format (LLVM style)
make lint       static analysis with clang --analyze
make help       list everything
```

## How it works

Everything lives in `main.c`, split into sections. At startup it checks what
the desktop offers (the log says what it picked) and falls back when
something is missing:

| piece | how |
|---|---|
| tray icon | `StatusNotifierItem`, implemented directly on GDBus; outside KDE also a `com.canonical.dbusmenu` menu |
| popup | GTK 3 + `gtk-layer-shell`, placed from the click coordinates; a plain window where layer-shell is missing (GNOME) |
| blur | KWin's `org_kde_kwin_blur` protocol, with a rounded-corner region |
| clipboard | `wlr-data-control` (the protocol Klipper uses) to copy and to read; where it is missing (GNOME), GTK's clipboard, read while the popup has the focus |
| shortcuts | KDE's `kglobalaccel` over D-Bus; elsewhere the XDG `GlobalShortcuts` portal |
| mouse position | a one-line KWin script that reports `workspace.cursorPos` back over D-Bus (Wayland hides the pointer from apps) |
| data | `json-glib`, atomic writes, `GFileMonitor` to reload |
| single instance | `GApplication` (`com.velloware.velloreg`) |

## Uninstall

```bash
make uninstall
rm ~/.velloreg                  # only if you also want to delete your registers
rm -r ~/.config/velloreg        # and the settings
```

## License

[MIT](LICENSE).

The Wayland interface tables in `main.c` are written from the protocol
definitions of KDE's `org_kde_kwin_blur` ([plasma-wayland-protocols](https://invent.kde.org/libraries/plasma-wayland-protocols))
and wlroots' `wlr-data-control` ([wlr-protocols](https://gitlab.freedesktop.org/wlroots/wlr-protocols)).
