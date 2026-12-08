// Game side of the Linux bottom-screen link. See bottom_bridge.h.
// SPDX-License-Identifier: CC0-1.0

#include "dusk/bottom_bridge.h"

#if defined(__linux__) && !defined(__ANDROID__) && !defined(ANDROID) && !defined(TARGET_ANDROID)

#include "dusk/bottom_link.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <spawn.h>
#include <string>
#include <vector>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace dusk::bottom {
namespace {

constexpr const char* kArmadaRunBottom = "/usr/bin/armada-run-bottom";
constexpr const char* kHelperName = "dusklight-bottom";
constexpr int kMaxStarts = 5;

Sinks g_sinks;
std::mutex g_lifecycle;  // start/stop
std::thread g_thread;
std::atomic<bool> g_stop{false};
std::atomic<State> g_state{State::Off};
std::string g_mapPath;
void* g_map = nullptr;
uint64_t g_seq = 0;  // game thread only

dbl_header* header() { return static_cast<dbl_header*>(g_map); }

void logf(int level, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_sinks.log != nullptr) {
        g_sinks.log(level, buf);
    } else {
        std::fprintf(stderr, "[bottom] %s\n", buf);
    }
}

bool envOn(const char* key, bool def) {
    const char* v = std::getenv(key);
    if (v == nullptr || *v == '\0') {
        return def;
    }
    return !(std::strcmp(v, "0") == 0 || std::strcmp(v, "off") == 0 ||
             std::strcmp(v, "false") == 0 || std::strcmp(v, "no") == 0);
}

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool alive(pid_t pid) { return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM); }

// ---- the shared file --------------------------------------------------------

bool makeMap() {
    const char* dir = "/dev/shm";
    if (access(dir, W_OK) != 0) {
        dir = std::getenv("XDG_RUNTIME_DIR");
        if (dir == nullptr || access(dir, W_OK) != 0) {
            dir = "/tmp";
        }
    }
    g_mapPath = std::string(dir) + "/dusklight-bottom-" + std::to_string(getpid());
    const int fd = open(g_mapPath.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        logf(1, "cannot create %s: %s", g_mapPath.c_str(), std::strerror(errno));
        return false;
    }
    // Sparse: the 32 MB of frame space only costs what is actually written.
    if (ftruncate(fd, static_cast<off_t>(DBL_MAP_BYTES)) != 0) {
        logf(1, "ftruncate %s: %s", g_mapPath.c_str(), std::strerror(errno));
        close(fd);
        unlink(g_mapPath.c_str());
        return false;
    }
    void* map = mmap(nullptr, DBL_MAP_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        logf(1, "mmap %s: %s", g_mapPath.c_str(), std::strerror(errno));
        unlink(g_mapPath.c_str());
        return false;
    }
    g_map = map;
    dbl_header* h = header();
    h->version = DBL_VERSION;
    h->host_pid = static_cast<uint32_t>(getpid());
    DBL_STORE32(&h->magic, DBL_MAGIC);  // last: the helper checks it first
    return true;
}

// ---- starting the helper -----------------------------------------------------

std::string helperPath() {
    if (const char* p = std::getenv("DUSK_BOTTOM_HELPER"); p != nullptr && *p != '\0') {
        return p;
    }
    char self[1024];
    const ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n <= 0) {
        return {};
    }
    self[n] = '\0';
    std::string dir(self);
    const auto slash = dir.rfind('/');
    if (slash == std::string::npos) {
        return {};
    }
    dir.resize(slash);
    return dir + "/" + kHelperName;
}

// The child's environment: ours, minus LD_PRELOAD (Steam's overlay has no
// business in the helper), plus DUSK_BOTTOM_ARMADA when going through
// armada-run-bottom. Built before spawning: the game is multi-threaded, so
// nothing that allocates may run between fork and exec.
std::vector<std::string> childEnv(bool armada) {
    std::vector<std::string> env;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        if (std::strncmp(*e, "LD_PRELOAD=", 11) == 0 ||
            std::strncmp(*e, "DUSK_BOTTOM_ARMADA=", 19) == 0)
        {
            continue;
        }
        env.emplace_back(*e);
    }
    if (armada) {
        env.emplace_back("DUSK_BOTTOM_ARMADA=1");
    }
    return env;
}

