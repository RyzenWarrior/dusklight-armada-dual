// Tests for the Linux bottom-screen link's game side (src/dusk/bottom_bridge.cpp):
// how fingers from the helper become companion touch/pinch calls, and the
// shared-file round trip with a stand-in helper.
// SPDX-License-Identifier: CC0-1.0

#include "dusk/bottom_bridge.h"
#include "dusk/bottom_link.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

struct Call {
    char kind;  // 't' touch, 'p' pinch
    int action;
    float a, b;
};

std::mutex g_callsMutex;
std::vector<Call> g_calls;

void onTouch(int action, float u, float v) {
    std::lock_guard lock{g_callsMutex};
    g_calls.push_back({'t', action, u, v});
}
void onPinch(float f) {
    std::lock_guard lock{g_callsMutex};
    g_calls.push_back({'p', 0, f, 0});
}
void quietLog(int, const char*) {}

std::vector<Call> takeCalls() {
    std::lock_guard lock{g_callsMutex};
    auto out = std::move(g_calls);
    g_calls.clear();
    return out;
}

dusk::bottom::Sinks testSinks() {
    dusk::bottom::Sinks s;
    s.touch = &onTouch;
    s.pinch = &onPinch;
    s.log = &quietLog;
    return s;
}

using dusk::bottom::injectTouchForTest;
constexpr uint32_t W = 1240;
constexpr uint32_t H = 1080;

class Gestures : public ::testing::Test {
protected:
    void SetUp() override {
        dusk::bottom::setSinksForTest(testSinks());
        takeCalls();
    }
};

TEST_F(Gestures, TapIsDownThenUp) {
    injectTouchForTest(1, 0.25f, 0.5f, true, W, H);
    injectTouchForTest(1, 0.25f, 0.5f, false, W, H);
    const auto c = takeCalls();
    ASSERT_EQ(c.size(), 2u);
    EXPECT_EQ(c[0].kind, 't');
    EXPECT_EQ(c[0].action, 0);
    EXPECT_FLOAT_EQ(c[0].a, 0.25f);
    EXPECT_FLOAT_EQ(c[0].b, 0.5f);
    EXPECT_EQ(c[1].action, 2);
}

TEST_F(Gestures, DragSendsMoves) {
    injectTouchForTest(7, 0.1f, 0.1f, true, W, H);
    injectTouchForTest(7, 0.2f, 0.1f, true, W, H);
    injectTouchForTest(7, 0.3f, 0.1f, true, W, H);
    injectTouchForTest(7, 0.3f, 0.1f, false, W, H);
    const auto c = takeCalls();
    ASSERT_EQ(c.size(), 4u);
    EXPECT_EQ(c[0].action, 0);
    EXPECT_EQ(c[1].action, 1);
    EXPECT_FLOAT_EQ(c[2].a, 0.3f);
    EXPECT_EQ(c[3].action, 2);
}

TEST_F(Gestures, SecondFingerCancelsAndPinches) {
    injectTouchForTest(1, 0.4f, 0.5f, true, W, H);
    injectTouchForTest(2, 0.6f, 0.5f, true, W, H);  // second finger: cancel
    injectTouchForTest(2, 0.8f, 0.5f, true, W, H);  // spread: zoom in
    injectTouchForTest(1, 0.2f, 0.5f, true, W, H);  // spread more
    injectTouchForTest(2, 0.8f, 0.5f, false, W, H); // one lifts
    injectTouchForTest(1, 0.3f, 0.5f, true, W, H);  // remaining finger moves: ignored
    injectTouchForTest(1, 0.3f, 0.5f, false, W, H); // last lifts: ignored
    // The first finger's down goes out before anyone knows a second is
    // coming (as on Android); the second finger then cancels it.
    const auto c = takeCalls();
    ASSERT_EQ(c.size(), 4u);
    EXPECT_EQ(c[0].kind, 't');
    EXPECT_EQ(c[0].action, 0);
    EXPECT_EQ(c[1].kind, 't');
    EXPECT_EQ(c[1].action, 3);
    EXPECT_EQ(c[2].kind, 'p');
    EXPECT_NEAR(c[2].a, 2.0f, 1e-3f);   // 0.2 -> 0.4 of the width
    EXPECT_EQ(c[3].kind, 'p');
    EXPECT_NEAR(c[3].a, 1.5f, 1e-3f);   // 0.4 -> 0.6

    // A fresh tap after everything lifted works normally again.
    injectTouchForTest(3, 0.5f, 0.5f, true, W, H);
    injectTouchForTest(3, 0.5f, 0.5f, false, W, H);
    const auto d = takeCalls();
    ASSERT_EQ(d.size(), 2u);
    EXPECT_EQ(d[0].action, 0);
    EXPECT_EQ(d[1].action, 2);
}

