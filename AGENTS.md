# Project: bspm (Ultra-lightweight bspwm clone for macOS)

## Strict Constraints
- **Language:** Pure C17 (`clang -std=c17 -O3 -Wall -Wextra`). No C++, Objective-C, or Swift.
- **Zero External Dependencies:** Link ONLY against `-framework ApplicationServices -framework CoreFoundation -framework CoreGraphics`.
- **FORBIDDEN Frameworks:** NEVER import or link `AppKit`, `Cocoa`, `Foundation`, or private frameworks like `SkyLight`. Target RSS memory < 3 MB and 0% idle CPU.
- **Memory Management:** Every `CF*` / `AX*` object created or copied (`Copy`, `Create`) MUST be explicitly released with `CFRelease()` to prevent leaks.
- **Build & Test:** Always verify changes by running `make` and ensuring 0 warnings/errors.

## Architecture
1. `bspm` (daemon): Single-threaded event loop via `CFRunLoopRun()`. Holds a Binary Space Partitioning (BSP) tree per virtual desktop (1..9). Inactive virtual desktops hide windows at `(screen_max_x - 1, screen_max_y - 1)`.
2. `bspc` (CLI client): Connects to `/tmp/bspm.socket`, sends ASCII command string, prints response, exits.
3. No keyboard capture inside `bspm` (external hotkey daemon like `skhd` calls `bspc`).
