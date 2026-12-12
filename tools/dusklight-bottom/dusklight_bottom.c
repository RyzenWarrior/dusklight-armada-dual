/* dusklight-bottom: shows Dusklight's companion dashboard on a dual-screen
 * Linux handheld's second screen (the AYN Thor on ArmadaOS) and sends the
 * fingers back. Started by the game (src/dusk/bottom_bridge.cpp):
 *
 *   ArmadaOS Game Mode:  armada-run-bottom -- dusklight-bottom <shared file>
 *   Desktop / elsewhere: dusklight-bottom <shared file>
 *
 * In Game Mode the bottom screen is a separate Xwayland display under its own
 * gamescope. armada-run-bottom leaves the details of that display in an env
 * file; this program loads it, opens its window there with SDL's X11 driver
 * and tags the window as the bottom layer's Steam game so gamescope shows it
 * above ArmadaOS's own bottom-screen UI, re-asserting that every couple of
 * seconds. On a desktop it opens full screen on the smaller of the screens
 * that are not the game's.
 *
 * Environment:
 *   DUSK_BOTTOM_ARMADA=1        set by the game when started through
 *                               armada-run-bottom
 *   DUSK_BOTTOM_ENV=<path>      the armada env file (default: search)
 *   DUSK_BOTTOM_VIDEO=wayland   Game Mode: be a Wayland client of the bottom
 *                               gamescope instead of an X11 one
 *   DUSK_BOTTOM_APPID=<n>       Steam app id claimed for the bottom layer
 *   DUSK_BOTTOM_DISPLAY=<n>     desktop: index of the screen to use
 *   DUSK_BOTTOM_WINDOWED=1      desktop: a normal window (for testing)
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <SDL3/SDL.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "dusk/bottom_link.h"

#define LOG(...)                                   \
    do {                                           \
        fprintf(stderr, "dusklight-bottom: ");     \
        fprintf(stderr, __VA_ARGS__);              \
        fputc('\n', stderr);                       \
        fflush(stderr);                            \
    } while (0)

static volatile sig_atomic_t g_quit;
static void on_signal(int sig) {
    (void)sig;
    g_quit = 1;
}

static int env_int(const char* key, int def) {
    const char* v = getenv(key);
    return (v != NULL && *v != '\0') ? atoi(v) : def;
}

/* ---- ArmadaOS Game Mode: the bottom display's environment ------------------ */

static int find_armada_env(char* out, size_t n) {
    const char* o = getenv("DUSK_BOTTOM_ENV");
    if (o != NULL && *o != '\0') {
        snprintf(out, n, "%s", o);
        return access(out, R_OK) == 0;
    }
    const char* rt = getenv("XDG_RUNTIME_DIR");
    if (rt != NULL && *rt != '\0') {
        snprintf(out, n, "%s/armada-bottom-env", rt);
        if (access(out, R_OK) == 0) {
            return 1;
        }
    }
    snprintf(out, n, "/run/user/%u/armada-bottom-env", (unsigned)getuid());
    if (access(out, R_OK) == 0) {
        return 1;
    }
    snprintf(out, n, "/armada-bottom-env");
    return access(out, R_OK) == 0;
}

/* KEY=value lines, optionally "export KEY=value", values optionally quoted. */
static int load_armada_env(void) {
    char path[512];
    if (!find_armada_env(path, sizeof path)) {
        return 0;
    }
    FILE* f = fopen(path, "r");
    if (f == NULL) {
        return 0;
    }
    char line[4096];
    int count = 0;
    while (fgets(line, sizeof line, f) != NULL) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        char* key = line;
        while (*key == ' ' || *key == '\t') {
            ++key;
        }
        if (*key == '\0' || *key == '#') {
            continue;
        }
        if (strncmp(key, "export ", 7) == 0) {
            key += 7;
        }
        char* eq = strchr(key, '=');
        if (eq == NULL || eq == key) {
            continue;
        }
        *eq = '\0';
        char* val = eq + 1;
        size_t vlen = strlen(val);
        if (vlen >= 2 && (val[0] == '"' || val[0] == '\'') && val[vlen - 1] == val[0]) {
            val[vlen - 1] = '\0';
            ++val;
        }
        setenv(key, val, 1);
        ++count;
    }
    fclose(f);
    LOG("loaded %d settings from %s", count, path);
    return 1;
}

