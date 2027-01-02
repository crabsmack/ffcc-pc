// See gba_pads.h.
#include "gba_pads.h"
#include "../options.h"

#include <SDL3/SDL.h>
#include <aurora/pad.hpp>
#include <dolphin/pad.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "../compat/linux/android_app.h"
#include "../gba/core.h"
#include "../p5/options_menu.h"
#include "../p7/mog.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "cmd_request.h"
#include "pad_defaults.h"

namespace ffcc::gbapads {
namespace {

// GBA KEYINPUT bits (1 = pressed), port/sdk/gba.cpp's convention and run.py's DTM_TO_GBA
enum : uint16_t {
    kA = 0x001, kB = 0x002, kSelect = 0x004, kStart = 0x008, kRight = 0x010, kLeft = 0x020, kUp = 0x040,
    kDown = 0x080, kR = 0x100, kL = 0x200,
};

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

bool g_live = false;
bool g_single = false;     // live single player: port 1 is a GameCube pad (controller and keyboard)
unsigned g_mask = 0;       // SI channels holding a GBA
unsigned g_upper = 0;      // GBA ports 5-8 (bit k = channel 4 + k; max_players 8)
int g_drop = -1;           // the planted control's channel
bool g_sent[8];
uint16_t g_last[8];
// the enhanced layout: X (the right stick up) is Mog's alone, never a second B. The options menu changes it while playing
// (set_layout): named g_present_* to stay out of the snapshots
bool g_present_enhanced = false;

// The option gba_menu_close=map (the players' default): the GBA is always on its map when Select gives it the keys, and its menu
// is a B away. That B is pressed here, once the GBA has the keys, so that Select opens the menu. Only a key: a session's other
// PCs get it as the player's own. Not on another screen (letters, a shop). Named g_present_* to stay out of the snapshots (state.cpp)
bool g_opens_menu = false;
int g_seat = -1;                 // online: the GBA this PC's first controller plays
bool g_present_select[8];        // Select was held
int g_present_open[8];           // > 0: fields left to wait for the GBA to have the keys; < 0: fields left to hold B
constexpr int kOpenWait = 90, kOpenHold = 4;

// The option party_start=hold (the players' default): at the title's character screen one Start begins the game for everyone as
// soon as one player has chosen, and a friend still looking is left without a character. While somebody hasn't chosen, a Start
// counts once it has been held for a second. Only a key, as the above. The screen says who it waits for (wm_menu.cpp
// DrawCMakeMenu asks for the line, and that tells this that the screen is up). Named g_present_* to stay out of the snapshots
bool g_present_holds = false;
int g_present_waits = 0;         // > 0: fields for which the last answer still holds
int g_present_start[8];          // > 0: fields a Start has been held back; -1: this press goes through
char g_present_waits_line[96];
constexpr int kStartHold = 60, kWaitsFresh = 30;

uint16_t hold_start(int c, uint16_t keys) {
    int& held = g_present_start[c];
    if (!(keys & kStart)) held = 0;
    else if (held == 0) held = g_present_waits > 0 ? 1 : -1;
    else if (held > 0 && g_present_waits > 0 && ++held > kStartHold) held = -1;
    return held > 0 ? uint16_t(keys & ~kStart) : keys;
}

uint16_t open_menu(int c, uint16_t keys) {
    if (!g_opens_menu) return keys;
    const int chan = g_seat >= 0 ? g_seat : c;
    const bool select = keys & kSelect, pressed = select && !g_present_select[c];
    int& open = g_present_open[c];
    g_present_select[c] = select;
    if (!gba::runs_client(chan)) {
        open = 0;
        return keys;
    }
    if (pressed || open > 0) {
        const auto at = [&](uint32_t a) { return gba::to_native(chan, a); };
        const bool has_keys = gba::read8(chan, at(0x03002ACC)) != 0;   // gMenuHasInput
        if (pressed) open = has_keys ? 0 : kOpenWait;                  // had them: this Select closes the menu
        else if (!has_keys) --open;
        else open = gba::read32(chan, at(0x03003094)) == 0 && gba::read32(chan, at(0x03003090)) == 0 ? -kOpenHold : 0;   // gMode the field, gScreen the map
    }
    if (open < 0) {
        ++open;
        keys |= kB;
    }
    return keys;
}

// ---- the test driver (FFCC_TEST_PADS) ----------------------------------------------------------
struct Action {
    long long row;
    enum Kind { Attach, Detach, Button, Axis, Key, GbaKeys } kind;
    int pad;     // 0-7 (attach, detach, button, axis); the GBA channel 0-7 (gbakeys)
    int code;    // SDL gamepad button / axis, or the scancode
    int value;
};
bool g_test = false;
std::vector<Action> g_actions;
size_t g_next_action = 0;
// the presented frames' count at the last live VI wait (before_pump): a quiet replay presents nothing, so a
// g_present_* static is never in a rollback snapshot (port/p6/state.cpp kSkip)
long long g_present_row = -1;
constexpr int kVirtualPads = 8;   // players 5-8's pads too (extra_pads below)
SDL_JoystickID g_vid[kVirtualPads];
SDL_Joystick* g_vjoy[kVirtualPads];

void test_error(const char* what) {
    ffcc::status::push("gba_test_pad_errors", what);
    std::fprintf(stderr, "[gba_pads] %s\n", what);
}

// "ROW ACTION ARGS" (gba_pads.h)
bool parse(const char* line, Action& act) {
    long long row = 0;
    char what[32] = {}, a[64] = {}, b[64] = {}, c[64] = {};
    const int got = std::sscanf(line, "%lld %31s %63s %63s %63s", &row, what, a, b, c);
    act = {row, Action::Attach, 0, 0, 0};
    bool ok = got >= 3;
    const int pad = std::atoi(a) - 1;
    if (!std::strcmp(what, "attach") || !std::strcmp(what, "detach")) {
        act.kind = what[0] == 'a' ? Action::Attach : Action::Detach;
        act.pad = pad;
        act.code = got >= 4 && !std::strcmp(b, "touch");
        ok = ok && pad >= 0 && pad < kVirtualPads;
    } else if (!std::strcmp(what, "button")) {
        act.kind = Action::Button;
        act.pad = pad;
        act.code = SDL_GetGamepadButtonFromString(b);
        act.value = std::atoi(c);
        ok = got == 5 && pad >= 0 && pad < kVirtualPads && act.code >= 0 && act.code < SDL_GAMEPAD_BUTTON_COUNT;
    } else if (!std::strcmp(what, "axis")) {
        act.kind = Action::Axis;
        act.pad = pad;
        act.code = SDL_GetGamepadAxisFromString(b);
        act.value = std::atoi(c);
        ok = got == 5 && pad >= 0 && pad < kVirtualPads && act.code >= 0 && act.code < SDL_GAMEPAD_AXIS_COUNT;
    } else if (!std::strcmp(what, "gbakeys")) {
        act.kind = Action::GbaKeys;
        act.pad = pad;
        act.value = int(std::strtol(b, nullptr, 16));
        // KEYINPUT's 10 bits, and bits 14-15: the seat's Mog bits (port/p7/mog.h)
        ok = got == 4 && pad >= 0 && pad < 8 && act.value >= 0 && (act.value & ~0xC3FF) == 0;
    } else if (!std::strcmp(what, "key")) {
        act.kind = Action::Key;
        act.code = std::atoi(a);
        act.value = std::atoi(b);
        ok = got == 4 && act.code > SDL_SCANCODE_UNKNOWN && act.code < SDL_SCANCODE_COUNT;
    } else {
        ok = false;
    }
    return ok;
}

void load_script(const char* path) {
    // io: a test pad script of a few lines: small reads are fine (tools/port/lowio_scan.py)
    FILE* f = std::fopen(path, "r");
    if (!f) {
        test_error("cannot open FFCC_TEST_PADS");
        return;
    }
    char line[256];
    int n = 0;
    while (std::fgets(line, sizeof line, f)) {
        ++n;
        if (char* h = std::strchr(line, '#')) *h = 0;
        if (line[std::strspn(line, " \t\r\n")] == 0) continue;
        Action act;
        if (!parse(line, act)) {
            char msg[96];
            std::snprintf(msg, sizeof msg, "FFCC_TEST_PADS line %d not understood", n);
            test_error(msg);
            continue;
        }
        g_actions.push_back(act);
    }
    std::fclose(f);
    // stable by row: the file's order within a row
    for (size_t i = 1; i < g_actions.size(); ++i)
        for (size_t j = i; j > 0 && g_actions[j - 1].row > g_actions[j].row; --j) std::swap(g_actions[j - 1], g_actions[j]);
}

void attach(int pad, bool touch) {
    if (g_vjoy[pad]) return test_error("attach: that virtual pad is attached already");
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = touch ? SDL_GAMEPAD_BUTTON_COUNT : SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1;   // south .. dpad right: index = SDL_GamepadButton
    d.button_mask = (1u << d.nbuttons) - 1;
    d.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
    if (touch) d.vendor_id = ffcc::pads::kTouchVendor, d.product_id = ffcc::pads::kTouchProduct;
    d.name = touch ? "Touch" : "FFCC test pad";   // one model for all four (one GUID): the harder case for keep_ports()
    const SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    if (!id) return test_error(SDL_GetError());
    SDL_Joystick* j = SDL_OpenJoystick(id);
    if (!j) return test_error(SDL_GetError());
    // the triggers at rest: a trigger is mapped from the axis's whole range, so its rest is the minimum
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
    g_vid[pad] = id;
    g_vjoy[pad] = j;
    if (touch) ffcc::pads::touch_pad(id);
}

void detach(int pad) {
    if (!g_vjoy[pad]) return test_error("detach: that virtual pad is not attached");
    SDL_CloseJoystick(g_vjoy[pad]);
    if (!SDL_DetachVirtualJoystick(g_vid[pad])) test_error(SDL_GetError());
    ffcc::pads::touch_gone(g_vid[pad]);
    g_vjoy[pad] = nullptr;
    g_vid[pad] = 0;
}

void key(int scancode, bool down) {
    SDL_Event e;
    std::memset(&e, 0, sizeof e);
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.timestamp = SDL_GetTicksNS();
    e.key.scancode = static_cast<SDL_Scancode>(scancode);
    e.key.down = down;
    SDL_ClearError();
    if (!SDL_PushEvent(&e) && *SDL_GetError()) test_error(SDL_GetError());   // no error: held back (typed_keys below)
}

void run(const Action& a) {
    ffcc::status::count("gba_test_pad_actions", a.kind == Action::Attach    ? "attach"
                                                : a.kind == Action::Detach  ? "detach"
                                                : a.kind == Action::Button  ? "button"
                                                : a.kind == Action::Axis    ? "axis"
                                                : a.kind == Action::GbaKeys ? "gbakeys"
                                                                            : "key");
    switch (a.kind) {
    case Action::GbaKeys: port_gba_set_keys(a.pad, static_cast<uint16_t>(a.value), -1); break;
    case Action::Attach: attach(a.pad, a.code != 0); break;
    case Action::Detach: detach(a.pad); break;
    case Action::Button:
        if (!g_vjoy[a.pad]) return test_error("button: that virtual pad is not attached");
        SDL_SetJoystickVirtualButton(g_vjoy[a.pad], a.code, a.value != 0);
        break;
    case Action::Axis:
        if (!g_vjoy[a.pad]) return test_error("axis: that virtual pad is not attached");
        SDL_SetJoystickVirtualAxis(g_vjoy[a.pad], a.code, static_cast<Sint16>(a.value));
        break;
    case Action::Key: key(a.code, a.value != 0); break;
    }
}

// Each player keeps their controller across a hot unplug (M1's hotplug). Aurora's automatic
// assignment fills ports in order, so unplugging player 3's pad would move player 4's pad to port
// 3; and a port pinned to a controller model takes any unclaimed pad of the same model (identical
// pads share a GUID). So, once per sample, for the GBA ports:
//   - a controller a GBA port got automatically is pinned to it (set_port_controller);
//   - a port that took another GBA port's controller, whose own controller is gone, gives it back
//     (set_port_controller on the owner clears the taker: at most one field on the wrong player);
//   - a GBA port left without its controller waits; the next controller no port holds (the same
//     pad plugged back in, or another one) is given to the lowest waiting port.
// Ports the user pinned or cleared in input.json are pinned already and follow Aurora's rules.
aurora::input::SourceId g_src[4];
bool g_waiting[4];
bool held_by_extra(aurora::input::SourceId id);   // players 5-8's controllers (extra_pads below)

void keep_ports() {
    using aurora::input::SourceId;
    SourceId cur[4];
    for (unsigned p = 0; p < 4; ++p) cur[p] = aurora::pad::port_controller(p);
    for (unsigned p = 0; p < 4; ++p) {
        if (!(g_mask >> p & 1) || !cur[p] || cur[p] == g_src[p]) continue;
        for (unsigned q = 0; q < 4; ++q) {
            if (q == p || !(g_mask >> q & 1) || g_src[q] != cur[p] || cur[q]) continue;
            aurora::pad::set_port_controller(q, cur[p]);
            ffcc::status::count("gba_pad_ports", "given_back");
            for (unsigned r = 0; r < 4; ++r) cur[r] = aurora::pad::port_controller(r);
            break;
        }
    }
    for (unsigned p = 0; p < 4; ++p)
        if ((g_mask >> p & 1) && !cur[p] && g_src[p]) {
            g_waiting[p] = true;
            ffcc::status::count("gba_pad_ports", "lost");
        }
    for (unsigned p = 0; p < 4; ++p) {
        if (!(g_mask >> p & 1) || !g_waiting[p]) continue;
        if (cur[p]) {   // Aurora gave it back by itself (the same pad: its pin matched)
            g_waiting[p] = false;
            continue;
        }
        for (const auto& s : aurora::input::sources()) {
            if (s.kind != aurora::input::InputSource::Kind::Controller || !aurora::pad::controller_identity(s.id)) continue;
            if (s.id == cur[0] || s.id == cur[1] || s.id == cur[2] || s.id == cur[3]) continue;
            if (held_by_extra(s.id)) continue;   // players 5-8's (extra_pads below)
            aurora::pad::set_port_controller(p, s.id);
            ffcc::status::count("gba_pad_ports", "refilled");
            cur[p] = aurora::pad::port_controller(p);
            g_waiting[p] = false;
            break;
        }
    }
    for (unsigned p = 0; p < 4; ++p) {
        if (!(g_mask >> p & 1)) continue;
        if (cur[p] && aurora::pad::port_preference(p).state == aurora::pad::PortAssignment::Auto) {
            aurora::pad::set_port_controller(p, cur[p]);
            ffcc::status::count("gba_pad_ports", "pinned");
        }
        g_src[p] = cur[p];
    }
}

// ---- players 5-8 (GBA ports 5-8 at max_players 8) --------------------------------------
// Aurora has 4 pad ports, so players 5-8's controllers are the SDL gamepads no port holds: once every
// GBA port 1-4 has its controller (Aurora gives the first pads to them, keep_ports pins them), the
// next free controller goes to the lowest GBA port 5-8 without one, in Aurora's source order (the
// order they connected), and stays with it; an unplugged one leaves its player waiting for the next
// free controller (the same pad plugged back in, or another). A controller an Aurora port takes back
// (a pinned port's own model reconnecting) leaves the extra player too. Read raw (Aurora's
// raw_button_pressed / raw_axis: the device's state, no bindings) with Aurora's default GameCube
// layout, then gba_keys(): south A, east B, west X (= GBA B), north Y (= Select),
// Start, the D-pad, the left stick (8-way past the threshold), the triggers past half (and the
// shoulders' left one) L / R.
aurora::input::SourceId g_extra[4];

bool held_by_port(aurora::input::SourceId id) {
    for (unsigned p = 0; p < 4; ++p)
        if (aurora::pad::port_controller(p) == id) return true;
    return false;
}
bool held_by_extra(aurora::input::SourceId id) {
    for (const auto& e : g_extra)
        if (e && e == id) return true;
    return false;
}

void extra_pads() {
    using aurora::input::InputSource;
    for (auto& e : g_extra)
        if (e && (!aurora::input::find_source(e) || held_by_port(e))) {
            e = 0;
            ffcc::status::count("gba_pad_extra", "lost");
        }
    for (unsigned p = 0; p < 4; ++p)
        if ((g_mask >> p & 1) && !aurora::pad::port_controller(p)) return;   // ports 1-4 first
    for (int k = 0; k < 4; ++k) {
        if (!(g_upper >> k & 1) || g_extra[k]) continue;
        for (const auto& s : aurora::input::sources()) {
            if (s.kind != InputSource::Kind::Controller || held_by_port(s.id) || held_by_extra(s.id)) continue;
            g_extra[k] = s.id;
            ffcc::status::count("gba_pad_extra", "assigned");
            char v[32];
            std::snprintf(v, sizeof v, "%lld:%d", g_present_row, k + 5);
            ffcc::status::push("gba_pad_extra_log", v);
            break;
        }
    }
}

PADStatus extra_status(aurora::input::SourceId id) {
    using aurora::input::raw_axis;
    using aurora::input::raw_button_pressed;
    PADStatus st;
    std::memset(&st, 0, sizeof st);
    if (!id) {
        st.err = PAD_ERR_NO_CONTROLLER;
        return st;
    }
    if (ffcc::optmenu::holds_raw()) return st;   // read past Aurora's layers, which keep the other players' from the game
    struct Map {
        SDL_GamepadButton b;
        uint16_t pad;
    };
    static const Map kButtons[] = {
        {SDL_GAMEPAD_BUTTON_SOUTH, PAD_BUTTON_A},         {SDL_GAMEPAD_BUTTON_EAST, PAD_BUTTON_B},
        {SDL_GAMEPAD_BUTTON_WEST, PAD_BUTTON_X},          {SDL_GAMEPAD_BUTTON_NORTH, PAD_BUTTON_Y},
        {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, PAD_TRIGGER_R}, {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, PAD_TRIGGER_L},
        {SDL_GAMEPAD_BUTTON_START, PAD_BUTTON_START},     {SDL_GAMEPAD_BUTTON_DPAD_UP, PAD_BUTTON_UP},
        {SDL_GAMEPAD_BUTTON_DPAD_DOWN, PAD_BUTTON_DOWN},  {SDL_GAMEPAD_BUTTON_DPAD_LEFT, PAD_BUTTON_LEFT},
        {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, PAD_BUTTON_RIGHT},
    };
    for (const Map& m : kButtons)
        if (raw_button_pressed(id, m.b)) st.button |= m.pad;
    if (raw_axis(id, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 0.5f) st.button |= PAD_TRIGGER_L;
    if (raw_axis(id, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 0.5f) st.button |= PAD_TRIGGER_R;
    auto stick = [](float v) { return static_cast<int8_t>(std::lround(std::fmax(-1.0f, std::fmin(1.0f, v)) * 127.0f)); };
    st.stickX = stick(raw_axis(id, SDL_GAMEPAD_AXIS_LEFTX));
    st.stickY = stick(-raw_axis(id, SDL_GAMEPAD_AXIS_LEFTY));   // Aurora's raw axis: +y down; PADStatus: +y up
    return st;
}

void sample_extra() {
    if (!g_live || !g_upper) return;
    extra_pads();
    for (int k = 0; k < 4; ++k) {
        const int c = 4 + k;
        if (!(g_upper >> k & 1)) continue;
        if (!port_gba_chan_present(c)) {   // before the second JoyBus: sent once it exists
            g_sent[c] = false;
            continue;
        }
        const PADStatus st = extra_status(g_extra[k]);
        uint16_t keys = hold_start(c, open_menu(c, st.err == PAD_ERR_NONE ? gba_keys(st) : 0));
        if (c == g_drop) keys = 0;
        if (g_sent[c] && keys == g_last[c]) continue;
        g_sent[c] = true;
        g_last[c] = keys;
        port_gba_set_keys(c, keys, -1);
        char n[8];
        std::snprintf(n, sizeof n, "p%d", c + 1);
        ffcc::status::count("gba_pad_keys", n);
        if (g_test) {
            char v[96];
            std::snprintf(v, sizeof v, "%lld:%d:%04X:%X:%d:%d:%03X", g_present_row, c + 1, st.button, unsigned(st.extButton),
                          st.stickX, st.stickY, keys);
            ffcc::status::push("gba_pad_log", v);
        }
    }
}

}  // namespace

uint16_t gba_keys(const PADStatus& pad) {
    uint16_t k = 0;
    const unsigned b = pad.button;
    if (b & PAD_BUTTON_A) k |= kA;
    if (b & PAD_BUTTON_B) k |= kB;
    if ((b & PAD_BUTTON_X) && !ffcc::mog::on()) k |= kB;   // X too: a GBA has no other use for it, but Mog's (port/p7/mog.h)
    if (b & (PAD_TRIGGER_Z | PAD_BUTTON_Y)) k |= kSelect;   // Y too: the menu, as in single player
    if (b & PAD_BUTTON_START) k |= kStart;
    if (b & PAD_BUTTON_RIGHT) k |= kRight;
    if (b & PAD_BUTTON_LEFT) k |= kLeft;
    if (b & PAD_BUTTON_UP) k |= kUp;
    if (b & PAD_BUTTON_DOWN) k |= kDown;
    if (b & PAD_TRIGGER_R) k |= kR;
    if (b & PAD_TRIGGER_L) k |= kL;
    // the control stick past the threshold: an 8-way D-pad, 45-degree sectors centred on the axes
    // and the diagonals (+x right, +y up, as the SDK's PADStatus)
    const int x = pad.stickX, y = pad.stickY;
    if (x * x + y * y >= kStickThreshold * kStickThreshold) {
        static const uint16_t kSector[8] = {kRight, kRight | kUp, kUp, kLeft | kUp, kLeft, kLeft | kDown, kDown,
                                            kRight | kDown};
        const double a = std::atan2(double(y), double(x));   // -pi..pi
        const int s = int(std::lround(a / (3.14159265358979323846 / 4))) & 7;
        k |= kSector[s];
    }
    return k;
}

void pre_aurora() {
    const char* script = env("FFCC_TEST_PADS");
    if (!script) return;
    g_test = true;
    load_script(script);
    // virtual pads only: no physical controller of this machine takes a port during a test
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    for (const char* h : {SDL_HINT_JOYSTICK_RAWINPUT, SDL_HINT_JOYSTICK_HIDAPI, SDL_HINT_JOYSTICK_DIRECTINPUT,
                          SDL_HINT_XINPUT_ENABLED, SDL_HINT_JOYSTICK_WGI, SDL_HINT_JOYSTICK_GAMEINPUT})
        SDL_SetHint(h, "0");
    if (!SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMEPAD)) test_error(SDL_GetError());
    ffcc::status::set("gba_test_pads", (long long)g_actions.size());
}

// ---- keys that Steam types ----------------------------------------------------------------------
// Steam's desktop layout makes a controller type on the keyboard as well: A Enter, the D-pad the arrows, others Space,
// Escape, Tab. Each of those is a game button of the keyboard's own: every A paused the game, B was A and B at once (so the
// chalice could not be put down), and a D-pad bound to commands still walked. Which key a button types is the player's
// to change in Steam, so no list of pairs: a key that goes down just after or just before a button of player 1's controller
// (or of any, once player 1 plays with a controller) is that button's, and the game never sees it, until it is let go.
// Any other key plays as always. A key waits for its verdict: a pump, and four while the controller is in use; none without
// one. FFCC_KEYBOARD_WITH_PAD=1: every key plays (the tests' control).
// Plain data named g_present_*: a rollback leaves it alone, as g_present_row.
struct HeldKey {
    enum State : uint8_t { Free, Waiting, Typed, Tapped } state;   // Tapped: sent, its key-up still to send
    bool up;                                                       // let go while it waited
    int age;
    SDL_KeyboardEvent down;
};
HeldKey g_present_keys[16];
bool g_present_passing = false, g_present_filter = false;
long long g_present_pump = 0, g_present_press[2] = {-1000000, -1000000};   // the last press: player 1's controller, any other
constexpr int kTypedWindow = 4;                                             // pumps, of 60 a second
constexpr long long kPlaysWithPad = 60 * 60;                                // player 1's controller, used within a minute
struct PadWas {
    aurora::input::SourceId id;
    uint32_t down;
};
PadWas g_present_pads[8];

// A controller's presses: its buttons but the touch sensors (misc3 to misc6 of Valve's), its triggers and each direction of its sticks
uint32_t pad_down(aurora::input::SourceId id) {
    uint32_t m = 0;
    for (int b = 0; b <= SDL_GAMEPAD_BUTTON_MISC2; ++b)
        if (aurora::input::raw_button_pressed(id, SDL_GamepadButton(b))) m |= 1u << b;
    static_assert(SDL_GAMEPAD_BUTTON_MISC2 < 22);
    for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) {
        const float v = aurora::input::raw_axis(id, SDL_GamepadAxis(a));
        const int bit = a < 4 ? 22 + 2 * a + (v < 0) : 30 + (a - 4);
        if (std::fabs(v) > 0.4f) m |= 1u << bit;
    }
    return m;
}

void watch_presses() {
    const auto mine = aurora::pad::port_controller(0);
    size_t n = 0;
    PadWas now[8] = {};
    for (const auto& s : aurora::input::sources()) {
        if (s.kind != aurora::input::InputSource::Kind::Controller || n == std::size(now)) continue;
        uint32_t was = 0;
        for (const PadWas& p : g_present_pads)
            if (p.id == s.id) was = p.down;
        now[n] = {s.id, pad_down(s.id)};
        if (now[n].down & ~was) g_present_press[s.id == mine ? 0 : 1] = g_present_pump;
        ++n;
    }
    std::memcpy(g_present_pads, now, sizeof now);
}

bool just_pressed() {
    const bool pad_player = g_present_pump - g_present_press[0] < kPlaysWithPad;
    return g_present_pump - g_present_press[0] <= kTypedWindow || (pad_player && g_present_pump - g_present_press[1] <= kTypedWindow);
}

bool SDLCALL key_filter(void*, SDL_Event* e) {
    if ((e->type != SDL_EVENT_KEY_DOWN && e->type != SDL_EVENT_KEY_UP) || g_present_passing) return true;
    HeldKey* k = nullptr;
    HeldKey* free = nullptr;
    for (HeldKey& h : g_present_keys) {
        if (h.state == HeldKey::Free) free = free ? free : &h;
        else if (h.down.scancode == e->key.scancode) k = &h;
    }
    if (e->type == SDL_EVENT_KEY_DOWN) {
        if (k || e->key.repeat) return !k;
        if (!free || !g_present_pads[0].id) return true;   // no controller: nothing types
        *free = {HeldKey::Waiting, false, 0, e->key};
        return false;
    }
    if (!k) return true;
    if (k->state == HeldKey::Typed) k->state = HeldKey::Free;
    else k->up = true;
    return false;
}

void send_key(const HeldKey& k, bool down) {
    SDL_Event e;
    std::memset(&e, 0, sizeof e);
    e.key = k.down;
    e.type = e.key.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.down = down;
    g_present_passing = true;
    SDL_PushEvent(&e);
    g_present_passing = false;
}

// before each pump: the presses the last one brought, then the keys that wait
void typed_keys() {
    if (!g_live && !g_single) return;
    static const bool off = env("FFCC_KEYBOARD_WITH_PAD") && !std::strcmp(env("FFCC_KEYBOARD_WITH_PAD"), "1");
    if (off) return;
    if (!g_present_filter) {   // setting a filter empties SDL's queue: what is in it goes back
        g_present_filter = true;
        static SDL_Event kept[256];
        const int n = SDL_PeepEvents(kept, int(std::size(kept)), SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST);
        SDL_SetEventFilter(key_filter, nullptr);
        if (n > 0) SDL_PeepEvents(kept, n, SDL_ADDEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST);
    }
    ++g_present_pump;
    watch_presses();
    const int wait = g_present_pump - g_present_press[0] < kPlaysWithPad ? kTypedWindow : 1;
    for (HeldKey& k : g_present_keys) {
        if (k.state == HeldKey::Tapped) {
            send_key(k, false);
            k.state = HeldKey::Free;
        } else if (k.state == HeldKey::Waiting) {
            if (just_pressed()) {
                ffcc::status::count("gba_pad_keys", "typed");
                k.state = k.up ? HeldKey::Free : HeldKey::Typed;
            } else if (++k.age >= wait) {
                send_key(k, true);
                k.state = k.up ? HeldKey::Tapped : HeldKey::Free;
            }
        }
    }
}

void init(bool headless) {
    g_mask = port_gba_ports();
    g_upper = unsigned(port_gba_upper_ports()) & 0xF;
    g_live = g_mask && !env("FFCC_PAD_REPLAY") && !env("FFCC_GBA_KEY_REPLAY");
    ffcc::status::set("gba_pad_live", g_live ? 1LL : 0LL);
    // Single player: the keyboard plays too. Until 2026-12-26 only play.py's input.json gave it keys, so a package's
    // single player had none. Not headless (nobody types there, and a port with keys counts as a connected pad)
    g_single = !(g_mask & 1) && !env("FFCC_PAD_REPLAY") && (!headless || env("FFCC_TEST_PADS"));
    g_present_enhanced = ffcc::options::get("controls_layout") == "enhanced";
    ffcc::pads::set_controller_defaults(g_present_enhanced);
    g_opens_menu = g_live && ffcc::options::get("gba_menu_close") == "map";
    g_present_holds = g_live && ffcc::options::get("party_start") == "hold";
    if (const char *net = env("FFCC_NET"), *seat = env("FFCC_NET_SEAT"); net && std::strcmp(net, "0") && seat) g_seat = std::atoi(seat);
    if (g_single) ffcc::pads::set_keyboard_defaults(0);
    if (!g_live) return;
    if (const char* d = env("FFCC_GBA_PLANT_DROP_KEYS")) {
        g_drop = std::atoi(d) - 1;
        ffcc::status::set("gba_pad_planted_drop", (long long)g_drop + 1);
    }
    PADInit();   // Aurora's (idempotent; the game calls it again)
    // every GBA port takes a controller: Aurora's port 1 is "auto", 2-4 "none" unless input.json
    // says otherwise; a port the user pinned or cleared there keeps that
    for (unsigned c = 0; c < 4; ++c)
        if ((g_mask >> c & 1) && aurora::pad::port_preference(c).state == aurora::pad::PortAssignment::None)
            aurora::pad::set_port_auto(c);
    if (g_mask & 1) ffcc::pads::set_keyboard_defaults(0);
    if (g_mask & 2) ffcc::pads::set_keyboard_defaults(1);
}

void set_layout(const std::string& dir, const std::string& from, const std::string& to) {
    namespace pad = aurora::pad;
    const std::filesystem::path user(reinterpret_cast<const char8_t*>(dir.c_str()));
    const bool swapped = ffcc::pads::swap_layouts(user, from, to);
    g_present_enhanced = to == "enhanced";
    ffcc::pads::set_controller_defaults(g_present_enhanced);
    if (!swapped) return;
    // reading the file starts the ports over: each player keeps the controller they have
    pad::PortPreference was[4];
    aurora::input::SourceId held[4];
    for (uint32_t p = 0; p < 4; ++p) was[p] = pad::port_preference(p), held[p] = pad::port_controller(p);
    pad::load_profiles(user);
    ffcc::pads::touch_bind(true);
    for (uint32_t p = 0; p < 4; ++p)
        if (held[p]) pad::set_port_controller(p, held[p]);
    for (uint32_t p = 0; p < 4; ++p) {
        if (was[p].state == pad::PortAssignment::Auto) pad::set_port_auto(p);
        else if (was[p].state == pad::PortAssignment::None) pad::clear_port(p);
    }
}

bool test_action(const char* line) {
    Action a;
    const bool ok = parse(("0 " + std::string(line)).c_str(), a);
    if (ok) run(a);
    return ok;
}

void before_pump(long long row) {
    ffcc::pads::touch_bind();
    typed_keys();
    g_present_row = row;
    while (g_test && g_next_action < g_actions.size() && g_actions[g_next_action].row <= row) run(g_actions[g_next_action++]);
}

void sample() {
    uint16_t rows[4];
    const unsigned changed = sample_rows(rows);
    for (int c = 0; c < 4; ++c)
        if (changed >> c & 1) port_gba_set_keys(c, rows[c], -1);
    sample_upper();
}

void sample_upper() { sample_extra(); }

int g_command[4] = {-1, -1, -1, -1};
int command(int port) { return g_command[port]; }

bool host_input() { return g_live || g_single || env("FFCC_TEST_PADS"); }

unsigned sample_rows(uint16_t rows[4]) {
    unsigned changed = 0;
    if (!g_live) return 0;
    if (g_present_waits > 0) --g_present_waits;
    keep_ports();
    PADStatus st[PAD_MAX_CONTROLLERS];
    PADRead(st);
    if (ffcc::droid::away()) std::fill(std::begin(st), std::end(st), PADStatus{});   // what was held when the player left isn't any more
    for (int c = 0; c < 4; ++c) {
        if (!(g_mask >> c & 1)) continue;
        if ((st[c].button & PAD_TRIGGER_Z) && ffcc::pads::z_input_taken(uint32_t(c))) st[c].button = uint16_t(st[c].button & ~PAD_TRIGGER_Z);
        if (g_present_enhanced && !ffcc::mog::on() && !ffcc::pads::touch(uint32_t(c))) st[c].button = uint16_t(st[c].button & ~PAD_BUTTON_X);
        uint16_t keys = hold_start(c, open_menu(c, st[c].err == PAD_ERR_NONE ? gba_keys(st[c]) : 0));
        // a held command button holds the GBA's A; its request reaches the GameCube's command()
        // through port_cmd_input, or online through the seat's row (command() below)
        g_command[c] = ffcc::cmdreq::binding(st[c], c);
        if (g_command[c] >= 0) keys |= kA;
        // mog_multiplayer; never while it is off: the pad's Mog button as the row's bits 14-15
        if (st[c].err == PAD_ERR_NONE) keys |= ffcc::mog::pad_bits(c, st[c]);
        if (c == g_drop) keys = 0;   // the planted control
        rows[c] = keys;
        if (g_sent[c] && keys == g_last[c]) continue;
        g_sent[c] = true;
        g_last[c] = keys;
        changed |= 1u << c;
        char k[8];
        std::snprintf(k, sizeof k, "p%d", c + 1);
        ffcc::status::count("gba_pad_keys", k);
        if (g_test) {
            char v[96];
            std::snprintf(v, sizeof v, "%lld:%d:%04X:%X:%d:%d:%03X", g_present_row, c + 1, st[c].button, unsigned(st[c].extButton),
                          st[c].stickX, st[c].stickY, keys);
            ffcc::status::push("gba_pad_log", v);
        }
    }
    return changed;
}

void single_pad(PADStatus& pad) {
    if (!g_single || pad.err != PAD_ERR_NONE) return;
    // the menu's button is one action in both modes (controls_page.cpp): a GBA's Select opens it here too
    if ((pad.button & PAD_TRIGGER_Z) && !ffcc::pads::z_input_taken(0)) pad.button |= PAD_BUTTON_Y;
}

}  // namespace ffcc::gbapads

