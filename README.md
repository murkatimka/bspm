# bspm

A lightweight, keyboard-driven tiling window manager for macOS written in pure C17.

## Components

- **`bspm`** — Single-threaded daemon (`CFRunLoopRun()`) linking only against Apple's public `ApplicationServices`, `CoreFoundation`, and `CoreGraphics` frameworks. Manages a BSP (or master/stack) layout tree for virtual desktops 1–9 with no external dependencies and minimal memory usage.
- **`bspc`** — Minimal C17 CLI client that sends ASCII commands to `bspm` over a private Unix domain socket.
- **`bspm-bar`** — Optional Objective-C / AppKit menu bar companion showing active/occupied desktops, layout toggle, and brief status notices.

If you drag a tiled window with the mouse, `bspm` snaps it back into its slot once you release the button and flashes `"it's keyboard-driven dude!"` in `bspm-bar`. Floating windows remain freely draggable.

## Requirements

- macOS with Xcode Command Line Tools (`clang`, `make`)
- Accessibility permission granted to `bspm` in **System Settings → Privacy & Security → Accessibility**

## Build & Test

```zsh
make
make test
```

If a code-signing certificate named `bspm-codesign` exists in your keychain, `make` signs `bspm` with it automatically so macOS preserves Accessibility trust across rebuilds. If not, signing is skipped cleanly and the binary still runs (you can override the identity with `CODESIGN_IDENTITY="Your Identity" make`).

## Running with launchd (optional)

Sample agent templates are provided in `examples/`:

- `examples/com.local.bspm.plist.example`
- `examples/com.local.bspm-bar.plist.example`

Copy them to `~/Library/LaunchAgents/` (without the `.example` suffix), replace `/path/to/bspm` and `YOUR_USER`, then load them with:

```zsh
launchctl load ~/Library/LaunchAgents/com.local.bspm.plist
launchctl load ~/Library/LaunchAgents/com.local.bspm-bar.plist
```

Pair `bspc` with an external hotkey daemon (such as `skhd`) — `bspm` does not capture keyboard events directly.

## Common `bspc` Commands

```zsh
# Switch virtual desktop (1..9)
bspc desktop -f 1

# Query current desktop / all desktops / state
bspc query -d
bspc query -D
bspc query -s

# Stream live status and warning events
bspc subscribe

# Layout and configuration
bspc config layout bsp
bspc config layout master
bspc config master_ratio 0.5
bspc config park_corner bottom-right   # bottom-right|bottom-left|outer-right|outer-left
bspc config park_display 0             # 0 = main display, 1..N = active display index

# Resize focused node edge
bspc node -z right 40 0                # top|bottom|left|right <dx> <dy>

# Window rules
bspc rule -a "App Name or Bundle ID" state=floating desktop=2 title=Settings
bspc rule -r "App Name or Bundle ID"
bspc rule -l
```

## Privacy & Security

- **Private socket:** `bspm` listens on `~/Library/Application Support/bspm/bspm.socket` (mode `0600` inside a `0700` directory) instead of `/tmp`. Set `BSPM_SOCKET` in the environment to override it.
- **Local state file:** `~/Library/Application Support/bspm/bspm.state` (mode `0600`, written atomically with `O_NOFOLLOW` and read with `O_NOFOLLOW`) stores window PIDs, bundle IDs / app names, desktop assignments, weights, floating frames, and **window titles locally** so layouts can be restored across restarts and reboots. Nothing leaves your machine.
- **No private frameworks:** Only public macOS Accessibility and CoreGraphics APIs are used.

## Known Limitations

- Applications that launch several seconds after `bspm` during a reboot may land on the active desktop if they open after initial state restoration completes.
- Multiple windows belonging to the same application with identical titles may swap slots after a reboot.

## License

MIT — see [LICENSE](LICENSE).
