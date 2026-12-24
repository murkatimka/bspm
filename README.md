# bspm

A minimal, keyboard-driven tiling window manager for macOS written in pure C17.

![bspm demo](assets/demo.svg)

- **`bspm`** — Single-threaded daemon (`CFRunLoopRun`) linking only public macOS frameworks (`ApplicationServices`, `CoreFoundation`, `CoreGraphics`). Supports BSP and Master/Stack layouts across 9 virtual desktops.
- **`bspc`** — C17 CLI client talking to `bspm` over a private Unix socket.
- **`bspm-bar`** — Optional AppKit menu bar utility for switching desktops, toggling layouts, and showing transient status notices.

Zero external dependencies. No private frameworks. No built-in keylogger (pair `bspc` with `skhd` or similar).

## Quick Install

```sh
curl -fsSL https://murkatimka.github.io/install.sh | sh -s -- bspm
```

Skip `skhd` if you already use another hotkey daemon:

```sh
curl -fsSL https://murkatimka.github.io/install.sh | sh -s -- bspm --no-skhd
```

> Existing `~/.config/bspm/bspmrc`, `skhd`, and `~/.skhdrc` are preserved.

## Build

Requires macOS with Xcode Command Line Tools (`clang`, `make`) and Accessibility permission granted to `bspm` in **System Settings → Privacy & Security → Accessibility**.

```zsh
make
make test
sudo ln -sfn "$PWD/bspc" /usr/local/bin/bspc
```

If a codesigning identity named `bspm-codesign` exists in your keychain, `make` signs `bspm` automatically so Accessibility trust persists across rebuilds (override via `CODESIGN_IDENTITY="..." make`).

## Setup

### Startup script (`bspmrc`)

On launch, `bspm` executes `~/.config/bspm/bspmrc` if present and executable (`chmod +x`), with its own directory prepended to `PATH`:

```sh
#!/bin/sh
bspc config layout bsp
bspc config window_gap 8
bspc config top_padding 0
bspc config split_ratio 0.5
bspc config park_corner bottom-right
bspc rule -a "System Settings" state=floating
```

### Hotkeys (`skhd`)

Copy `examples/skhdrc.example` to `~/.skhdrc` for ready-to-use navigation, resizing, layout, and desktop bindings:

```zsh
cp examples/skhdrc.example ~/.skhdrc
```

### `launchd`

Copy the templates from `examples/` to `~/Library/LaunchAgents/` (without `.example`), update the paths, and load them:

```zsh
launchctl load ~/Library/LaunchAgents/com.local.bspm.plist
launchctl load ~/Library/LaunchAgents/com.local.bspm-bar.plist
```

## CLI Reference

### Windows & Desktops

| Command | Action |
| --- | --- |
| `bspc desktop -f <1..9>` | Focus virtual desktop |
| `bspc node -f <north\|south\|east\|west>` | Focus window in direction |
| `bspc node -s <north\|south\|east\|west>` | Swap focused window in direction |
| `bspc node -z <top\|bottom\|left\|right> <dx> <dy>` | Resize window edge |
| `bspc node -R <90\|180\|270>` | Rotate parent subtree |
| `bspc node -F <horizontal\|vertical>` | Flip parent subtree |
| `bspc node -t <tiled\|floating>` | Set window tiling state |
| `bspc node -d <1..9>` | Move window to desktop |
| `bspc node -c` | Close focused window |
| `bspc wm -r` | Reconfigure displays and retile |

### Configuration

| Command | Values |
| --- | --- |
| `bspc config layout <mode>` | `bsp`, `master` |
| `bspc config window_gap <px>` | Gap between tiled windows |
| `bspc config top_padding <px>` | Extra top screen padding |
| `bspc config split_ratio <ratio>` | Default BSP split ratio |
| `bspc config master_ratio <ratio>` | Master area ratio (`master` layout) |
| `bspc config park_corner [corner]` | `bottom-right`, `bottom-left`, `outer-right`, `outer-left` |
| `bspc config park_display [0..16]` | `0` (main display) or active display index |

### Rules & Queries

| Command | Action |
| --- | --- |
| `bspc rule -a <target> [state=floating\|tiled\|ignore] [desktop=1..9] [title=<substr>]` | Add window rule (`target`: app name or bundle ID) |
| `bspc rule -r <target\|all>` | Remove rule(s) |
| `bspc rule -l` | List rules |
| `bspc query -d \| -D \| -s` | Print active desktop, desktop counts, or full status |
| `bspc subscribe` | Stream live status and warning events |

## Notes

- **Mouse snap-back:** Dragging a tiled window snaps it back into place on release and flashes a brief notice in `bspm-bar`; floating windows drag freely.
- **Security & state:** Socket and state live under `~/Library/Application Support/bspm/` (`0700` dir, `0600` files, atomic `O_NOFOLLOW` I/O). Override socket path with `BSPM_SOCKET`. State stores local window metadata (including titles) strictly on disk for restart/reboot recovery.
- **Reboot recovery:** Apps that open late after login may land on the active desktop; identical-title windows of the same app may swap slots.

## License

[MIT](LICENSE)
