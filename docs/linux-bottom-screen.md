# The companion on a Linux handheld's bottom screen (AYN Thor, ArmadaOS)

On Android the companion dashboard goes to the Thor's bottom screen through a
`Presentation`. On Linux the desktop build already had a second-window mode,
but on ArmadaOS that window cannot reach the bottom screen in Game Mode: there
the bottom screen is a separate Xwayland display behind its own gamescope, and
only a program started through `armada-run-bottom` can draw on it. This adds a
path that works there, modelled on how Peanuts Native for Linux and the Thor
builds of Eden Duo reach the same screen.

## How it works

```
dusklight (game)                                   dusklight-bottom (helper)
 dashboard -> offscreen aux target (no window)
           -> read back each frame                 started via armada-run-bottom
           -> /dev/shm/dusklight-bottom-<pid>  ->   shows frames, full screen, on
                                               <-   the bottom display; writes
 companion::touchEvent / pinchZoom  <- gestures      finger events back
```

- `extern/aurora` gains `CreateInfo::offscreen`: an aux target with no OS
  window and no swapchain. Only a requested capture is rendered, so there is
  no presenting to a never-mapped window (which can block on Wayland/Xwayland).
- `src/dusk/bottom_bridge.{h,cpp}`: the shared file, starting/restarting the
  helper (through `armada-run-bottom` when it exists), turning the helper's
  fingers into the same tap/drag/pinch calls Android makes, and the battery
  level from `/sys/class/power_supply` for the dashboard's status strip.
- `src/dusk/bottom_link.h`: the shared-file layout (plain C, shared with the
  helper).
- `src/dusk/dualscreen.cpp`: on Linux, when the helper path is chosen,
  `updateAuxWindow` creates the offscreen target at the panel's size and
  `pumpBottomFrames` keeps one capture in flight and hands each frame over.
  The phone spike's capture users are skipped while it is active (one capture
  slot). If the helper reports no second screen, the HUD returns to the main
  screen exactly as on a single-screen Android device.
- `tools/dusklight-bottom/dusklight_bottom.c`: the helper. In Game Mode it
  loads `armada-bottom-env`, opens with SDL's X11 driver and tags its window
  `STEAM_GAME` / `GAMESCOPECTRL_BASELAYER_APPID` so gamescope shows it above
  ArmadaOS's own bottom-screen UI, re-asserting that every couple of seconds.
  On a desktop it goes full screen on the smallest screen that is not the
  primary one.

Android is untouched: every new path is compiled out or inert there.

## Switches (environment variables)

| Variable | Effect |
|---|---|
| `DUSK_BOTTOM=helper` / `window` / `auto` | force the helper, force the old second window, or (default) use the helper when `/usr/bin/armada-run-bottom` exists |
| `DUSK_BOTTOM_DIRECT=1` | start the helper directly instead of through `armada-run-bottom` |
| `DUSK_BOTTOM_HELPER=<path>` | helper executable (default: `dusklight-bottom` next to the game) |
| `DUSK_BOTTOM_LOG=<path>` | helper log (default `/tmp/dusklight-bottom-<uid>.log`) |
| `DUSK_BOTTOM_VIDEO=wayland` | Game Mode: helper as a Wayland client of the bottom gamescope instead of X11 |
| `DUSK_BOTTOM_APPID=<n>` | Steam app id claimed for the bottom layer (default 852199) |
| `DUSK_BOTTOM_DISPLAY=<n>` | desktop: index of the screen to use |
| `DUSK_BOTTOM_WINDOWED=1` | desktop: a normal window, for testing |

The companion itself is switched on as before: Settings → Gameplay → dual
screen (`game.dualScreen`).

## Testing on the Thor

1. Turn on the dual-screen setting, start a save, and look at both logs: the
   game's (`bottom screen: ...` lines) and the helper's
   (`/tmp/dusklight-bottom-<uid>.log`).
2. Things to check, in Game Mode and in Desktop Mode:
   - the dashboard fills the bottom screen and keeps up with the game;
   - taps (tabs, items), drags (map pan) and pinches (map zoom) land where
     they should;
   - the controller keeps working on the game after touching the bottom
     screen;
   - quitting the game closes the bottom window;
   - suspend/resume.
3. If the bottom screen stays on ArmadaOS's own UI in Game Mode, try
   `DUSK_BOTTOM_VIDEO=wayland`, and send both logs.

## What was verified off-device

- Unit tests (`tests/bottom_bridge_test.cpp`): tap, drag, pinch (in panel
  pixels), the shared-file round trip with a stand-in helper, start/stop and
  cleanup. Clean under AddressSanitizer, UBSan and ThreadSanitizer.
- The real helper with a stand-in game: on a two-output headless Wayland
  compositor it picks the 1240x1080 output and shows every frame; with a fake
  `armada-run-bottom` and a separate one-screen X display (standing in for
  Game Mode's bottom display) it loads the env file, claims the layer
  (`STEAM_GAME = 852199`), fills the screen, and simulated clicks/drags arrive
  as the right touch events; killing the helper mid-run gets it restarted;
  quitting removes the helper and the shared file.
- `dualscreen.cpp` and `aux_window.cpp` compile against the real headers
  (with and without the phone spike).

Not verified: a full build of the game, the offscreen capture on a real GPU,
and anything on the Thor itself (gamescope's real bottom display, the
touchscreen, Turnip). sway, used for the desktop test, ignores the requested
output for fullscreen windows, so desktop placement could only be checked at
the protocol level (the helper asks for the right output); KWin honours it.

## Known limits

- One frame is read back at a time, so the bottom screen trails the game by a
  frame or two, and its frame rate is bounded by the read-back. Fine for a
  dashboard; a zero-copy (dmabuf) path would be the next step if it is not.
- Each frame is about 5 MB of copying at 1240x1080 (GPU read-back, shared
  file, texture upload).
