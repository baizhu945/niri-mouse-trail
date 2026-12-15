# mouse-trail

A beautiful, meteor-like mouse cursor trail overlay for Wayland compositors (niri, Sway, Hyprland, etc.) built with wlr-layer-shell and Cairo.

[中文](README.zh-CN.md)

![demo](https://img.shields.io/badge/version-0.14.0-blue)

> **Pointer input:** The trail is normally click-through. During foreground capture it can intercept clicks, change pointer focus or interrupt a drag over windows until it observes the pointer or capture is cancelled. There is no timeout. If that matters for your workflow, set `foreground_capture=off` or pass `--foreground-capture off` (default: on). A separate desktop sensor can still receive clicks instead of the wallpaper where exposed; `mouse-trail-ctl hide` disables both surfaces’ input.

---

## Requirements

Before using mouse-trail, ensure your system meets these prerequisites:

- **Wayland compositor** with `wlr-layer-shell-unstable-v1` support (niri, Sway, Hyprland, River, etc.)
- **Linux evdev access**: the process needs read access to the pointing devices under `/dev/input/event*`. If your system grants this access through the `input` group, you can add your user as below. This group may also grant access to keyboards and other users’ input.
  ```bash
  sudo usermod -aG input $USER
  # Log out and back in for the change to take effect
  ```
- **`flat` acceleration profile** is recommended to reduce drift. Set in niri:
  ```kdl
  mouse {
      accel-profile "flat"
  }
  ```
- **evtest** (optional, for debugging input devices): `nix-shell -p evtest`
- **Dependencies for manual compilation**: `wayland`, `wayland-protocols`, `wlroots`, `cairo`, `libevdev`, `libudev`, `json-c` (Nix: `json_c`), `pkg-config`, `gcc`

---

## About

**mouse-trail** renders a fading, comet-shaped trail behind your mouse cursor on a transparent overlay. It supports per-monitor surfaces, real-time color changes, opacity control, configurable trail width/speed, HSL color cycling, and automatic theme synchronization.

> **This project was developed and debugged primarily by [GPT 5.6](https://openai.com/), with human testing and verification on NixOS + niri.** Every line of C, every protocol binding, and every bug fix was generated through iterative AI-assisted development. The human contributor performed real-world testing on a dual-monitor HiDPI setup (1.77× / 1.60× fractional scaling), identified edge cases, and guided the debugging process.

---

## Features

- **Meteor-like trail**: head is bright and wide, tail fades cubically and tapers quadratically
- **Two visual styles**: smooth comet-line (default) or discrete fading dots (configurable)
- **Multi-monitor**: creates independent layer surfaces for each output
- **Input hotplug**: udev add/remove monitoring reconnects pointing devices without restarting the overlay; invalid handles are removed immediately, with periodic recovery retries
- **Real-time control**: change color, width, opacity, speed via Unix socket
- **HSL color cycling**: continuous rainbow trail with configurable cycle speed
- **Cursor calibration**: a Wayland pointer event identifies the actual output and local cursor position, even over a window during foreground capture.

- **Stationary fade**: motion fades out over the configured `length` in milliseconds
- **Motion tracking**: integrate complete Linux evdev motion reports and clamp the estimate at screen edges.

- **Config file**: `~/.config/mouse-trail/config` with `import=` support for external themes
- **Theme sync**: automatically reads noctalia wallpaper colors for global theme consistency
- **Toggle script**: `mouse-trail-toggle` for hotkey binding (run once = ON, run again = OFF)
- **Logging**: timestamped debug/info/warn/error log output for diagnostics

---

## Installation

### NixOS / home-manager

Add the module to your home-manager imports:

```nix
# ~/.config/home-manager/home.nix
{
  imports = [
    ./mouse-trail/mouse-trail.nix
  ];
}
```

Then rebuild:

```bash
home-manager switch
```

This installs `mouse-trail`, `mouse-trail-toggle`, `mouse-trail-ctl`, and `mouse-trail-sync-theme`.

### Manual compilation

```bash
# Dependencies: wayland, wayland-protocols, wlroots, cairo, libevdev, libudev, json-c, pkg-config, gcc
make
```

The binary will be at `./mouse-trail`.

`make test` checks trail geometry, input reports/lifecycle, output handoff, foreground capture and release, all three native IPC backends, Wayland activation hints and buffer rotation without a live desktop or input devices. `make input-probe`
additionally opens readable input devices without mapping an overlay or injecting input;
it reports interval CPU usage and checks that shutdown releases all descriptors.
Physical unplug/replug testing still requires access to the actual devices.

---

## Usage

### Quick start

```bash
mouse-trail-toggle          # Start (run again to stop)
mouse-trail-ctl help        # List all control commands
```

### Toggle (hotkey binding)

Example niri binding:

```
Mod+Ctrl+T { spawn-sh "mouse-trail-toggle"; }
```

### Runtime control

```bash
mouse-trail-ctl color ff6b6b        # Set trail color (hex, with or without #)
mouse-trail-ctl alpha 0.5           # Set opacity (0-1)
mouse-trail-ctl width 12            # Set head radius in pixels
mouse-trail-ctl speed 300           # Set trail duration in ms
mouse-trail-ctl color-cycle on      # Enable HSL rainbow cycling
mouse-trail-ctl color-cycle off     # Disable
mouse-trail-ctl show                # Show trail
mouse-trail-ctl hide                # Hide trail
mouse-trail-ctl warp                # Reacquire after a pointer jump; does not move the cursor
mouse-trail-ctl help                # Show all commands with defaults
```

### Detecting output changes

Core Wayland has no global cursor-warp event. These optional notifications tell mouse-trail **when to look**, not where the pointer landed. No per-compositor mouse-trail configuration is needed.

| Environment | Trigger or hint |
|---|---|
| niri | Focused output changes on the `NIRI_SOCKET` event stream. |
| Sway or Sway-compatible Wayland compositor | Workspace focus and workspace snapshots via `SWAYSOCK` (or a same-server verified `I3SOCK`) identify changes of focused output. This is not i3/X11 support. |
| Hyprland | `focusedmon` events from `$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/.socket2.sock` identify monitor changes. |
| No native feed available | If the compositor advertises `zwlr_foreign_toplevel_manager_v1`, an unambiguous activated window entirely on a different output is a hint. Empty workspaces, spanning or sticky windows, ambiguous activation, or a warp without an activation change can be missed. |
| Any supported compositor | Explicit post-switch hook: `mouse-trail-ctl warp`. |

If a jump lands over a window and no notification covers it, add this command to your output-switch or cursor-warp **completion hook**, after the pointer has moved:

```sh
mouse-trail-ctl warp
```

For example, in a shell wrapper for a synchronous switch command, use `"$@" && mouse-trail-ctl warp`, passing the command and its arguments to the wrapper. If the command returns before the switch finishes, use its completion event instead. Detection does not parse keyboard shortcuts, store window titles or guess coordinates.

### CLI options

```
mouse-trail --help

Options:
  --config PATH       Config file (default: ~/.config/mouse-trail/config)
  --device PATH       Additional input device (auto-detection remains enabled)
  --kbd-device PATH    Deprecated compatibility option; accepted and ignored
  --calibration-layer background|bottom  Desktop calibration layer (default: background)
  --foreground-capture on|off  Wait for a pointer observation over windows (default: on)
  --guard-outputs on|off  Deprecated; accepted and ignored
  --color RRGGBB      Trail color (default: ffffff)
  --alpha N           Opacity 0-1 (default: 1.0)
  --width N           Head radius in px (default: 8)
  --length N          Trail duration in ms (default: 500)
  --min-speed N       Stationary threshold in px (default: 2)
  --smooth-factor N   Time-aware history smoothing 0-1 (default: 0.6)
  --color-cycle on|off
  --cycle-speed N     Cycle period in seconds (default: 5)
  --socket PATH       Control socket path
  --log-level debug|info|warn|error (default: info)
  --log-file PATH     Log file (default: stderr)
  --ctl "CMD"         Send command to running instance and exit
```

### Config file

Default location: `~/.config/mouse-trail/config`

```ini
# Mouse Trail Configuration
# Use import=path to include another config file

color=80c8ff
alpha=1.0
width=8
length=500
min_speed=2
smooth_factor=0.6
calibration_layer=background
foreground_capture=on
color_cycle=off
cycle_speed=5
trail_style=comet
import=/path/to/theme.conf
```

---

## Configuration & Environment Notes

### `remove-without-permission` → `rm`

If you are using this project on a system **other than the original author's NixOS setup**, you need to replace `remove-without-permission` with `rm` in `mouse-trail/mouse-trail.nix` (the toggle script).

**Why:** The original author uses a custom `remove-without-permission` wrapper that bypasses an interactive `rm` wrapper installed system-wide. Most users won't have this wrapper, and `rm` works correctly on standard systems.

To fix, change these lines in `mouse-trail.nix`:

```diff
-        remove-without-permission -f "$PIDFILE" "$SOCK"
+        rm -f "$PIDFILE" "$SOCK"
```

(Appears twice in the toggle script section.)

---

## Design Notes

### Wayland Security vs. Cursor Position Accuracy

Wayland intentionally prevents clients from querying the global cursor position. This is a security feature — a malicious client should not be able to track the user's cursor without their knowledge. However, this creates a fundamental challenge for cursor trail effects, which inherently need to know where the cursor is.

### Which surfaces receive input?

Each output has two fullscreen surfaces:

| Surface | Input behavior |
|---|---|
| `mouse-trail` (Overlay) | Draws the trail. Normally has an empty input region; during foreground capture every eligible overlay accepts input across its entire output. |
| `mouse-trail-calibration` (Background by default) | Static and transparent. While shown it accepts input wherever exposed. `wl_pointer.enter` or `wl_pointer.motion` identifies the output and supplies local coordinates. `hide` empties its input region. |

At startup (including when the first pointer-capable seat becomes available), on one of the output-change notifications or hints above, or on an explicit `warp`, foreground capture opens the full input regions of **all eligible overlays at once**. Keyboard focus need not match the pointer’s output. The first real, in-bounds `wl_pointer.enter` or `wl_pointer.motion` on an overlay or desktop sensor supplies the output and coordinates and immediately empties **all upper input regions**. There is no center guess, center ring or restart.

A hidden or locked cursor or a retained pointer grab may prevent that event. Capture then stays armed indefinitely: there is no timeout or timed retry. Clicks can be intercepted until observation or cancellation.

Hiding the trail, disabling foreground capture, losing the pointer seat or shutting down cancels capture. `hide` empties the desktop sensor’s input region too. `show` resumes passive calibration; use `warp` explicitly if capture is needed then. An ordinary evdev queue overrun (`SYN_DROPPED`) does not start foreground capture. There are never permanent guards on inactive outputs; old `guard_outputs=on|off` settings are ignored.

**Choosing a calibration layer:** `background` sits below Bottom surfaces and typical apps and panels. There is no portable stacking order between calibration and a wallpaper on the same Background layer. If the wallpaper receives input above calibration, it can prevent calibration; if calibration receives `wl_pointer` hover, it cannot forward clicks to the wallpaper or another client underneath. For a non-interactive Background wallpaper, opt into `bottom` to place calibration above it. Same-layer Bottom widgets may then lose clicks.

For context, a read-only niri layer inventory on the author's setup showed Background wallpaper, a Bottom Noctalia audio visualizer on eDP, and Waybar/Noctalia bars on Top. The external display had no Bottom surface in that snapshot. Check your own layout rather than assuming the same layering.

---

## Architecture

- **Output-switch recovery:** An output-change notification, an activation hint or the `warp` command can arm all eligible render surfaces together. A valid observation on either surface type ends capture; the desktop sensor keeps its own input policy.
- **Motion estimate:** The input thread polls pointing devices and the udev monitor. It accumulates relative X/Y together and applies one movement per `SYN_REPORT`, using Linux evdev monotonic timestamps. Raw deltas estimate motion between Wayland observations; acceleration, scaling and compositor policy can produce a different cursor path.
- **Trail history:** Keep the head pinned to the latest position and smooth the absolute history according to elapsed time. Small recalibrations preserve continuity; discontinuities reset history so the trail does not draw a line between outputs.
- **Rendering:** Each output's compositor frame callback paces its Cairo rendering to `wl_shm`. Damage is tracked locally for each buffer, including the old trail area that must be cleared on reuse.
- **Output layout:** Prefer optional `xdg-output` logical origins and sizes. Otherwise use `wl_output.geometry` and the configured layer size. Even when reported layouts overlap, the observed surface identifies the output so the head is not painted twice.

### File structure

```
mouse-trail/
├── src/
│   ├── log.h                              # Timestamped logging macros
│   ├── trail.h / trail.c                  # Trail state, ring buffer, cleanup
│   ├── capture.h / capture.c              # Desktop anchoring and stale-report fence
│   ├── desktop-sensor.h / desktop-sensor.c # Independent transparent desktop input surface
│   ├── focus-source.c / focus-watch.c     # Session selection and native output notifications
│   ├── wlr-focus.c                        # Optional cross-compositor activation hints
│   ├── main.c                             # Wayland, Cairo, callbacks, control, CLI
│   ├── input.h / input.c                  # Input hotplug, device lifecycle, motion reports
│   ├── wlr-layer-shell-client-protocol.h/c # Pre-generated wlr-layer-shell v1
│   ├── xdg-output-client-protocol.h/c     # Optional logical output layout
│   └── xdg-shell-client-protocol.c        # Pre-generated xdg-shell (dependency)
├── mouse-trail.nix                        # Nix home-manager module
├── config.example                         # Example configuration
├── Makefile                               # Manual gcc compilation
├── README.md / README.zh-CN.md            # Documentation
└── test-mouse-trail.sh                    # Log-based verification script
```

---

## Dependencies

| Dependency | Purpose |
|-----------|---------|
| `wayland` | Wayland client protocol |
| `wayland-protocols` | xdg-shell protocol |
| `wlroots` | wlr-layer-shell protocol (XML for code generation) |
| `cairo` | 2D rendering on shared memory buffers |
| `libevdev` | Raw pointing-device motion reports |
| `libudev` | Input device enumeration and hotplug monitoring |
| `json-c` (Nix: `json_c`) | Parse JSON messages from niri and Sway-compatible IPC |

---

## Theme Synchronization

The original author's NixOS configuration includes automatic theme synchronization from [noctalia-shell](https://github.com/Noctalia-Development/noctalia-shell) wallpaper colors:

- `wallpaper-theme-sync.sh` watches `~/.config/noctalia/colors.json`
- On wallpaper change, it pushes the `mPrimary` color to:
  - DankMaterialShell (DMS custom theme)
  - Waybar (CSS `@define-color lyrics`)
  - **mouse-trail** (via `mouse-trail-ctl color`)
- `mouse-trail-toggle` also reads the current noctalia color on startup

---

## Troubleshooting

### Trail appears at wrong position

After a missed jump, run `mouse-trail-ctl warp`. If pointer lock, a hidden cursor or a drag prevents observation, release the lock or finish the drag and move the mouse. To stop waiting, use `hide`; `show` then resumes passive desktop calibration. With foreground capture disabled, move onto exposed desktop to reacquire.

### Trail lags behind cursor

Briefly enable `--log-level debug`: while estimating over windows, `evdev-to-commit` gives the maximum age of the newest evdev report at client submission across new frames (not scanout latency). `Pointer anchor` reports the pre-correction `error=(dx,dy)` in logical pixels when a previous anchor exists. High submission age points to frame latency; persistent large corrections suggest checking `Input queue overrun` and the compositor's acceleration settings. A `flat` profile can help, but raw motion is not a global cursor position.

### No trail visible

1. Check the log: `mouse-trail --log-level debug --log-file /tmp/trail.log`
2. Move over exposed desktop and check whether an input-accepting wallpaper covers the calibration surface.
3. Ensure the compositor supports `wlr-layer-shell-unstable-v1`

### Color cycling looks wrong

Color cycling uses HSL interpolation. The `--cycle-speed` parameter controls how fast the color cycles (default: 5 seconds per full cycle).

---

## Suggested hardware checks

- Under high CPU or graphics load, move diagonally and reverse direction; look for head lag, stale pixels and uneven fading on outputs with different refresh rates.
- Switch outputs rapidly, with the cursor hidden, and with a non-center landing. After motion resumes, check the output and position, and look for a spurious line across screens.
- Compare clicks on windows, panels and interactive desktop widgets with calibration shown and hidden. After a covered jump, issue `warp`: verify the trail anchors at the actual pointer over a window and clicks pass through again. Repeat with `foreground_capture=off` to check passive desktop recovery, and with `hide`/`show` to check capture cancellation.

## License

MIT
