#pragma once

// Game side of the Linux bottom-screen link (see bottom_link.h).
//
// On a dual-screen Linux handheld (the AYN Thor on ArmadaOS) the companion
// dashboard cannot simply open a second SDL window: in Game Mode the bottom
// screen is a separate Xwayland display that only a program started through
// `armada-run-bottom` can reach. So the dashboard is rendered off screen as
// before, read back, and handed through a shared file to `dusklight-bottom`,
// a small helper that shows it on the bottom screen and sends the fingers
// back.
//
// This file knows nothing about the game: what to do with touches, pinches
// and the battery level is passed in as Sinks, which keeps it testable on its
// own (tests/bottom_bridge_test.cpp).
//
// Environment:
//   DUSK_BOTTOM=helper|window|auto  helper: always use dusklight-bottom;
//                                   window: the old desktop second window;
//                                   auto (default): helper when
//                                   /usr/bin/armada-run-bottom exists
//   DUSK_BOTTOM_DIRECT=1            start the helper directly, not through
//                                   armada-run-bottom
//   DUSK_BOTTOM_HELPER=<path>       helper executable (default: next to ours)
//   DUSK_BOTTOM_LOG=<path>          helper log (default /tmp/dusklight-bottom-<uid>.log)

#include <cstdint>

namespace dusk::bottom {

struct Sinks {
    // Same meaning as dusk::companion::touchEvent: action 0 down, 1 move,
    // 2 up, 3 cancel; u/v in 0..1 across the panel.
    void (*touch)(int action, float u, float v) = nullptr;
    // Same meaning as dusk::companion::pinchZoom: incremental scale factor.
    void (*pinch)(float factor) = nullptr;
    void (*battery)(int percent, bool charging) = nullptr;
    // level: 0 info, 1 warning
    void (*log)(int level, const char* message) = nullptr;
};

enum class State {
    Off,       // not started
    Starting,  // helper launched, its window is not up yet
    Showing,   // helper window is up; frames are shown
    NoScreen,  // the helper found no second screen; stays this way
    Failed,    // helper missing or keeps crashing
};

// True when this build/platform should use the helper (see DUSK_BOTTOM).
bool wanted();

// Start the link and its worker thread. Idempotent.
bool start(const Sinks& sinks);

// Close the helper and remove the shared file. Safe to call repeatedly and
// from exit paths.
void stop();

State state();

// The bottom window's size in pixels, once the helper reported it.
bool panelSize(uint32_t& width, uint32_t& height);

// Hand over one RGBA8 frame (tightly packed, top row first). Game thread.
// Returns false when it was not taken (not showing, or too large).
bool pushFrame(const uint8_t* rgba, uint32_t width, uint32_t height);

// Test hooks: set the sinks without starting anything, and feed one touch
// through the same gesture logic the worker uses.
void setSinksForTest(const Sinks& sinks);
void injectTouchForTest(int32_t id, float u, float v, bool down, uint32_t panelW,
    uint32_t panelH);

}  // namespace dusk::bottom