/* libX11 at run time, so the helper still starts where there is none. */
typedef struct _XDisplay XDisplay;
typedef unsigned long XAtomOrId;
static struct {
    void* lib;
    XAtomOrId (*InternAtom)(XDisplay*, const char*, int);
    int (*ChangeProperty)(XDisplay*, XAtomOrId, XAtomOrId, XAtomOrId, int, int,
        const unsigned char*, int);
    int (*RaiseWindow)(XDisplay*, XAtomOrId);
    int (*Flush)(XDisplay*);
} X;

static int load_x11(void) {
    X.lib = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
    if (X.lib == NULL) {
        LOG("libX11.so.6 not available (%s); cannot claim the bottom layer", dlerror());
        return 0;
    }
    *(void**)&X.InternAtom = dlsym(X.lib, "XInternAtom");
    *(void**)&X.ChangeProperty = dlsym(X.lib, "XChangeProperty");
    *(void**)&X.RaiseWindow = dlsym(X.lib, "XRaiseWindow");
    *(void**)&X.Flush = dlsym(X.lib, "XFlush");
    if (!X.InternAtom || !X.ChangeProperty || !X.RaiseWindow || !X.Flush) {
        LOG("libX11 is missing functions");
        X.lib = NULL;
        return 0;
    }
    return 1;
}

/* The app id ArmadaOS's dual-screen emulator builds use for the bottom layer. */
#define DEFAULT_BOTTOM_APPID 852199u
#define X_ATOM_CARDINAL 6
#define X_PROP_MODE_REPLACE 0