pid_t spawnArgs(const std::vector<std::string>& args, bool armada, const std::string& logPath,
    bool appendLog)
{
    std::vector<char*> argv;
    for (const auto& a : args) {
        argv.push_back(const_cast<char*>(a.c_str()));
    }
    argv.push_back(nullptr);
    const std::vector<std::string> env = childEnv(armada);
    std::vector<char*> envp;
    for (const auto& e : env) {
        envp.push_back(const_cast<char*>(e.c_str()));
    }
    envp.push_back(nullptr);

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, logPath.c_str(),
        O_WRONLY | O_CREAT | (appendLog ? O_APPEND : O_TRUNC), 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    // Own session: a Ctrl+C or a signal to the game's group does not reach
    // it directly; it closes when the game says so or the game is gone.
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
    pid_t pid = -1;
    const int rc = posix_spawn(&pid, argv[0], &fa, &attr, argv.data(), envp.data());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) {
        logf(1, "cannot start %s: %s", argv[0], std::strerror(rc));
        return -1;
    }
    return pid;
}

pid_t spawnHelper(bool& viaArmada, int startNo) {
    const std::string exe = helperPath();
    if (exe.empty() || access(exe.c_str(), X_OK) != 0) {
        logf(1, "bottom-screen helper %s is missing", exe.empty() ? kHelperName : exe.c_str());
        return -1;
    }
    std::string logPath;
    if (const char* l = std::getenv("DUSK_BOTTOM_LOG"); l != nullptr && *l != '\0') {
        logPath = l;
    } else {
        logPath = "/tmp/dusklight-bottom-" + std::to_string(getuid()) + ".log";
    }
    viaArmada = !envOn("DUSK_BOTTOM_DIRECT", false) && access(kArmadaRunBottom, X_OK) == 0;

    pid_t pid = -1;
    if (viaArmada) {
        pid = spawnArgs({kArmadaRunBottom, "--", exe, g_mapPath}, true, logPath, startNo > 1);
        if (pid < 0) {
            viaArmada = false;
        }
    }
    if (pid < 0) {
        pid = spawnArgs({exe, g_mapPath}, false, logPath, startNo > 1);
    }
    if (pid > 0) {
        logf(0, "bottom screen: helper started (%s), log: %s",
            viaArmada ? "through armada-run-bottom" : "directly", logPath.c_str());
    }
    return pid;
}

// ---- battery -----------------------------------------------------------------

bool readFile(const std::string& path, char* out, size_t n) {
    FILE* f = std::fopen(path.c_str(), "r");
    if (f == nullptr) {
        return false;
    }
    size_t len = std::fread(out, 1, n - 1, f);
    std::fclose(f);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == ' ')) {
        --len;
    }
    out[len] = '\0';
    return true;
}

void pollBattery() {
    if (g_sinks.battery == nullptr) {
        return;
    }
    DIR* d = opendir("/sys/class/power_supply");
    if (d == nullptr) {
        return;
    }
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') {
            continue;
        }
        const std::string base = std::string("/sys/class/power_supply/") + e->d_name;
        char type[32], cap[16], status[32];
        if (!readFile(base + "/type", type, sizeof type) || std::strcmp(type, "Battery") != 0) {
            continue;
        }
        if (!readFile(base + "/capacity", cap, sizeof cap)) {
            continue;
        }
        const bool charging = readFile(base + "/status", status, sizeof status) &&
            (std::strcmp(status, "Charging") == 0 || std::strcmp(status, "Full") == 0);
        g_sinks.battery(std::atoi(cap), charging);
        break;
    }
    closedir(d);
}

// ---- fingers -> companion gestures -------------------------------------------
//
// Mirrors DuskActivity's Android listener: one finger is down/move/up; as soon
// as a second finger lands the single-finger gesture is cancelled and the
// change in distance between the first two fingers becomes pinch steps. After
// a pinch nothing more is sent until every finger has lifted, so the finger
// that stays down cannot turn into a stray tap or drag.

struct Gestures {
    std::map<int32_t, std::pair<float, float>> fingers;  // id -> panel pixels
    int32_t primary = -1;
    bool pinching = false;
    float prevSpan = 0.0f;

    float span() const {
        auto it = fingers.begin();
        const auto a = it->second;
        const auto b = (++it)->second;
        return std::hypot(a.first - b.first, a.second - b.second);
    }

