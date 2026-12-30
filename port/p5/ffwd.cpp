// port/p5/ffwd.cpp: the fast-forward key (contract in ffwd.h).
#include "ffwd.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../audio/audio.h"
#include "../debug/played_log.h"
#include "../options.h"
#include "../p6/net.h"
#include "../pacer.h"
#include "../status.h"

namespace ffcc::ffwd {
namespace {

struct KeyName {
    const char* name;
    SDL_Scancode code;
};
constexpr KeyName kKeys[] = {{"Tab", SDL_SCANCODE_TAB}, {"Backquote", SDL_SCANCODE_GRAVE}, {"F4", SDL_SCANCODE_F4},
                             {"F3", SDL_SCANCODE_F3}};
struct PadName {
    const char* name;
    SDL_GamepadButton button;
};
constexpr PadName kPads[] = {{"rightstick", SDL_GAMEPAD_BUTTON_RIGHT_STICK},
                             {"leftstick", SDL_GAMEPAD_BUTTON_LEFT_STICK},
                             {"back", SDL_GAMEPAD_BUTTON_BACK}};

SDL_Scancode g_key = SDL_SCANCODE_UNKNOWN;
SDL_GamepadButton g_pad = SDL_GAMEPAD_BUTTON_INVALID;
double g_speed = 0.0;          // 0: max
bool g_keyHeld = false;
bool g_held = false;           // the key or the button, as of the last update()
bool g_active = false;
bool g_refusedPress = false;   // this press was refused (counted once)
double g_periodNs = 1e9 / 60.0;
uint64_t g_lastPresentNs = 0;
uint64_t g_spanStartNs = 0;
long long g_row = -1;
long long g_spanRow = -1;
void (*g_plantRand)() = nullptr;
bool g_plant = false;

struct Script {
    long long down, up;
};
std::vector<Script> g_script;
size_t g_next = 0;
bool g_scriptDown = false;

struct Counters {
    long long presses, refused, frames, presents, skipped, wallMs, plantCalls, spans;
} g_c;
std::string g_spans;

const char* env(const char* n) {
    const char* v = std::getenv(n);
    return v && *v ? v : nullptr;
}

// every controller, whoever drives it (Aurora's PAD ports, the GBA seats' keys): its button held. A
// controller Aurora hasn't opened is opened here once (SDL counts the opens; never closed: a handful)
std::vector<std::pair<SDL_JoystickID, SDL_Gamepad*>> g_opened;
bool pad_held() {
    if (g_pad == SDL_GAMEPAD_BUTTON_INVALID || !SDL_WasInit(SDL_INIT_GAMEPAD)) return false;
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    bool held = false;
    for (int i = 0; ids && i < n && !held; ++i) {
        SDL_Gamepad* p = SDL_GetGamepadFromID(ids[i]);
        if (!p) {
            for (const auto& o : g_opened)
                if (o.first == ids[i]) p = o.second;
            if (!p && (p = SDL_OpenGamepad(ids[i]))) g_opened.emplace_back(ids[i], p);
        }
        if (p) held = SDL_GetGamepadButton(p, g_pad);
    }
    SDL_free(ids);
    return held;
}

void push_key(bool down) {
    if (!SDL_WasInit(SDL_INIT_EVENTS)) SDL_InitSubSystem(SDL_INIT_EVENTS);   // headless: as photo mode's script
    SDL_Event ev;
    std::memset(&ev, 0, sizeof ev);
    ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    ev.key.timestamp = SDL_GetTicksNS();
    ev.key.scancode = g_key;
    ev.key.down = down;
    if (!SDL_PushEvent(&ev)) ffcc::status::set("ff_error", SDL_GetError());
}

void start() {
    g_active = true;
    ++g_c.spans;
    g_spanRow = g_row + 1;   // pressed at the VI wait of row g_row: the next frame is the first run fast
    g_spanStartNs = SDL_GetTicksNS();
    g_lastPresentNs = g_spanStartNs;   // the first picture a refresh after the press
    ffcc::played::event("fast-forward on");
    ffcc::pacer::set_fast(true, g_speed);
    port_audio_set_muted(1);
}

void stop() {
    g_active = false;
    g_c.wallMs += static_cast<long long>((SDL_GetTicksNS() - g_spanStartNs) / 1000000);
    char s[48];
    std::snprintf(s, sizeof s, "%lld-%lld", g_spanRow, g_row + 1);   // [first row, first row not fast)
    g_spans += (g_spans.empty() ? "" : ",") + std::string(s);
    ffcc::played::event("fast-forward off");
    ffcc::pacer::set_fast(false, 0.0);
    port_audio_set_muted(0);
}

}  // namespace

void register_game(void (*plant_rand)()) { g_plantRand = plant_rand; }

void init(bool headless, float display_hz) {
    (void)headless;
    const std::string& k = ffcc::options::get("fast_forward");
    for (const auto& x : kKeys)
        if (k == x.name) g_key = x.code;
    const std::string& p = ffcc::options::get("fast_forward_pad");
    for (const auto& x : kPads)
        if (p == x.name) g_pad = x.button;
    const std::string& s = ffcc::options::get("fast_forward_speed");
    g_speed = s == "max" ? 0.0 : std::atof(s.c_str());
    if (g_key == SDL_SCANCODE_UNKNOWN && g_pad == SDL_GAMEPAD_BUTTON_INVALID) return;
    if (display_hz > 1.0f) g_periodNs = 1e9 / display_hz;
    ffcc::status::set("ff_key", k.c_str());
    ffcc::status::set("ff_pad", p.c_str());
    ffcc::status::set("ff_speed", s.c_str());
    if (const char* pl = env("FFCC_FF_PLANT"); pl && !std::strcmp(pl, "rng")) {
        g_plant = true;
        ffcc::status::set("ff_plant", pl);
    }
    if (const char* sc = env("FFCC_FF_SCRIPT")) {
        std::string all(sc);
        size_t at = 0;
        while (at <= all.size()) {
            size_t c = all.find(',', at);
            if (c == std::string::npos) c = all.size();
            const std::string e = all.substr(at, c - at);
            const size_t d = e.find('-');
            if (d != std::string::npos) g_script.push_back({std::atoll(e.substr(0, d).c_str()), std::atoll(e.substr(d + 1).c_str())});
            at = c + 1;
        }
    }
}

void on_event(const SDL_Event& ev) {
    if (g_key == SDL_SCANCODE_UNKNOWN) return;
    if ((ev.type == SDL_EVENT_KEY_DOWN || ev.type == SDL_EVENT_KEY_UP) && ev.key.scancode == g_key)
        g_keyHeld = ev.type == SDL_EVENT_KEY_DOWN;
    else if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST)
        g_keyHeld = false;   // a key let go in another window never reaches this one
}

