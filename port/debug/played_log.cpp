// port/debug/played_log.cpp: what a played run's log says about the machine and the run (played_log.h).
//
// Everything runs on the game's thread but crash_note(), which only prints. Its buffers are static: the game's
// threads are fibers with the console's small stacks.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#ifdef _WIN32
#include <io.h>
#else
#include <sys/utsname.h>
#include <unistd.h>
#endif

#include "played_log.h"

#include <SDL3/SDL.h>
#include <aurora/aurora.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

#include "achievements/ra_view.h"
#include "audio/audio.h"
#include "debug.h"
#include "online/room.h"
#include "options.h"
#include "p5/frame_rate.h"
#include "p6/net.h"
#include "p6/sim.h"
#include "pacer.h"

#ifdef _WIN32
#pragma comment(lib, "advapi32")
#endif

namespace ffcc::played {
namespace {

constexpr double kFieldUs = 1e6 * 1001.0 / 60000.0;
constexpr long long kStallUs = 250000;          // a frame whose work took this long gets an event line
constexpr unsigned long long kEventLines = 500;   // then every 100th
constexpr long long kSettleUs = 500000;         // a window being resized: one line once it has settled

struct Hist {   // ms in 0.1 ms bins to 100 ms; the maximum exact
    uint32_t bins[1001];
    unsigned long long n;
    double max;
    void add(double ms) {
        ++bins[ms <= 0 ? 0 : ms >= 100.0 ? 1000 : static_cast<int>(ms * 10.0)];
        ++n;
        max = std::max(max, ms);
    }
    double pct(double q) const {   // the bin's upper edge
        const auto want = static_cast<unsigned long long>(q * static_cast<double>(n));
        unsigned long long seen = 0;
        for (int i = 0; i < 1000; ++i)
            if ((seen += bins[i]) > want) return std::min((i + 1) * 0.1, max);
        return max;
    }
};

struct Stats {   // plain data: reset by assignment
    long long frames, late, missed, stalls, fields;
    long long run_us, held_us, peers_us, fast_us;   // the game's time; photo mode; the other players; fast-forward
    long long worst_us, worst_row;
    long long shown0, shown_late0, skipped0;   // the high frame rate's and the sound's counters when this began
    port_audio_out_stats sound0;
    Hist game, draw, window, over;
};

bool s_on = false;
char s_adapter[400] = "unknown";
long long s_t0 = 0, s_period_us = 300000000, s_win_t0 = 0;
long long s_row = -1;
Stats s_total, s_win;
// the current logic frame
long long s_last = -1;
pacer::Counts s_pace0;
long long s_part[kParts];
long long s_inner = 0;         // the time of the parts inside the current one
int s_after_hold = 0;   // frames left whose missed fields are photo mode's
const char* s_hold_what = "";
long long s_held = 0, s_hold_t0 = -1, s_hold_part[kParts];
long long s_peers = 0, s_alive = -1;
unsigned long long s_events = 0;
long long s_resized = -1;
uint32_t s_map = 0, s_variant = 0;
bool s_have_map = false, s_sound_said = false;
SDL_PowerState s_power = SDL_POWERSTATE_UNKNOWN;
struct Input {
    char text[112];
};
constexpr uint32_t kInputs = 32;
Input s_inputs[kInputs];
std::atomic<uint32_t> s_input_count{0};

double seconds() { return static_cast<double>(pacer::now_us() - s_t0) / 1e6; }
long long waits() { return pacer::counts().wait_us; }

void clean(char* s) {   // one printable line
    for (; *s; ++s)
        if (static_cast<unsigned char>(*s) < 0x20 || static_cast<unsigned char>(*s) > 0x7E) *s = ' ';
}

// --- the machine ------------------------------------------------------------------------------------------------
}  // namespace
std::string os_name() {
    char b[160] = "Windows";
#ifdef _WIN32
    const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    using GetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
    using WineVersion = const char*(__cdecl*)();
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof v;
    if (auto f = reinterpret_cast<GetVersion>(reinterpret_cast<void*>(GetProcAddress(nt, "RtlGetVersion"))); f && !f(&v))
        std::snprintf(b, sizeof b, "Windows %lu.%lu.%lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    if (auto f = reinterpret_cast<WineVersion>(reinterpret_cast<void*>(GetProcAddress(nt, "wine_get_version"))))
        return std::string(b) + " (Wine " + f() + ")";
#else
    std::string name = "Linux";
    if (FILE* f = std::fopen("/etc/os-release", "r")) {   // io: a few hundred bytes
        char line[256];
        while (std::fgets(line, sizeof line, f))
            if (!std::strncmp(line, "PRETTY_NAME=", 12)) {
                name = line + 12;
                name.erase(std::remove_if(name.begin(), name.end(), [](char c) { return c == '"' || c == '\n'; }), name.end());
            }
        std::fclose(f);
    }
    utsname u{};   // never its nodename: the computer's name
    uname(&u);
    std::snprintf(b, sizeof b, "%s, %s %s %s", name.c_str(), u.sysname, u.release, u.machine);
#endif
    return b;
}
namespace {

std::string cpu_name() {
    char b[256] = "";
#ifdef _WIN32
    DWORD n = sizeof b;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
                     RRF_RT_REG_SZ, nullptr, b, &n) != ERROR_SUCCESS)
        b[0] = 0;
#else
    if (FILE* f = std::fopen("/proc/cpuinfo", "r")) {   // io: the first processor's lines only
        char line[256];
        while (!b[0] && std::fgets(line, sizeof line, f))
            if (const char* c = std::strncmp(line, "model name", 10) ? nullptr : std::strchr(line, ':'))
                std::snprintf(b, sizeof b, "%s", c + 1);
        std::fclose(f);
    }
#endif
    clean(b);
    std::string s = b;
    s.erase(0, s.find_first_not_of(' '));
    s.erase(s.find_last_not_of(' ') + 1);
    return s.empty() ? "unknown CPU" : s;
}

long long free_mb() {
#ifdef _WIN32
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? static_cast<long long>(m.ullAvailPhys >> 20) : -1;
#else
    return static_cast<long long>(debug::host_memory().avail_mb);
#endif
}

const char* power(SDL_PowerState* state) {
    static char b[48];
    int pct = -1;
    *state = SDL_GetPowerInfo(nullptr, &pct);
    switch (*state) {
    case SDL_POWERSTATE_ON_BATTERY: std::snprintf(b, sizeof b, "on battery (%d%%)", pct); return b;
    case SDL_POWERSTATE_CHARGING:
    case SDL_POWERSTATE_CHARGED: std::snprintf(b, sizeof b, "plugged in (battery %d%%)", pct); return b;
    case SDL_POWERSTATE_NO_BATTERY: return "plugged in";
    default: return "unknown";
    }
}

std::string displays(SDL_DisplayID window_on, int* index) {
    std::string s;
    int n = 0;
    SDL_DisplayID* ids = SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetDisplays(&n) : nullptr;
    for (int i = 0; ids && i < n; ++i) {
        if (index && ids[i] == window_on) *index = i + 1;
        const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(ids[i]);
        if (!m) continue;
        char b[96];
        std::snprintf(b, sizeof b, "%s%d: %dx%d at %.2f Hz, scale %.0f%%", s.empty() ? "" : "; ", i + 1, m->w, m->h,
                      m->refresh_rate, SDL_GetDisplayContentScale(ids[i]) * 100.0f);
        s += b;
    }
    SDL_free(ids);
    return s.empty() ? "none" : s;
}

std::string window_now() {
    SDL_Window* w = aurora_get_window();
    if (!w) return "none (headless)";
    int ww = 0, wh = 0, index = 0;
    SDL_GetWindowSizeInPixels(w, &ww, &wh);
    const SDL_WindowFlags f = SDL_GetWindowFlags(w);
    const AuroraWindowSize ws = aurora_get_window_size();
    displays(SDL_GetDisplayForWindow(w), &index);
    char b[160];
    std::snprintf(b, sizeof b, "%s %dx%d on display %d, drawn at %ux%u",
                  f & SDL_WINDOW_MINIMIZED ? "minimized" : f & SDL_WINDOW_FULLSCREEN ? "fullscreen"
                  : f & SDL_WINDOW_MAXIMIZED ? "maximized" : "windowed",
                  ww, wh, index, ws.fb_width, ws.fb_height);
    return b;
}

std::string options_on() {
    std::string s;
    for (const options::Info& o : options::registry()) {
        const std::string& v = options::get(o.name.c_str());
        if (o.values.empty() || v == o.values[0]) continue;
        const bool listed = std::find(o.values.begin(), o.values.end(), v) != o.values.end();
        s += (s.empty() ? "" : " ") + o.name + "=" + (listed ? v : "(a folder)");
    }
    return s.empty() ? "all off" : s;
}

// --- the summary ------------------------------------------------------------------------------------------------
void begin(Stats& s) {
    s = Stats{};
    const fr::Shown p = fr::shown();
    s.shown0 = p.presents;
    s.shown_late0 = p.late;
    s.skipped0 = p.skipped;
    s.sound0 = port_audio_out_stats_get();
}

void summary(const char* what, const Stats& s) {
    static char b[1200];
    size_t n = 0;
    const auto put = [&](const char* fmt, auto... a) {
        if (n < sizeof b) n += static_cast<size_t>(std::max(0, std::snprintf(b + n, sizeof b - n, fmt, a...)));
    };
    put("[diag] %s, frame %lld, map %u/%u: speed %.1f%%, late frames %lld of %lld (missed fields %lld), stalls %lld", what,
        s_row, s_map, s_variant, s.run_us > 0 ? 100.0 * static_cast<double>(s.fields) * kFieldUs / static_cast<double>(s.run_us) : 0.0,
        s.late, s.frames, s.missed, s.stalls);
    if (s.worst_us) put(", worst %.0f ms (frame %lld)", static_cast<double>(s.worst_us) / 1000.0, s.worst_row);
    put("; ms per frame p50/p99/max: game %.1f/%.1f/%.1f, drawing %.1f/%.1f/%.1f, window %.1f/%.1f/%.1f", s.game.pct(0.5),
        s.game.pct(0.99), s.game.max, s.draw.pct(0.5), s.draw.pct(0.99), s.draw.max, s.window.pct(0.5), s.window.pct(0.99),
        s.window.max);
    put("; waits woke late p99 %.1f, max %.1f ms", s.over.pct(0.99), s.over.max);
    if (fr::on()) {
        const fr::Shown p = fr::shown();
        put("; pictures %lld, shown late %lld, left out %lld", p.presents - s.shown0, p.late - s.shown_late0, p.skipped - s.skipped0);
    }
    if (s.peers_us) put("; waited %.1f s for the other players", static_cast<double>(s.peers_us) / 1e6);
    if (s.held_us) put("; photo mode %.1f s", static_cast<double>(s.held_us) / 1e6);
    if (s.fast_us) put("; fast-forward %.1f s", static_cast<double>(s.fast_us) / 1e6);
    const port_audio_out_stats a = port_audio_out_stats_get();
    if (a.open)
        put("; sound ran dry %llu times, dropped %llu ms", static_cast<unsigned long long>(a.dry - s.sound0.dry),
            static_cast<unsigned long long>((a.dropped - s.sound0.dropped) * 1000 / 32028));
    else put("; no sound device");
    SDL_PowerState ps;
    const char* pw = power(&ps);
    put("; %lld MB free; power %s", free_mb(), pw);
    std::fprintf(stderr, "%s\n", b);
    std::fflush(stderr);
    if (ps != s_power) {
        s_power = ps;
        event("power: %s", pw);
    }
}

void on_alive() {   // the online session's wait polls it, and so does each tick run: only what a poll follows is a wait
    if (!s_on) return;
    const long long t = pacer::now_us();
    if (s_alive >= 0) s_peers += t - s_alive;
    s_alive = t;
}

}  // namespace