static void claim_bottom_layer(SDL_Window* win, int verbose) {
    const char* drv = SDL_GetCurrentVideoDriver();
    if (X.lib == NULL || drv == NULL || strcmp(drv, "x11") != 0) {
        return;
    }
    SDL_PropertiesID p = SDL_GetWindowProperties(win);
    XDisplay* dpy = (XDisplay*)SDL_GetPointerProperty(p, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, NULL);
    XAtomOrId xid = (XAtomOrId)SDL_GetNumberProperty(p, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
    if (dpy == NULL || xid == 0) {
        return;
    }
    const uint32_t appid = (uint32_t)env_int("DUSK_BOTTOM_APPID", (int)DEFAULT_BOTTOM_APPID);
    const XAtomOrId steamGame = X.InternAtom(dpy, "STEAM_GAME", 0);
    const XAtomOrId baseLayer = X.InternAtom(dpy, "GAMESCOPECTRL_BASELAYER_APPID", 0);
    X.ChangeProperty(dpy, xid, steamGame, X_ATOM_CARDINAL, 32, X_PROP_MODE_REPLACE,
        (const unsigned char*)&appid, 1);
    if (baseLayer != 0) {
        X.ChangeProperty(dpy, xid, baseLayer, X_ATOM_CARDINAL, 32, X_PROP_MODE_REPLACE,
            (const unsigned char*)&appid, 1);
    }
    X.RaiseWindow(dpy, xid);
    X.Flush(dpy);
    if (verbose) {
        LOG("claimed the bottom layer (app id %u, X window 0x%lx)", appid, (unsigned long)xid);
    }
}

/* ---- which screen ------------------------------------------------------------ */

static SDL_DisplayID pick_display(int armada) {
    int n = 0;
    SDL_DisplayID* ids = SDL_GetDisplays(&n);
    SDL_DisplayID pick = 0;
    if (ids == NULL || n <= 0) {
        SDL_free(ids);
        return 0;
    }
    for (int i = 0; i < n; ++i) {
        SDL_Rect b = {0};
        SDL_GetDisplayBounds(ids[i], &b);
        const char* name = SDL_GetDisplayName(ids[i]);
        LOG("screen %d: %s %dx%d at %d,%d", i, name ? name : "?", b.w, b.h, b.x, b.y);
    }
    const int want = env_int("DUSK_BOTTOM_DISPLAY", -1);
    if (want >= 0 && want < n) {
        pick = ids[want];
    } else if (armada) {
        pick = ids[0]; /* the bottom display holds only the bottom screen */
    } else if (n >= 2) {
        /* Not the primary (the game's), and the smallest of the rest: the
         * Thor's 3.9" panel next to its 6" one. */
        const SDL_DisplayID primary = SDL_GetPrimaryDisplay();
        long best = -1;
        for (int i = 0; i < n; ++i) {
            if (ids[i] == primary) {
                continue;
            }
            SDL_Rect b = {0};
            SDL_GetDisplayBounds(ids[i], &b);
            const long area = (long)b.w * b.h;
            if (best < 0 || area < best) {
                best = area;
                pick = ids[i];
            }
        }
    }
    SDL_free(ids);
    return pick;
}

/* ---- main -------------------------------------------------------------------- */

static void push_touch(dbl_header* h, int32_t id, float x, float y, int down) {
    if (x < 0.0f) x = 0.0f;
    if (x > 1.0f) x = 1.0f;
    if (y < 0.0f) y = 0.0f;
    if (y > 1.0f) y = 1.0f;
    const uint32_t head = h->touch_head; /* only this process writes it */
    dbl_touch* t = &h->touch[head % DBL_TOUCH_RING];
    t->id = id;
    t->x = x;
    t->y = y;
    t->down = down;
    DBL_STORE32(&h->touch_head, head + 1);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <shared file>\n", argv[0]);
        return 2;
    }
    const char* mapPath = argv[1];
    LOG("starting (link version %u, pid %d)", DBL_VERSION, (int)getpid());
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);

    const int fd = open(mapPath, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        LOG("cannot open %s: %s", mapPath, strerror(errno));
        return 1;
    }
    void* map = mmap(NULL, DBL_MAP_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        LOG("mmap: %s", strerror(errno));
        return 1;
    }
    dbl_header* h = (dbl_header*)map;
    if (DBL_LOAD32(&h->magic) != DBL_MAGIC || h->version != DBL_VERSION) {
        LOG("%s is not a Dusklight bottom-screen file (version mismatch?)", mapPath);
        return 1;
    }
    DBL_STORE32(&h->helper_pid, (uint32_t)getpid());
    const pid_t host = (pid_t)h->host_pid;

    /* Game Mode: armada-run-bottom can write its env file just as we start,
     * so give it up to five seconds. */
    const int armada = env_int("DUSK_BOTTOM_ARMADA", 0) != 0;
    if (armada) {
        for (int i = 0; i < 50; ++i) {
            if (load_armada_env() && getenv("DISPLAY") != NULL && *getenv("DISPLAY") != '\0') {
                break;
            }
            usleep(100000);
        }
        const char* d = getenv("DISPLAY");
        if (d == NULL || *d == '\0') {
            LOG("Game Mode, but no DISPLAY for the bottom screen; giving up");
            return DBL_EXIT_NO_SCREEN;
        }
        const char* video = getenv("DUSK_BOTTOM_VIDEO");
        if (video != NULL && strcmp(video, "wayland") == 0) {
            if (getenv("WAYLAND_DISPLAY") == NULL || *getenv("WAYLAND_DISPLAY") == '\0') {
                setenv("WAYLAND_DISPLAY", "gamescope-secondary", 1);
            }
            setenv("SDL_VIDEODRIVER", "wayland,x11", 1);
        } else {
            setenv("SDL_VIDEODRIVER", "x11", 1);
        }
        LOG("Game Mode bottom screen: DISPLAY=%s WAYLAND_DISPLAY=%s", d,
            getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "-");
    }

    SDL_SetHint(SDL_HINT_APP_NAME, "Dusklight Bottom Screen");
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
    /* Real fingers stay fingers; the mouse is kept for desktop testing. */
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        LOG("SDL_Init: %s", SDL_GetError());
        return 1;
    }
    const char* drv = SDL_GetCurrentVideoDriver();
    if (drv != NULL && strcmp(drv, "x11") == 0 && armada) {
        load_x11();
    }
    {
        int nt = 0;
        SDL_TouchID* td = SDL_GetTouchDevices(&nt);
        LOG("video driver %s; %d touch device(s)%s%s", drv ? drv : "?", nt,
            nt > 0 && td ? ", first: " : "",
            nt > 0 && td && SDL_GetTouchDeviceName(td[0]) ? SDL_GetTouchDeviceName(td[0]) : "");
        SDL_free(td);
    }

    const SDL_DisplayID disp = pick_display(armada);
    if (disp == 0) {
        LOG("no second screen found");
        SDL_Quit();
        return DBL_EXIT_NO_SCREEN;
    }
    SDL_Rect bounds = {0};
    SDL_GetDisplayBounds(disp, &bounds);
    if (bounds.w <= 0 || bounds.h <= 0) {
        bounds.w = 1240;
        bounds.h = 1080;
    }
    const int windowed = env_int("DUSK_BOTTOM_WINDOWED", 0) != 0;

    SDL_PropertiesID cp = SDL_CreateProperties();
    SDL_SetStringProperty(cp, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Dusklight Bottom Screen");
    SDL_SetNumberProperty(cp, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(disp));
    SDL_SetNumberProperty(cp, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(disp));
    SDL_SetNumberProperty(cp, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, bounds.w);
    SDL_SetNumberProperty(cp, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, bounds.h);
    SDL_SetBooleanProperty(cp, SDL_PROP_WINDOW_CREATE_BORDERLESS_BOOLEAN, true);
    /* Game Mode: the bottom display holds one screen, so plain fullscreen at
     * creation is all it takes (gamescope is the window manager there).
     * Desktop: fullscreen is set after creation, below, because on Wayland
     * the position is ignored and only a fullscreen mode belonging to the
     * chosen screen puts the window on it. */
    const int desktopFullscreen = !armada && !windowed;
    SDL_SetBooleanProperty(cp, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, armada && !windowed);
    SDL_SetBooleanProperty(cp, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, desktopFullscreen);
    /* On a desktop the bottom window must not take keyboard/controller focus
     * from the game; in Game Mode it is alone on its display, and gamescope
     * wants a focusable window for the layer. */
    SDL_SetBooleanProperty(cp, SDL_PROP_WINDOW_CREATE_FOCUSABLE_BOOLEAN, armada ? true : false);
    SDL_Window* win = SDL_CreateWindowWithProperties(cp);
    SDL_DestroyProperties(cp);
    if (win == NULL) {
        LOG("window: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    if (desktopFullscreen) {
        /* The screen's own desktop mode as the fullscreen mode ties the window
         * to that screen on every backend (Wayland included); SDL keeps it
         * borderless, without a real mode switch, since it is the desktop
         * mode. */
        const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(disp);
        if (mode == NULL || !SDL_SetWindowFullscreenMode(win, mode)) {
            LOG("fullscreen mode for the screen: %s", SDL_GetError());
        }
        /* Shown first, then made fullscreen: some compositors only honour
         * the requested output for a window that is already mapped. */
        SDL_ShowWindow(win);
        SDL_SyncWindow(win);
        SDL_SetWindowFullscreen(win, true);
        SDL_SyncWindow(win);
        const SDL_DisplayID on = SDL_GetDisplayForWindow(win);
        if (on != disp) {
            LOG("the window landed on screen %u, not %u", (unsigned)on, (unsigned)disp);
        }
    }
    SDL_Renderer* ren = SDL_CreateRenderer(win, NULL);
    if (ren == NULL) {
        LOG("renderer: %s", SDL_GetError());
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }
    SDL_SetRenderVSync(ren, 1);
    if (armada) {
        SDL_HideCursor();
    }
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);
    SDL_RenderPresent(ren);
    if (armada) {
        claim_bottom_layer(win, 1);
    }

    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(win, &pw, &ph);
    DBL_STORE32(&h->panel_w, (uint32_t)pw);
    DBL_STORE32(&h->panel_h, (uint32_t)ph);
    snprintf(h->where, sizeof h->where, "%s %s%s", drv ? drv : "?",
        armada ? (getenv("DISPLAY") ? getenv("DISPLAY") : "?")
               : (SDL_GetDisplayName(disp) ? SDL_GetDisplayName(disp) : "?"),
        armada ? " (Game Mode)" : "");
    DBL_STORE32(&h->helper_ready, DBL_LOAD32(&h->helper_ready) + 1);
    LOG("window %dx%d on %s", pw, ph, h->where);

    SDL_Texture* tex = NULL;
    int texW = 0, texH = 0;
    uint64_t shownSeq = 0;
    int needDraw = 0;
    int mouseDown = 0;
    unsigned tick = 0;
    unsigned touchesLogged = 0;

    while (!g_quit && !DBL_LOAD32(&h->quit)) {
        if (host > 0 && kill(host, 0) != 0 && errno == ESRCH) {
            LOG("the game has exited");
            break;
        }

        const uint64_t seq = DBL_LOAD64(&h->frame_seq);
        if (seq != 0 && seq != shownSeq) {
            const int fw = (int)DBL_LOAD32(&h->frame_w);
            const int fh = (int)DBL_LOAD32(&h->frame_h);
            if (fw > 0 && fh > 0 && fw <= (int)DBL_MAX_W && fh <= (int)DBL_MAX_H) {
                if (tex == NULL || texW != fw || texH != fh) {
                    if (tex != NULL) {
                        SDL_DestroyTexture(tex);
                    }
                    tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA32,
                        SDL_TEXTUREACCESS_STREAMING, fw, fh);
                    if (tex != NULL) {
                        SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
                        LOG("first %dx%d frame", fw, fh);
                    }
                    texW = fw;
                    texH = fh;
                }
                if (tex != NULL) {
                    SDL_UpdateTexture(tex, NULL, dbl_pixels(map, seq), fw * 4);
                }
                shownSeq = seq;
                needDraw = 1;
            }
        }
        if (needDraw) {
            SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
            SDL_RenderClear(ren);
            if (tex != NULL) {
                SDL_RenderTexture(ren, tex, NULL, NULL);
            }
            SDL_RenderPresent(ren);
            DBL_STORE32(&h->shown_frames, DBL_LOAD32(&h->shown_frames) + 1);
            needDraw = 0;
        }

        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_EVENT_QUIT:
                g_quit = 1;
                break;
            case SDL_EVENT_WINDOW_EXPOSED:
                needDraw = 1;
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                SDL_GetWindowSizeInPixels(win, &pw, &ph);
                DBL_STORE32(&h->panel_w, (uint32_t)pw);
                DBL_STORE32(&h->panel_h, (uint32_t)ph);
                LOG("window is now %dx%d", pw, ph);
                needDraw = 1;
                break;
            case SDL_EVENT_FINGER_DOWN:
            case SDL_EVENT_FINGER_MOTION:
            case SDL_EVENT_FINGER_UP:
            case SDL_EVENT_FINGER_CANCELED: {
                if (e.tfinger.windowID != 0 && e.tfinger.windowID != SDL_GetWindowID(win)) {
                    break;
                }
                const int down = e.type == SDL_EVENT_FINGER_DOWN || e.type == SDL_EVENT_FINGER_MOTION;
                const int32_t id = (int32_t)(e.tfinger.fingerID & 0x3fffffff) + 1;
                if (touchesLogged < 5) {
                    LOG("finger %d %s at %.3f,%.3f", id, down ? "down" : "up", e.tfinger.x, e.tfinger.y);
                    ++touchesLogged;
                }
                push_touch(h, id, e.tfinger.x, e.tfinger.y, down);
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP: {
                if (e.button.which == SDL_TOUCH_MOUSEID || e.button.button != SDL_BUTTON_LEFT) {
                    break;
                }
                int ww = 0, wh = 0;
                SDL_GetWindowSize(win, &ww, &wh);
                if (ww <= 0 || wh <= 0) {
                    break;
                }
                mouseDown = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
                push_touch(h, 0, e.button.x / (float)ww, e.button.y / (float)wh, mouseDown);
                break;
            }
            case SDL_EVENT_MOUSE_MOTION: {
                if (e.motion.which == SDL_TOUCH_MOUSEID || !mouseDown) {
                    break;
                }
                int ww = 0, wh = 0;
                SDL_GetWindowSize(win, &ww, &wh);
                if (ww <= 0 || wh <= 0) {
                    break;
                }
                push_touch(h, 0, e.motion.x / (float)ww, e.motion.y / (float)wh, 1);
                break;
            }
            default:
                break;
            }
        }

        /* Something else on the bottom display may come back to the front. */
        if (armada && (++tick % 250) == 0) {
            claim_bottom_layer(win, 0);
        }
        SDL_Delay(needDraw ? 1 : 4);
    }

    LOG("closing after %u frames", DBL_LOAD32(&h->shown_frames));
    if (tex != NULL) {
        SDL_DestroyTexture(tex);
    }
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    DBL_STORE32(&h->helper_pid, 0u);
    munmap(map, DBL_MAP_BYTES);
    return 0;
}