void update() {
    if (g_key == SDL_SCANCODE_UNKNOWN && g_pad == SDL_GAMEPAD_BUTTON_INVALID) return;
    const bool held = g_keyHeld || pad_held();
    if (held && !g_held) {   // a press
        ++g_c.presses;
        g_refusedPress = ffcc::net::active();
        if (g_refusedPress) {
            ++g_c.refused;
            ffcc::status::set("ff_refused_online", g_c.refused);
            ffcc::played::event("the fast-forward key (does nothing online)");
        }
    }
    g_held = held;
    const bool want = held && !g_refusedPress;
    if (want && !g_active) start();
    else if (!want && g_active) stop();
}

void before_pump(long long row) {
    if (g_key == SDL_SCANCODE_UNKNOWN) return;
    while (g_next < g_script.size()) {
        const Script& s = g_script[g_next];
        if (!g_scriptDown && s.down <= row) {
            push_key(true);
            g_scriptDown = true;
        }
        if (g_scriptDown && s.up <= row) {
            push_key(false);
            g_scriptDown = false;
            ++g_next;
            continue;
        }
        break;
    }
}

void logic_frame(long long row) {
    g_row = row;
    if (!g_active) return;
    ++g_c.frames;
    if (g_plant && g_plantRand) {
        g_plantRand();
        ++g_c.plantCalls;
    }
}

bool active() { return g_active; }

bool skip_present() {
    if (!g_active) return false;
    const uint64_t now = SDL_GetTicksNS();
    // a present at most once a refresh (a hair early is allowed: the next field may be the last before it)
    if (static_cast<double>(now - g_lastPresentNs) < g_periodNs * 0.97) {
        ++g_c.skipped;
        return true;
    }
    return false;
}

void presented() {
    if (!g_active) return;
    // on a cadence at the display's rate (this present counted as due a refresh after the last one, so a VI
    // wait coming a little late doesn't lower the rate); early, or later than a refresh: from now
    const uint64_t now = SDL_GetTicksNS();
    const uint64_t due = g_lastPresentNs + static_cast<uint64_t>(g_periodNs);
    g_lastPresentNs = due <= now && now - due <= static_cast<uint64_t>(g_periodNs) ? due : now;
    ++g_c.presents;
}

void finish() {
    if (g_key == SDL_SCANCODE_UNKNOWN && g_pad == SDL_GAMEPAD_BUTTON_INVALID) return;
    if (g_active) stop();
    ffcc::status::set("ff_presses", g_c.presses);
    ffcc::status::set("ff_refused_online", g_c.refused);
    ffcc::status::set("ff_spans", g_spans.c_str());
    ffcc::status::set("ff_span_count", g_c.spans);
    ffcc::status::set("ff_frames", g_c.frames);
    ffcc::status::set("ff_presents", g_c.presents);
    ffcc::status::set("ff_skipped_presents", g_c.skipped);
    ffcc::status::set("ff_wall_ms", g_c.wallMs);
    if (g_plant) ffcc::status::set("ff_plant_calls", g_c.plantCalls);
}

}  // namespace ffcc::ffwd