    void feed(const dbl_touch& t, uint32_t pw, uint32_t ph) {
        const float px = t.x * static_cast<float>(pw);
        const float py = t.y * static_cast<float>(ph);
        const bool known = fingers.count(t.id) != 0;
        if (t.down) {
            fingers[t.id] = {px, py};
        } else {
            fingers.erase(t.id);
        }

        if (fingers.size() >= 2) {
            if (!pinching) {
                pinching = true;
                primary = -1;
                if (g_sinks.touch != nullptr) {
                    g_sinks.touch(3, 0.0f, 0.0f);
                }
                prevSpan = span();
                return;
            }
            const float s = span();
            if (prevSpan > 1.0f && s > 1.0f && g_sinks.pinch != nullptr) {
                const float f = s / prevSpan;
                if (std::fabs(f - 1.0f) > 0.001f) {
                    g_sinks.pinch(f);
                }
            }
            prevSpan = s;
            return;
        }
        if (pinching) {
            if (fingers.empty()) {
                pinching = false;
            }
            return;
        }
        if (g_sinks.touch == nullptr) {
            return;
        }
        if (t.down && !known && fingers.size() == 1) {
            primary = t.id;
            g_sinks.touch(0, t.x, t.y);
        } else if (t.down && t.id == primary) {
            g_sinks.touch(1, t.x, t.y);
        } else if (!t.down && t.id == primary) {
            g_sinks.touch(2, t.x, t.y);
            primary = -1;
        }
    }

    void reset() {
        if (primary >= 0 && g_sinks.touch != nullptr) {
            g_sinks.touch(3, 0.0f, 0.0f);
        }
        fingers.clear();
        primary = -1;
        pinching = false;
        prevSpan = 0.0f;
    }
};

Gestures g_testGestures;

// ---- worker ------------------------------------------------------------------

void worker() {
    dbl_header* h = header();
    Gestures gestures;
    pid_t child = -1;    // our own child (helper, or armada-run-bottom)
    pid_t helper = -1;   // the window process, once known
    bool viaArmada = false;
    int starts = 0;
    int64_t nextSpawn = 0;
    int64_t adoptUntil = 0;
    int64_t nextBattery = 0;
    uint32_t readySeen = DBL_LOAD32(&h->helper_ready);
    uint32_t tail = 0;

    while (!g_stop.load()) {
        const int64_t now = nowMs();
        const State st = g_state.load();

        // (Re)start the helper.
        if (child < 0 && helper < 0 && st != State::NoScreen && st != State::Failed &&
            now >= nextSpawn)
        {
            if (starts >= kMaxStarts) {
                logf(1, "bottom screen: helper closed %d times; giving up for this session",
                    starts);
                g_state = State::Failed;
            } else {
                ++starts;
                DBL_STORE32(&h->helper_pid, 0u);
                child = spawnHelper(viaArmada, starts);
                if (child < 0) {
                    g_state = State::Failed;
                } else {
                    g_state = State::Starting;
                }
            }
        }

        // Reap our child.
        if (child > 0) {
            int ws = 0;
            if (waitpid(child, &ws, WNOHANG) == child) {
                const int code = WIFEXITED(ws) ? WEXITSTATUS(ws)
                                               : 128 + (WIFSIGNALED(ws) ? WTERMSIG(ws) : 0);
                child = -1;
                if (code == DBL_EXIT_NO_SCREEN) {
                    logf(0, "bottom screen: no second screen here (see the helper log)");
                    g_state = State::NoScreen;
                    helper = -1;
                } else if (code == 0 && viaArmada) {
                    // armada-run-bottom may hand the window off and return;
                    // the window's own pid (helper_pid) is what is watched
                    // from here on.
                    if (helper < 0) {
                        adoptUntil = now + 8000;
                    }
                } else {
                    logf(1, "bottom screen: helper exited (%d)", code);
                    helper = -1;
                    nextSpawn = now + 1000LL * starts;
                    if (st == State::Showing) {
                        g_state = State::Starting;
                    }
                }
            }
        }

        // Learn (or lose) the window process.
        const pid_t hp = static_cast<pid_t>(DBL_LOAD32(&h->helper_pid));
        if (helper < 0 && hp > 0 && alive(hp)) {
            helper = hp;
            adoptUntil = 0;
        } else if (helper > 0 && !alive(helper)) {
            logf(1, "bottom screen: window closed");
            helper = -1;
            gestures.reset();
            nextSpawn = now + 1000LL * starts;
            if (g_state.load() == State::Showing) {
                g_state = State::Starting;
            }
        }
        if (adoptUntil != 0 && helper < 0 && child < 0 && now > adoptUntil) {
            logf(1, "bottom screen: the window never came up");
            adoptUntil = 0;
            nextSpawn = now + 1000LL * starts;
        }

        const uint32_t ready = DBL_LOAD32(&h->helper_ready);
        if (ready != readySeen) {
            readySeen = ready;
            if (helper > 0 || child > 0) {
                g_state = State::Showing;
                logf(0, "bottom screen: showing on %.*s (%ux%u)", static_cast<int>(sizeof h->where),
                    h->where, DBL_LOAD32(&h->panel_w), DBL_LOAD32(&h->panel_h));
            }
        }

        // Fingers.
        const uint32_t head = DBL_LOAD32(&h->touch_head);
        if (head - tail > DBL_TOUCH_RING) {
            tail = head - DBL_TOUCH_RING;
        }
        const uint32_t pw = DBL_LOAD32(&h->panel_w);
        const uint32_t ph = DBL_LOAD32(&h->panel_h);
        while (tail != head) {
            const dbl_touch t = h->touch[tail % DBL_TOUCH_RING];
            ++tail;
            if (g_state.load() == State::Showing && pw != 0 && ph != 0) {
                gestures.feed(t, pw, ph);
            }
        }

        if (now >= nextBattery) {
            nextBattery = now + 10000;
            pollBattery();
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }

    // Shutting down.
    gestures.reset();
    DBL_STORE32(&h->quit, 1u);
    const pid_t last = static_cast<pid_t>(DBL_LOAD32(&h->helper_pid));
    if (last > 0) {
        kill(last, SIGTERM);
    }
    if (child > 0) {
        if (child != last) {
            kill(child, SIGTERM);
        }
        waitpid(child, nullptr, 0);
    }
}

void stopAtExit() { stop(); }

}  // namespace