void adapter(const char* message) {   // "Graphics adapter information\n  API: ...\n  Device: ...\n  Driver: ..."
    const char* p = std::strchr(message, '\n');
    size_t n = 0;
    for (p = p ? p + 1 : message; *p && n + 3 < sizeof s_adapter; ++p) {
        if (*p == '\n') s_adapter[n++] = ',';
        else if (*p != ' ' || (n && s_adapter[n - 1] != ' ')) s_adapter[n++] = *p;
    }
    s_adapter[n] = 0;
    clean(s_adapter);
}

bool on() { return s_on; }

void start(bool played) {
    const char* e = std::getenv("FFCC_PLAYED_LOG");
    if (e && *e ? !std::strcmp(e, "0") : !played) return;
    if (const char* p = std::getenv("FFCC_PLAYED_LOG_PERIOD_S"); p && std::atoll(p) > 0) s_period_us = std::atoll(p) * 1000000;
    s_t0 = s_win_t0 = pacer::now_us();
    char started[32] = "";
    const std::time_t tt = std::time(nullptr);
    if (const std::tm* g = std::gmtime(&tt)) std::strftime(started, sizeof started, "%Y-%m-%d %H:%M:%S", g);
    const std::string build = room_package_commit();
    std::fprintf(stderr, "[diag] build %s; started %s UTC\n", build.empty() ? "development" : build.c_str(), started);
    std::fprintf(stderr, "[diag] system %s; %s, %d threads; %d MB memory, %lld MB free; power %s\n", os_name().c_str(),
                 cpu_name().c_str(), SDL_GetNumLogicalCPUCores(), SDL_GetSystemRAM(), free_mb(), power(&s_power));
    std::fprintf(stderr, "[diag] graphics %s\n", s_adapter);
    std::fprintf(stderr, "[diag] displays %s; window %s\n", displays(0, nullptr).c_str(), window_now().c_str());
    std::fprintf(stderr, "[diag] options %s\n", options_on().c_str());
    std::fflush(stderr);
    begin(s_total);
    begin(s_win);
    debug::set_alive_hook(&on_alive);
    s_on = true;
}

