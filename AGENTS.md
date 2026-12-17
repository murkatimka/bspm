## Strict Constraints
- **Daemon & CLI Language:** Pure C17 (`clang -std=c17 -O3 -Wall -Wextra`). No C++, Objective-C, or Swift in `bspm` or `bspc`.
- **Zero External Dependencies (`bspm`, `bspc`):** Link ONLY against `-framework ApplicationServices -framework CoreFoundation -framework CoreGraphics`.
- **Optional Bar Companion (`bspm-bar`):** `bspm_bar.m` is an optional Objective-C/ARC menu bar utility linking only `-framework AppKit`; it communicates with `bspm` over the Unix domain socket.
- **No Private Frameworks:** NEVER import or link private frameworks such as `SkyLight`. Target RSS memory < 3 MB and ~0% idle CPU for `bspm`.
- **Memory Management:** Every `CF*` / `AX*` object created or copied (`Copy`, `Create`) MUST be explicitly released with `CFRelease()` to prevent leaks.
- **Build & Test:** Always verify changes with `make && make test` and ensure 0 warnings/errors.

## Architecture
1. `bspm` (daemon): Single-threaded event loop via `CFRunLoopRun()`. Holds a Binary Space Partitioning (BSP) tree per virtual desktop (1..9). Inactive virtual desktops park windows in a configurable display corner (`park_corner`, `park_display`; default: bottom-right of the main display).
2. `bspc` (CLI client): Connects to `~/Library/Application Support/bspm/bspm.socket` (override with `BSPM_SOCKET`), sends an ASCII command string, prints response, exits.
3. `bspm-bar` (menu bar app): Subscribes to `bspm` events over the same socket to display active desktops, layout state, and transient warnings (including snap-back notices when a tiled window is dragged with the mouse).
4. State persistence: `~/Library/Application Support/bspm/bspm.state` (mode `0600` inside a `0700` directory, written atomically with `O_NOFOLLOW`, `BSPM_STATE 2` format matching saved windows across reboots via `app_id`).
5. No keyboard capture inside `bspm` (use an external hotkey daemon such as `skhd` to call `bspc`).