bool wanted() {
    const char* mode = std::getenv("DUSK_BOTTOM");
    if (mode != nullptr && std::strcmp(mode, "helper") == 0) {
        return true;
    }
    if (mode != nullptr && std::strcmp(mode, "window") == 0) {
        return false;
    }
    return access(kArmadaRunBottom, X_OK) == 0;
}

bool start(const Sinks& sinks) {
    std::lock_guard lock{g_lifecycle};
    if (g_map != nullptr) {
        return true;
    }
    g_sinks = sinks;
    if (!makeMap()) {
        g_state = State::Failed;
        return false;
    }
    g_seq = 0;
    g_stop = false;
    g_state = State::Off;
    g_thread = std::thread(worker);
    static bool s_atexit = false;
    if (!s_atexit) {
        s_atexit = true;
        std::atexit(stopAtExit);
    }
    return true;
}

void stop() {
    std::lock_guard lock{g_lifecycle};
    if (g_map == nullptr) {
        return;
    }
    g_stop = true;
    if (g_thread.joinable()) {
        g_thread.join();
    }
    munmap(g_map, DBL_MAP_BYTES);
    g_map = nullptr;
    unlink(g_mapPath.c_str());
    g_mapPath.clear();
    if (g_state.load() != State::NoScreen) {
        g_state = State::Off;
    }
}

State state() { return g_state.load(); }

bool panelSize(uint32_t& width, uint32_t& height) {
    if (g_map == nullptr || g_state.load() != State::Showing) {
        return false;
    }
    width = DBL_LOAD32(&header()->panel_w);
    height = DBL_LOAD32(&header()->panel_h);
    return width != 0 && height != 0;
}

bool pushFrame(const uint8_t* rgba, uint32_t width, uint32_t height) {
    if (g_map == nullptr || g_state.load() != State::Showing || rgba == nullptr || width == 0 ||
        height == 0 || width > DBL_MAX_W || height > DBL_MAX_H)
    {
        return false;
    }
    dbl_header* h = header();
    std::memcpy(dbl_pixels(g_map, g_seq + 1), rgba, static_cast<size_t>(width) * height * 4u);
    DBL_STORE32(&h->frame_w, width);
    DBL_STORE32(&h->frame_h, height);
    ++g_seq;
    DBL_STORE64(&h->frame_seq, g_seq);
    return true;
}

void setSinksForTest(const Sinks& sinks) { g_sinks = sinks; }

void injectTouchForTest(int32_t id, float u, float v, bool down, uint32_t panelW,
    uint32_t panelH)
{
    g_testGestures.feed(dbl_touch{id, u, v, down ? 1 : 0}, panelW, panelH);
}

}  // namespace dusk::bottom

#else  // not desktop Linux: the link does not exist

namespace dusk::bottom {
bool wanted() { return false; }
bool start(const Sinks&) { return false; }
void stop() {}
State state() { return State::Off; }
bool panelSize(uint32_t&, uint32_t&) { return false; }
bool pushFrame(const uint8_t*, uint32_t, uint32_t) { return false; }
void setSinksForTest(const Sinks&) {}
void injectTouchForTest(int32_t, float, float, bool, uint32_t, uint32_t) {}
}  // namespace dusk::bottom

#endif