void event(const char* fmt, ...) {
    if (!s_on) return;
    if (++s_events > kEventLines && s_events % 100) return;
    static char b[400];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[event] %.1f s, frame %lld: %s%s\n", seconds(), s_row, b,
                 s_events == kEventLines ? " (from here on every 100th event)" : "");
    std::fflush(stderr);
}

void input(const char* fmt, ...) {
    if (!s_on) return;
    char b[80];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    clean(b);
    Input& i = s_inputs[s_input_count.fetch_add(1) % kInputs];
    std::snprintf(i.text, sizeof i.text, "%.2f s, frame %lld: %s", seconds(), s_row, b);
}

static void inputs(const SDL_Event& ev) {
    const auto place = [](SDL_WindowID id, float x, float y) {   // a finger's is 0-1
        int w = 0, h = 0;
        if (SDL_Window* win = SDL_GetWindowFromID(id)) SDL_GetWindowSize(win, &w, &h);
        return SDL_Point{static_cast<int>(x * static_cast<float>(w)), static_cast<int>(y * static_cast<float>(h))};
    };
    switch (ev.type) {
    case SDL_EVENT_WINDOW_FOCUS_LOST: input("the focus lost"); break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED: input("the focus back"); break;
    case SDL_EVENT_GAMEPAD_ADDED: input("a controller in"); break;
    case SDL_EVENT_GAMEPAD_REMOVED: input("a controller out"); break;
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED: {
        const SDL_Point p = place(ev.tfinger.windowID, ev.tfinger.x, ev.tfinger.y);
        input("finger %s at %d,%d", ev.type == SDL_EVENT_FINGER_DOWN ? "down" : ev.type == SDL_EVENT_FINGER_UP ? "up" : "taken away", p.x, p.y);
        break;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (ev.button.which != SDL_TOUCH_MOUSEID)
            input("mouse button %d %s at %.0f,%.0f", ev.button.button, ev.button.down ? "down" : "up", static_cast<double>(ev.button.x), static_cast<double>(ev.button.y));
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const char* name = SDL_GetGamepadStringForButton(static_cast<SDL_GamepadButton>(ev.gbutton.button));
        input("button %s %s", name ? name : "?", ev.gbutton.down ? "down" : "up");
        break;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        static bool s_far[SDL_GAMEPAD_AXIS_COUNT];
        const int a = ev.gaxis.axis, v = ev.gaxis.value;
        if (a >= SDL_GAMEPAD_AXIS_COUNT) break;
        const bool out = std::abs(v) > (s_far[a] ? 8000 : 16000);
        if (out == s_far[a]) break;
        s_far[a] = out;
        const char* name = SDL_GetGamepadStringForAxis(static_cast<SDL_GamepadAxis>(a));
        input("%s %s", name ? name : "?", !out ? "back" : v > 0 ? "far +" : "far -");
        break;
    }
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        if (ev.key.repeat || SDL_TextInputActive(SDL_GetWindowFromID(ev.key.windowID))) break;   // a name, a password, a code
        input("key %s %s", SDL_GetScancodeName(ev.key.scancode), ev.key.down ? "down" : "up");
        break;
    default: break;
    }
}