TEST_F(Gestures, PinchSpanUsesPanelPixels) {
    // Same normalized distance, once across and once down: on a 1240x1080
    // panel the vertical one is shorter in pixels, so going from horizontal
    // to vertical separation is a (slight) zoom out, not "no change".
    injectTouchForTest(1, 0.5f, 0.4f, true, W, H);
    injectTouchForTest(2, 0.6f, 0.4f, true, W, H);
    injectTouchForTest(2, 0.5f, 0.5f, true, W, H);
    const auto c = takeCalls();
    ASSERT_EQ(c.size(), 3u);  // down, cancel, pinch
    EXPECT_EQ(c[2].kind, 'p');
    EXPECT_NEAR(c[2].a, 1080.0f / 1240.0f, 1e-3f);
    injectTouchForTest(1, 0.5f, 0.4f, false, W, H);
    injectTouchForTest(2, 0.5f, 0.5f, false, W, H);
    takeCalls();
}

// ---- round trip through the shared file with a stand-in helper ---------------
//
// DUSK_BOTTOM_HELPER points at a tiny shell script that hands its argument
// (the shared file) back to us through a temp file, then sleeps. The test
// plays the helper's part on the mapping: reports a panel, becomes ready,
// reads the game's frame and writes fingers.

std::string makeStandIn(const std::string& dir) {
    const std::string script = dir + "/stand-in-helper";
    FILE* f = std::fopen(script.c_str(), "w");
    std::fprintf(f, "#!/bin/sh\necho \"$1\" > '%s/map-path'\nexec sleep 30\n", dir.c_str());
    std::fclose(f);
    chmod(script.c_str(), 0755);
    return script;
}

