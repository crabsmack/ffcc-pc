// port/p5/screenshot.cpp: the screenshot key (contract in screenshot.h).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>   // CreateDirectoryA (the Linux build: port/compat/linux's)

#include "screenshot.h"

#include <SDL3/SDL.h>
#include <aurora/present_readback.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../debug/played_log.h"
#include "../options.h"
#include "../plat.h"
#include "../present_log.h"
#include "../status.h"

namespace ffcc::shot {
namespace {

SDL_Scancode g_key = SDL_SCANCODE_UNKNOWN;   // off
std::string g_dir;
bool g_pending = false;    // pressed, the readback not yet armed (one in flight elsewhere)
bool g_armed = false;      // armed: the next present is read back
bool g_shared = false;     // armed through the present log's stream (it holds the readback; present_log.h)
long long g_sharedCount = 0;
unsigned long long g_seq = 0;   // the present it was armed for (present_log's sequence)
long long g_presses = 0, g_written = 0, g_requests = 0;
std::vector<long long> g_test_rows;   // FFCC_SCREENSHOT_PRESS
size_t g_test_next = 0;
std::vector<uint8_t> g_rgba;

struct KeyName {
    const char* name;
    SDL_Scancode code;
};
constexpr KeyName kKeys[] = {
    {"F12", SDL_SCANCODE_F12}, {"F11", SDL_SCANCODE_F11}, {"F10", SDL_SCANCODE_F10},
    {"F9", SDL_SCANCODE_F9},   {"PrintScreen", SDL_SCANCODE_PRINTSCREEN},
};

void arm() {
    if (g_armed) return;   // one picture at a time: a press while one is in flight is that one
    if (aurora_present_readback_request()) {
        g_armed = true;
        g_pending = false;
        g_seq = ffcc::presents::seq();
    } else if (ffcc::presents::covers(ffcc::presents::seq())) {
        // the present log streams the next present (FFCC_PRESENT_LOG): its readback is the picture
        g_seq = ffcc::presents::seq();
        ffcc::presents::want(g_seq);
        g_armed = true;
        g_shared = true;
        g_pending = false;
        ffcc::status::set("screenshot_shared", ++g_sharedCount);
    } else {
        g_pending = true;   // another readback (a test's) is armed: retried after the next present
    }
}

bool being_written(const std::string& path);   // below: a picture whose file may not exist yet

std::string file_name() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char stamp[32];
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    // a number after the time keeps two pictures in one second apart, and never overwrites a file
    for (int n = 0; n < 1000; ++n) {
        char name[64];
        std::snprintf(name, sizeof name, "ffcc-%s-%03d.png", stamp, n);
        const std::string path = g_dir + FFCC_SEP + name;
        if (being_written(path)) continue;
        if (FILE* f = std::fopen(path.c_str(), "rb")) {
            std::fclose(f);
            continue;
        }
        return path;
    }
    return g_dir + FFCC_SEP + "ffcc-" + stamp + "-overflow.png";
}

// The PNG's compression and its write take far longer than a frame at 4K, so each picture has its own thread
// (the game would stand still for every screenshot). The status and the counts stay here:
// collect() takes the finished ones, on the thread that presents
struct Job {
    std::string path, error;
    uint32_t w = 0, h = 0;
    unsigned long long seq = 0;
    std::vector<uint8_t> rgba;
    std::atomic<bool> done{false};
    std::thread thread;
};
std::vector<std::unique_ptr<Job>> g_jobs;
long long g_taken = 0;   // pictures copied; their files follow

bool being_written(const std::string& path) {
    for (const auto& j : g_jobs)
        if (j->path == path) return true;
    return false;
}

void save(Job& j) {
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    // the readback's RGBA8 rows (top first) as an RGB PNG: the present's alpha is the window's, not a picture's
    const size_t n = size_t(j.w) * j.h;
    for (size_t i = 0; i < n; ++i) std::memmove(&j.rgba[i * 3], &j.rgba[i * 4], 3);
    SDL_Surface* s = SDL_CreateSurfaceFrom(int(j.w), int(j.h), SDL_PIXELFORMAT_RGB24, j.rgba.data(), int(j.w * 3));
    if (!s || !SDL_SavePNG(s, j.path.c_str())) j.error = SDL_GetError();
    if (s) SDL_DestroySurface(s);
    j.done.store(true, std::memory_order_release);
}

void collect(bool wait) {
    for (size_t i = 0; i < g_jobs.size();) {
        Job& j = *g_jobs[i];
        if (!wait && !j.done.load(std::memory_order_acquire)) {
            ++i;
            continue;
        }
        j.thread.join();
        if (!j.error.empty()) {
            ffcc::status::set("screenshot_error", j.error.c_str());
        } else {
            ++g_written;
            ffcc::status::set("screenshots_written", g_written);
            const size_t slash = j.path.find_last_of("\\/");
            char item[160];
            std::snprintf(item, sizeof item, "%llu:%ux%u:%s", j.seq, j.w, j.h,
                          j.path.c_str() + (slash == std::string::npos ? 0 : slash + 1));
            ffcc::status::push("screenshot_items", item);
            std::printf("[port] screenshot %s (%ux%u)\n", j.path.c_str(), j.w, j.h);
            std::fflush(stdout);
        }
        g_jobs.erase(g_jobs.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

void write(uint32_t w, uint32_t h) {
    CreateDirectoryA(g_dir.c_str(), nullptr);
    if (g_jobs.size() >= 4) collect(true);   // a key held down: at most four 4K pictures in memory
    auto j = std::make_unique<Job>();
    j->path = file_name();
    j->w = w;
    j->h = h;
    j->seq = g_seq;
    j->rgba = std::move(g_rgba);
    g_rgba.clear();
    Job* p = j.get();
    ++g_taken;
    g_jobs.push_back(std::move(j));
    p->thread = std::thread([p] { save(*p); });
}

}  // namespace

void init(const std::string& user) {
    const std::string& v = ffcc::options::get("screenshot_key");
    for (const auto& k : kKeys)
        if (v == k.name) g_key = k.code;
    g_dir = user + FFCC_SEP "screenshots";   // also photo mode's capture (request) with the key off
    if (g_key == SDL_SCANCODE_UNKNOWN) return;
    ffcc::status::set("screenshot_key", v.c_str());
    if (const char* p = std::getenv("FFCC_SCREENSHOT_PRESS"); p && *p) {
        for (const char* q = p; q && *q;) {
            char* e = nullptr;
            const long long r = std::strtoll(q, &e, 10);
            if (e == q) break;
            g_test_rows.push_back(r);
            q = *e == ',' ? e + 1 : nullptr;
        }
    }
}

void on_event(const SDL_Event& ev) {
    if (g_key == SDL_SCANCODE_UNKNOWN || ev.type != SDL_EVENT_KEY_DOWN || ev.key.repeat || ev.key.scancode != g_key)
        return;
    ++g_presses;
    ffcc::status::set("screenshot_presses", g_presses);
    ffcc::played::event("the screenshot key");
    arm();
}

void request() {
    ++g_requests;
    ffcc::status::set("screenshot_requests", g_requests);
    arm();
}

bool busy() { return g_armed || g_pending; }

bool is_key(int scancode) { return g_key != SDL_SCANCODE_UNKNOWN && scancode == g_key; }

long long taken() { return g_taken; }

void before_pump(long long row) {
    while (g_test_next < g_test_rows.size() && g_test_rows[g_test_next] <= row) {
        ++g_test_next;
        // headless runs have no SDL event queue until something starts one (Aurora polls it once it is
        // up, as a window's): the test's presses then travel the window's path
        if (!SDL_WasInit(SDL_INIT_EVENTS)) {
            const bool ok = SDL_InitSubSystem(SDL_INIT_EVENTS);
            ffcc::status::set("screenshot_test_events_init", ok ? 1LL : 0LL);
        }
        for (const bool down : {true, false}) {
            SDL_Event e;
            std::memset(&e, 0, sizeof e);
            e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            e.key.timestamp = SDL_GetTicksNS();
            e.key.scancode = g_key;
            e.key.down = down;
            if (!SDL_PushEvent(&e)) ffcc::status::set("screenshot_error", SDL_GetError());
        }
    }
}

void after_present() {
    if (!g_jobs.empty()) collect(false);
    if (!g_armed && !g_pending) return;   // nothing asked (the key off and no photo-mode request: always)
    if (g_armed && g_shared) {
        uint32_t w = 0, h = 0;
        const int r = ffcc::presents::take(g_rgba, w, h);
        if (r != 0) {
            g_armed = false;
            g_shared = false;
            if (r == 1)
                write(w, h);
            else
                ffcc::status::set("screenshot_error", "the present log's readback failed");
        }
    } else if (g_armed) {
        uint32_t w = 0, h = 0;
        int r = aurora_present_readback_get(nullptr, 0, &w, &h);
        if (r == 2) {
            g_rgba.resize(size_t(w) * h * 4);
            r = aurora_present_readback_get(g_rgba.data(), g_rgba.size(), &w, &h);
        }
        if (r == 1) {
            g_armed = false;
            write(w, h);
        } else if (r < 0) {
            g_armed = false;
            ffcc::status::set("screenshot_error", "the present readback failed");
        }
    }
    if (g_pending && !g_armed) arm();
}

void finish(void (*present)()) {
    for (int i = 0; i < 16 && (g_armed || g_pending); ++i) present();   // present_once collects (after_present)
    collect(true);   // the pictures still being written
}

}  // namespace ffcc::shot