void sdl_event(const SDL_Event& ev) {
    if (!s_on) return;
    inputs(ev);
    switch (ev.type) {
    case SDL_EVENT_WINDOW_FOCUS_LOST: event("the window lost focus"); break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED: event("the window has focus"); break;
    case SDL_EVENT_WINDOW_MINIMIZED: event("the window was minimized"); break;
    case SDL_EVENT_WINDOW_MAXIMIZED:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
    case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: s_resized = pacer::now_us(); break;   // logic_frame says it, once settled
    case SDL_EVENT_DISPLAY_ADDED:
    case SDL_EVENT_DISPLAY_REMOVED:
    case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED: event("displays now %s", displays(0, nullptr).c_str()); break;
    case SDL_EVENT_AUDIO_DEVICE_ADDED:   // every device is "added" when the sound opens
        if (!ev.adevice.recording && s_sound_said) event("a sound output was plugged in");
        break;
    case SDL_EVENT_AUDIO_DEVICE_REMOVED:
        if (!ev.adevice.recording) event("a sound output was removed");
        break;
    case SDL_EVENT_GAMEPAD_ADDED: {
        const char* type = SDL_GetGamepadStringForType(SDL_GetGamepadTypeForID(ev.gdevice.which));
        event("a controller was plugged in (%s)", type ? type : "unknown");
        break;
    }
    case SDL_EVENT_GAMEPAD_REMOVED: event("a controller was removed"); break;
    default: break;
    }
}