TEST(BottomLink, RoundTrip) {
    char tmpl[] = "/tmp/dusk-bottom-test-XXXXXX";
    const std::string dir = mkdtemp(tmpl);
    setenv("DUSK_BOTTOM_HELPER", makeStandIn(dir).c_str(), 1);
    setenv("DUSK_BOTTOM_DIRECT", "1", 1);
    setenv("DUSK_BOTTOM_LOG", (dir + "/helper.log").c_str(), 1);
    takeCalls();

    ASSERT_TRUE(dusk::bottom::start(testSinks()));

    // Wait for the stand-in to tell us where the shared file is.
    std::string mapPath;
    for (int i = 0; i < 200 && mapPath.empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (FILE* f = std::fopen((dir + "/map-path").c_str(), "r")) {
            char buf[512] = {};
            if (std::fgets(buf, sizeof buf, f) != nullptr) {
                mapPath = buf;
                while (!mapPath.empty() && mapPath.back() == '\n') {
                    mapPath.pop_back();
                }
            }
            std::fclose(f);
        }
    }
    ASSERT_FALSE(mapPath.empty());
    const int fd = open(mapPath.c_str(), O_RDWR);
    ASSERT_GE(fd, 0);
    void* map = mmap(nullptr, DBL_MAP_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    ASSERT_NE(map, MAP_FAILED);
    auto* h = static_cast<dbl_header*>(map);
    EXPECT_EQ(DBL_LOAD32(&h->magic), DBL_MAGIC);
    EXPECT_EQ(h->host_pid, static_cast<uint32_t>(getpid()));

    // Not showing yet: frames are refused.
    const std::vector<uint8_t> frame(64 * 32 * 4, 0x7f);
    EXPECT_FALSE(dusk::bottom::pushFrame(frame.data(), 64, 32));

    // Play the helper: a 1240x1080 panel comes up.
    DBL_STORE32(&h->panel_w, 1240u);
    DBL_STORE32(&h->panel_h, 1080u);
    DBL_STORE32(&h->helper_ready, DBL_LOAD32(&h->helper_ready) + 1);
    for (int i = 0; i < 200 && dusk::bottom::state() != dusk::bottom::State::Showing; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(dusk::bottom::state(), dusk::bottom::State::Showing);
    uint32_t pw = 0, ph = 0;
    ASSERT_TRUE(dusk::bottom::panelSize(pw, ph));
    EXPECT_EQ(pw, 1240u);
    EXPECT_EQ(ph, 1080u);

    // A frame arrives in buffer seq & 1 with its size.
    ASSERT_TRUE(dusk::bottom::pushFrame(frame.data(), 64, 32));
    const uint64_t seq = DBL_LOAD64(&h->frame_seq);
    EXPECT_EQ(seq, 1u);
    EXPECT_EQ(DBL_LOAD32(&h->frame_w), 64u);
    EXPECT_EQ(DBL_LOAD32(&h->frame_h), 32u);
    EXPECT_EQ(dbl_pixels(map, seq)[0], 0x7f);
    EXPECT_EQ(dbl_pixels(map, seq)[64 * 32 * 4 - 1], 0x7f);
    // Too large for the shared buffers: refused, nothing written.
    EXPECT_FALSE(dusk::bottom::pushFrame(frame.data(), DBL_MAX_W + 1, 1));
    EXPECT_EQ(DBL_LOAD64(&h->frame_seq), 1u);

    // Fingers written by the "helper" reach the touch sink as a tap.
    auto writeTouch = [&](int32_t id, float x, float y, int down) {
        const uint32_t head = h->touch_head;
        h->touch[head % DBL_TOUCH_RING] = dbl_touch{id, x, y, down};
        DBL_STORE32(&h->touch_head, head + 1);
    };
    writeTouch(5, 0.75f, 0.25f, 1);
    writeTouch(5, 0.75f, 0.25f, 0);
    std::vector<Call> calls;
    for (int i = 0; i < 200 && calls.size() < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        auto more = takeCalls();
        calls.insert(calls.end(), more.begin(), more.end());
    }
    ASSERT_EQ(calls.size(), 2u);
    EXPECT_EQ(calls[0].action, 0);
    EXPECT_FLOAT_EQ(calls[0].a, 0.75f);
    EXPECT_FLOAT_EQ(calls[0].b, 0.25f);
    EXPECT_EQ(calls[1].action, 2);

    // Stopping tells the helper to quit and removes the shared file.
    dusk::bottom::stop();
    EXPECT_EQ(DBL_LOAD32(&h->quit), 1u);
    EXPECT_NE(access(mapPath.c_str(), F_OK), 0);
    munmap(map, DBL_MAP_BYTES);
    unsetenv("DUSK_BOTTOM_HELPER");
    unsetenv("DUSK_BOTTOM_DIRECT");
    unsetenv("DUSK_BOTTOM_LOG");
}

TEST(BottomLink, WantedFollowsSwitch) {
    setenv("DUSK_BOTTOM", "helper", 1);
    EXPECT_TRUE(dusk::bottom::wanted());
    setenv("DUSK_BOTTOM", "window", 1);
    EXPECT_FALSE(dusk::bottom::wanted());
    unsetenv("DUSK_BOTTOM");
}

}  // namespace
