/* Dusklight bottom-screen link (Linux).
 *
 * The game (dusklight) and dusklight-bottom, the window on a dual-screen
 * handheld's second screen, share one file in /dev/shm (or $XDG_RUNTIME_DIR).
 * The game writes the companion dashboard's pixels into it; the bottom window
 * shows them and writes the fingers back.
 *
 * Two processes, not one second window, because in ArmadaOS Game Mode the
 * bottom screen is its own Xwayland display behind its own gamescope, which a
 * window of the game's process cannot reach: it is reached only by a program
 * started through armada-run-bottom.
 *
 * Plain C so the helper can include it. Every field is written by exactly one
 * side (noted per field); counters are read/written with the acquire/release
 * helpers below.
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#pragma once
#include <stdint.h>

#define DBL_MAGIC 0x314C4244u /* "DBL1" */
#define DBL_VERSION 1u
#define DBL_MAX_W 2048u
#define DBL_MAX_H 2048u
#define DBL_BUF_BYTES ((uint64_t)DBL_MAX_W * DBL_MAX_H * 4u)
#define DBL_TOUCH_RING 256u
#define DBL_PIXELS_OFF 16384u
/* Two frame buffers: the game fills buffer (seq+1)&1 while the helper may
 * still be reading buffer seq&1. */
#define DBL_MAP_BYTES (DBL_PIXELS_OFF + 2u * DBL_BUF_BYTES)

/* Helper exit code: there is no second screen here, do not start it again. */
#define DBL_EXIT_NO_SCREEN 3

typedef struct {
    int32_t id;   /* finger id (0 = mouse) */
    float x, y;   /* 0..1 across the bottom window */
    int32_t down; /* 1 = down or moving, 0 = lifted */
} dbl_touch;

typedef struct {
    uint32_t magic, version;
    uint32_t host_pid;     /* game */
    uint32_t helper_pid;   /* helper */
    uint32_t panel_w;      /* helper: bottom window size in pixels */
    uint32_t panel_h;      /* helper */
    uint32_t helper_ready; /* helper: bumped each time its window comes up */
    uint32_t quit;         /* game: 1 = helper should close */
    uint64_t frame_seq;    /* game: frame N's pixels are in buffer N & 1 */
    uint32_t frame_w;      /* game: size of the newest frame */
    uint32_t frame_h;      /* game */
    uint32_t touch_head;   /* helper: touches ever written */
    uint32_t shown_frames; /* helper: frames presented, for the log */
    char where[64];        /* helper: e.g. "x11 :1 (Game Mode)", for the log */
    dbl_touch touch[DBL_TOUCH_RING]; /* helper */
} dbl_header;

#ifdef __cplusplus
static_assert(sizeof(dbl_header) <= DBL_PIXELS_OFF, "dbl_header too big");
#else
_Static_assert(sizeof(dbl_header) <= DBL_PIXELS_OFF, "dbl_header too big");
#endif

#define DBL_LOAD32(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define DBL_STORE32(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define DBL_LOAD64(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define DBL_STORE64(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)

static inline uint8_t* dbl_pixels(void* map, uint64_t seq) {
    return (uint8_t*)map + DBL_PIXELS_OFF + (seq & 1u) * DBL_BUF_BYTES;
}