void logic_frame(long long row) {
    if (!s_on || sim::quiet()) return;
    s_row = row;
    const long long t = pacer::now_us();
    const pacer::Counts c = pacer::counts();
    if (s_last >= 0) {
        const long long wall = t - s_last, held = std::min(s_held, wall);
        const long long wait = c.wait_us - s_pace0.wait_us, fields = c.fields - s_pace0.fields;
        // the fields photo mode passed are missed at the next retrace: this frame's or the one after's
        const long long missed = s_after_hold > 0 ? 0 : c.missed - s_pace0.missed;
        if (s_after_hold > 0) --s_after_hold;
        const long long draw = s_part[kDraw], window = s_part[kWindow];
        const long long peers = std::min(s_peers, std::max(0ll, wall - held - wait - draw - window));
        const long long busy = std::max(0ll, wall - held - wait - peers), game = std::max(0ll, busy - draw - window);
        const bool fast = c.ff_fields != s_pace0.ff_fields;
        for (Stats* s : {&s_total, &s_win}) {
            s->held_us += held;
            s->peers_us += peers;
            if (fast) {   // the key held: neither the speed nor the frame's time is the game's own
                s->fast_us += wall - held;
                continue;
            }
            ++s->frames;
            s->fields += fields;
            s->run_us += wall - held - peers;
            s->missed += missed;
            s->late += missed > 0;
            s->stalls += busy >= kStallUs;
            if (busy > s->worst_us) s->worst_us = busy, s->worst_row = row - 1;
            s->game.add(static_cast<double>(game) / 1000.0);
            s->draw.add(static_cast<double>(draw) / 1000.0);
            s->window.add(static_cast<double>(window) / 1000.0);
        }
        if (busy >= kStallUs && !fast)
            event("the last frame took %lld ms (game %lld, drawing %lld, window %lld)", busy / 1000, game / 1000, draw / 1000,
                  window / 1000);
    }
    s_last = t;
    s_pace0 = c;
    s_held = s_peers = 0;
    s_part[kDraw] = s_part[kWindow] = 0;

    uint32_t map = 0, variant = 0;
    port_ra_view_map(&map, &variant);
    if (!s_have_map || map != s_map || variant != s_variant) {
        s_have_map = true;
        s_map = map;
        s_variant = variant;
        event("map %u/%u", map, variant);
    }
    if (!s_sound_said && t - s_t0 > 3000000) {   // the game opens the sound itself, a little after the start
        s_sound_said = true;
        int n = 0;
        if (SDL_WasInit(SDL_INIT_AUDIO)) SDL_free(SDL_GetAudioPlaybackDevices(&n));
        const char* driver = SDL_GetCurrentAudioDriver();
        std::fprintf(stderr, "[diag] sound driver %s, %d outputs, %s\n", driver ? driver : "none", n,
                     port_audio_out_stats_get().open ? "open" : "none open");
    }
    if (s_resized >= 0 && t - s_resized > kSettleUs) {
        s_resized = -1;
        event("the window is now %s", window_now().c_str());
    }
    if (t - s_win_t0 >= s_period_us) {
        char what[64];
        std::snprintf(what, sizeof what, "at %.0f s, last %.0f s", seconds(), static_cast<double>(t - s_win_t0) / 1e6);
        summary(what, s_win);
        begin(s_win);
        s_win_t0 = t;
    }
}

