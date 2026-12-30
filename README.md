# bspm

Tiling window manager for macOS.

![bspm demo](assets/demo.svg)

- `bspm` - daemon (BSP and Master/Stack layouts, 9 virtual desktops)
- `bspc` - CLI client over a local Unix socket
- `bspm-bar` - optional menu bar indicator for desktops and layout status

Pair `bspc` with `skhd` (or any other hotkey daemon) for keybindings.

## Install

```sh
curl -fsSL https://murkatimka.github.io/install.sh | sh -s -- bspm
```

Without `skhd`:

```sh
curl -fsSL https://murkatimka.github.io/install.sh | sh -s -- bspm --no-skhd
```

Existing `~/.config/bspm/bspmrc`, `skhd`, and `~/.skhdrc` are left untouched.

## Build

Requires Xcode Command Line Tools (`clang`, `make`) and Accessibility access for `bspm` in **System Settings -> Privacy & Security -> Accessibility**.

```zsh
make
make test
sudo ln -sfn "$PWD/bspc" /usr/local/bin/bspc
```

If a signing identity named `bspm-codesign` exists in your keychain, `make` signs `bspm` automatically so Accessibility permission survives rebuilds. Override it with `CODESIGN_IDENTITY="..." make`.

## Setup

### `bspmrc`

On startup, `bspm` runs `~/.config/bspm/bspmrc` if it exists and is executable (`chmod +x`), with its own directory prepended to `PATH`:

```sh
#!/bin/sh
bspc config layout bsp
bspc config window_gap 8
bspc config top_padding 0
bspc config split_ratio 0.5
bspc config park_corner bottom-right
bspc rule -a "System Settings" state=floating
```

### `skhd`

Copy the sample bindings to `~/.skhdrc`:

```zsh
cp examples/skhdrc.example ~/.skhdrc
```

### `launchd`

Copy the plist templates from `examples/` to `~/Library/LaunchAgents/` (drop `.example`), adjust the paths, and load them:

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

### Recovery

| Command | Action |
| --- | --- |
| `bspm --rescue` | Restore windows left off-screen by an unclean exit without starting the daemon |

## Notes

- Runtime files (`bspm.sock`, `bspm.lock`, `bspm.state`, `bspm.parked`) are stored in `~/Library/Application Support/bspm/`. Override the socket path with `BSPM_SOCKET`.
- On clean exit (`SIGTERM`, `SIGINT`, `SIGHUP`, `SIGQUIT`), `bspm` moves parked windows back on-screen. If it gets killed hard, the next launch (or `bspm --rescue`) replays `bspm.parked` automatically.
- Dragging a tiled window with the mouse snaps it back on release; floating windows drag freely.

## License

[MIT](LICENSE)