extern "C" void port_gba_pad_mask(PADStatus* status) {
    ffcc::gbapads::single_pad(status[0]);
    const unsigned mask = port_gba_ports();
    for (int c = 0; c < 4; ++c) {
        if (!(mask >> c & 1)) continue;
        std::memset(&status[c], 0, sizeof status[c]);
        status[c].err = PAD_ERR_NO_CONTROLLER;
    }
}

extern "C" const char* port_party_waits(int connected, int chosen, int making) {
    using namespace ffcc::gbapads;
    const int waits = connected & ~chosen;
    if (!g_present_holds || !(connected & chosen) || !waits || making) {   // somebody making a character: the game itself refuses Start
        g_present_waits = 0;
        return nullptr;
    }
    g_present_waits = kWaitsFresh;
    char who[32] = "";
    int left = 0;
    for (int i = 0; i < 8; ++i) left += waits >> i & 1;
    const bool one = left == 1;
    for (int i = 0; i < 8; ++i) {
        if (!(waits >> i & 1)) continue;
        const size_t n = std::strlen(who);
        std::snprintf(who + n, sizeof who - n, "%s%d", !n ? "" : left == 1 ? " and " : ", ", i + 1);
        --left;
    }
    std::snprintf(g_present_waits_line, sizeof g_present_waits_line, "Waiting for player%s %s. Hold START to begin without them.", one ? "" : "s", who);
    ffcc::status::set("party_waits", static_cast<const char*>(g_present_waits_line));
    return g_present_waits_line;
}