void stepped() { s_alive = -1; }

void waited_late(long long us) {
    if (!s_on) return;
    s_total.over.add(static_cast<double>(us) / 1000.0);
    s_win.over.add(static_cast<double>(us) / 1000.0);
}

void hold_begin(const char* what) {
    s_hold_what = what;
    s_hold_t0 = pacer::now_us();
    std::memcpy(s_hold_part, s_part, sizeof s_part);
    if (what) event("%s", what);
}

void hold_end() {
    if (s_hold_t0 < 0) return;
    const long long us = pacer::now_us() - s_hold_t0;
    s_hold_t0 = -1;
    s_held += us;
    s_after_hold = 2;
    std::memcpy(s_part, s_hold_part, sizeof s_part);
    if (s_hold_what) event("%s left after %.1f s", s_hold_what, static_cast<double>(us) / 1e6);
}

void crash_note() {
    if (!s_on) return;
    static char b[kInputs * (sizeof(Input) + 16) + 240];
    int n = std::snprintf(b, 240, "[crash] played %.1f s, frame %lld, map %u/%u, late frames %lld, stalls %lld, events %llu\n",
                                seconds(), s_row, s_map, s_variant, s_total.late, s_total.stalls, s_events);
    const uint32_t count = s_input_count.load();
    for (uint32_t i = count > kInputs ? count - kInputs : 0; i < count; ++i)
        n += std::snprintf(b + n, sizeof b - static_cast<size_t>(n), "[crash] input %.111s\n", s_inputs[i % kInputs].text);
#ifdef _WIN32   // never through stderr's lock: the thread that crashed may hold it
    _write(2, b, static_cast<unsigned>(n));
#else
    if (write(2, b, static_cast<size_t>(n)) < 0) return;
#endif
}

void finish(const char* reason) {
    if (!s_on) return;
    char what[96];
    std::snprintf(what, sizeof what, "end (%s) after %.0f s", reason, seconds());
    summary(what, s_total);
    s_on = false;
}

Timed::Timed(Part part) : part_(part) {
    if (!s_on) return;
    t0_ = pacer::now_us() - waits();
    inner0_ = s_inner;
    s_inner = 0;
}

Timed::~Timed() {
    if (t0_ < 0) return;
    const long long us = pacer::now_us() - waits() - t0_;
    s_part[part_] += us - s_inner;
    s_inner = inner0_ + us;
}

}  // namespace ffcc::played
