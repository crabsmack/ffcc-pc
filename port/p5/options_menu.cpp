// port/p5/options_menu.cpp: see options_menu.h.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "options_menu.h"

#include <SDL3/SDL.h>
#include <aurora/aurora.h>
#include <aurora/imgui.h>
#include <aurora/input.hpp>
#include <aurora/pad.hpp>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "../audio/audio.h"
#include "../compat/linux/android_app.h"
#include "../debug/played_log.h"
#include "../gba/panes.h"
#include "../hud/menuart.h"
#include "../hud/radar.h"
#include "../online/skin.h"
#include "../options.h"
#include "../phone.h"
#include "../p6/net.h"
#include "../runtime/gba_pads.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "../texture_packs.h"
#include "flare.h"
#include "picture.h"
#include "post.h"
#include "screenshot.h"
#include "shadow.h"

extern "C" void port_mes_windows_changed(void);   // port/p7/npc_view.cpp
extern "C" int port_closing(void);                // port/main.cpp

namespace ffcc::optmenu {
namespace {

namespace in = aurora::input;

// ---- the rows ----------------------------------------------------------------------------------------
enum When { kLive, kRedraw, kNextStart };   // kRedraw: at once, but the game must draw it
enum Where { kAny, kAlone, kGbas, kPanels, kOnline };

struct Row {
    const char* name;    // the option's, or kQuit; none: a heading, or without a label a plain rule
    const char* label;   // a heading's, which folds the rows under it; an option's is the registry's (port/options.cpp kLabels)
    When when;
    Where where;
};
constexpr const char* kQuit = "quit";
#if defined(__ANDROID__)
constexpr bool kPhone = true;    // the options without a key or a folder, larger, and by touch
#else
constexpr bool kPhone = false;
#endif
constexpr Row kRows[] = {
    {nullptr, "Sound", kLive, kAny},
    {"volume", nullptr, kLive, kAny},
    {nullptr, "Picture", kLive, kAny},
    {"widescreen", nullptr, kRedraw, kAny},
    {"resolution", nullptr, kRedraw, kAny},
    {"frame_rate", nullptr, kNextStart, kAny},
    {"draw_distance", nullptr, kRedraw, kAny},
    {"msaa", nullptr, kNextStart, kAny},
    {"fxaa", nullptr, kLive, kAny},
    {"sharpen", nullptr, kLive, kAny},
    {"shadow_resolution", nullptr, kRedraw, kAny},
    {"lighting", nullptr, kNextStart, kAny},
    {"lens_flare", nullptr, kRedraw, kAny},
    {"anisotropy", nullptr, kRedraw, kAny},
    {"resampler", nullptr, kLive, kAny},
    {"color_space", nullptr, kLive, kAny},
    {"gamma", nullptr, kLive, kAny},
    {"crt", nullptr, kLive, kAny},
    {"split_camera", nullptr, kNextStart, kOnline},
    {"texture_pack", nullptr, kNextStart, kAny},
    {nullptr, "HUD and menus", kLive, kAny},
    {"button_prompts", nullptr, kRedraw, kAny},
    {"hud_placement", nullptr, kRedraw, kAny},
    {"overlay_scale", nullptr, kLive, kAny},
    {"tv_radar", nullptr, kLive, kAlone},
    {"bonus_condition", nullptr, kLive, kAlone},
    {"gba_screens", nullptr, kNextStart, kGbas},
    {"gba_maps", nullptr, kNextStart, kGbas},
    {"gba_online", nullptr, kNextStart, kOnline},
    {"gba_stats", nullptr, kRedraw, kPanels},
    {"gba_bonus", nullptr, kRedraw, kPanels},
    {"gba_bonus_font", nullptr, kLive, kPanels},
    {"gba_map_label", nullptr, kRedraw, kPanels},
    {"gba_own_place", nullptr, kLive, kOnline},
    {"gba_map_place", nullptr, kLive, kPanels},
    {"gba_menu_close", nullptr, kNextStart, kGbas},
    {"party_start", nullptr, kNextStart, kGbas},
    {"mes_windows", nullptr, kRedraw, kOnline},
    {"menu_view", nullptr, kNextStart, kOnline},
    {"hud", nullptr, kNextStart, kGbas},
    {nullptr, "Controls", kLive, kAny},
    {"controls_layout", nullptr, kRedraw, kAny},
    {"screenshot_key", nullptr, kNextStart, kAny},
    {"photo_mode", nullptr, kNextStart, kAny},
    {nullptr, nullptr, kLive, kAny},
    {kQuit, "Quit game", kLive, kAny},
};
constexpr int kCount = int(std::size(kRows));
constexpr int kVolumeStep = 5;

bool is_quit(const Row& r) { return r.name == kQuit; }
bool is_heading(const Row& r) { return !r.name && r.label; }
bool is_volume(const Row& r) { return r.name && !std::strcmp(r.name, "volume"); }

bool shown(const Row& r) {
    if (kPhone && r.name && !ffcc::phone::offered(r.name)) return false;
    switch (r.where) {
    case kAlone: return port_gba_ports() == 0;
    case kGbas: return port_gba_ports() != 0;
    case kPanels: return port_gba_ports() != 0 && ffcc::options::get("gba_screens") == "panels";
    case kOnline: return ffcc::net::active();
    default: return true;
    }
}

// The sections fold, all folded at the game's start; while it runs one stays as the player left it.
bool g_unfolded[kCount] = {};             // by the heading's row

int heading_of(int i) {                   // the heading a row is under, or -1: the rule and Quit game are under none
    for (; i >= 0; --i)
        if (!kRows[i].name) return kRows[i].label ? i : -1;
    return -1;
}

bool listed(int i) {                      // in the list as it stands
    const int h = heading_of(i);
    if (h < 0) return shown(kRows[i]);
    if (h != i) return g_unfolded[h] && shown(kRows[i]);
    for (int k = i + 1; k < kCount && kRows[k].name; ++k)
        if (shown(kRows[k])) return true;
    return false;                         // a heading with nothing under it here
}
bool choosable(int i) { return (kRows[i].name || is_heading(kRows[i])) && listed(i); }

// ---- the state ---------------------------------------------------------------------------------------
enum Dir { kNone, kUp, kDown, kLeft, kRight };

SDL_Scancode g_key = SDL_SCANCODE_UNKNOWN;
std::string g_user, g_disc, g_layout;     // g_layout: the controllers have it now
void (*g_apply)(const char*) = nullptr;
in::LayerId g_layer = in::kInvalidLayerId;
bool g_open = false, g_accept = false, g_raw = false;
int g_focus = 0, g_redraw = 0;
float g_scroll = 0;
uint64_t g_click_at = 0;                  // the right stick's click went down (0: it isn't)
in::SourceId g_click_by = 0;
Dir g_held = kNone;
uint64_t g_again = 0;                     // when a held direction moves again
Dir g_stick[2] = {kNone, kNone};          // the left stick's axes
std::map<std::string, std::string> g_next;   // the values that wait for the next start
bool g_dirty = false;
uint64_t g_dirty_at = 0;
std::map<std::string, ffcc::options::Info> g_info;
std::vector<ffcc::texpacks::Pack> g_packs;   // as the menu opened

// what the last picture had where, in window coordinates, for the mouse
struct Spot {
    int row;
    ImVec2 a, b;       // the row
    float left, right; // the value's part: a slider, or its two arrows, each with its half
    float beyond = 0;  // a finger may be this far beside it
};
std::vector<Spot> g_spots;
int g_drag = -1;

// a finger: a tap chooses when it is lifted, a pull moves the list, or a slider along its own way
struct Finger {
    bool down = false, pulls = false;
    in::PointerId id = 0;
    ImVec2 from;
    float scroll = 0;
    int slider = -1;
} g_finger;
bool g_pulled = false;                    // the list stays where a finger left it, until a key or a controller moves
Spot g_sheet;                             // a, b: a tap beside it closes the menu

bool g_ask = false, g_yes = false;        // "Quit game": the question, and its answer
Spot g_answers[2];                        // Quit, Cancel (a, b)

AuroraImGuiInitCallback g_prev = nullptr;
ImFont *g_font = nullptr, *g_small = nullptr;
float g_font_at = 0;   // the window height the letters were made for

// wall: how long the click is held to open the menu, and an arrow's repeat: a person's hand, no check waits on them
constexpr uint64_t kMs = 1'000'000ull, kHold = 400 * kMs, kFirst = 380 * kMs, kThen = 70 * kMs;

const char* env(const char* n) {
    const char* v = std::getenv(n);
    return v && *v ? v : nullptr;
}

std::string value_of(const Row& r) {
    const auto it = g_next.find(r.name);
    return it != g_next.end() ? it->second : ffcc::options::get(r.name);
}

bool is_packs(const Row& r) { return r.name && !std::strcmp(r.name, "texture_pack"); }

// A row with nothing to choose: the texture packs, when there is none
bool idle(const Row& r) { return is_packs(r) && g_packs.empty() && (value_of(r) == "off" || value_of(r) == "on"); }

std::vector<std::string> values_for(const Row& r) {
    if (!is_packs(r)) return g_info[r.name].values;
    std::vector<std::string> out{"off"};
    for (const auto& p : g_packs) out.push_back(p.value);
    const std::string v = value_of(r);   // a folder of the player's own elsewhere stays among them
    if (v != "on" && std::find(out.begin(), out.end(), v) == out.end()) out.push_back(v);
    return out;
}

std::string shown_value(const Row& r) {
    const std::string v = value_of(r);
    if (!is_packs(r) || v == "off") return ffcc::options::value_text(r.name, v);
    if (v != "on") return ffcc::texpacks::folder_name(v);
    if (g_packs.empty() || g_packs[0].value != "on") return "off";   // nothing there to load
    return g_packs.size() == 1 ? v : g_packs[0].name;
}

// ---- settings.ini ------------------------------------------------------------------------------------
// The launcher's file (port/online/launcher_ui.cpp settings_save): option.NAME=VALUE only where it isn't the default, every
// other line as it was. The launcher has left by now, so nobody else writes it.
bool is_dir(const std::string& p) {
    SDL_PathInfo info;
    return SDL_GetPathInfo(p.c_str(), &info) && info.type == SDL_PATHTYPE_DIRECTORY;
}

std::string default_of(const ffcc::options::Info& o) {
    if (const std::string v = kPhone ? ffcc::phone::default_of(o.name) : ""; !v.empty()) return v;
    return o.play_if.empty() || is_dir(g_user + "/" + o.play_if) ? o.play : o.values[0];
}

std::map<std::string, std::string> g_changed;
std::map<std::string, std::string> g_was;   // the values from before the changes that the log hasn't yet

std::string said(const std::string& name, const std::string& v) {   // for the log: no folder's name
    const auto& all = g_info[name].values;
    return std::find(all.begin(), all.end(), v) != all.end() || name == "volume" ? v : "(a folder)";
}

void save() {
    g_dirty = false;
    for (const auto& [name, was] : g_was) ffcc::played::event("option %s: %s -> %s", name.c_str(), said(name, was).c_str(), said(name, g_changed[name]).c_str());
    g_was.clear();
    const std::string path = g_user + "/settings.ini", tmp = path + ".new";
    std::string all, out;
    // io: settings.ini, a few lines: small reads are fine (tools/port/lowio_scan.py)
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        char b[4096];
        for (size_t n; (n = std::fread(b, 1, sizeof b, f)) > 0;) all.append(b, n);
        std::fclose(f);
    } else {
        out = "; ffcc-pc settings: the disc (the front door's) and the launcher's options (the Options page)\n";
    }
    for (size_t i = 0; i < all.size();) {
        size_t e = all.find('\n', i);
        if (e == std::string::npos) e = all.size();
        std::string line = all.substr(i, e - i);
        i = e + 1;
        while (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        const bool ours = line.compare(0, 7, "option.") == 0 && eq != std::string::npos && g_changed.count(line.substr(7, eq - 7));
        if (!ours) out += line + "\n";
    }
    for (const auto& [name, value] : g_changed)
        if (value != default_of(g_info[name])) out += "option." + name + "=" + value + "\n";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    const bool ok = f && std::fwrite(out.data(), 1, out.size(), f) == out.size();
    if (f && std::fclose(f) == 0 && ok) {
        std::remove(path.c_str());
        if (std::rename(tmp.c_str(), path.c_str()) == 0) {
            ffcc::status::count("options_menu", "saved");
            return;
        }
    }
    ffcc::status::count("options_menu", "save_failed");
}

// ---- a change ----------------------------------------------------------------------------------------
void set(const Row& r, const std::string& v) {
    if (v == value_of(r)) return;
    const std::string n = r.name;
    ffcc::status::push("options_menu_changes", (n + "=" + v).c_str());
    ffcc::played::input("option %s: %s", r.name, said(n, v).c_str());
    g_was.emplace(n, value_of(r));
    g_changed[n] = v;
    g_dirty = true;
    g_dirty_at = SDL_GetTicksNS();
    if (r.when == kNextStart) {
        g_next[n] = v;
        return;
    }
    ffcc::options::set_live(r.name, v);
    if (n == "volume") port_audio_volume_changed(), port_audio_volume_sound();
    else if (n == "fxaa" || n == "sharpen" || n == "color_space" || n == "gamma" || n == "crt") ffcc::p5::post_live_set(r.name, v);
    else if (n == "shadow_resolution") ffcc::p5::shadow_configure();
    else if (n == "lens_flare") ffcc::p5::flare_reread();
    else if (n == "tv_radar" || n == "bonus_condition") {
        ffcc::hud::radar::reread();
        if (ffcc::hud::radar::bonus_shown()) ffcc::hud::menuart::load();   // once
    } else if (n == "gba_stats" || n == "gba_bonus" || n == "gba_bonus_font" || n == "gba_map_label") {
        ffcc::panes::reread();
        if (ffcc::panes::bonus_lettered()) ffcc::hud::menuart::load();   // once
    }
    else if (n == "mes_windows") port_mes_windows_changed();
    else if (n == "controls_layout") {}   // after_pump: not under the event that asked for it
    else {
        if (n == "widescreen" || n == "draw_distance" || n == "hud_placement") ffcc::p5::picture_reread();
        g_apply(r.name);   // widescreen, resolution, anisotropy, resampler; the rest is read at each use
    }
    if (r.when == kRedraw) g_redraw = 4;   // with frame_rate on a picture is a frame behind the game
}

// As closing the window does: Aurora's AURORA_EXIT, main.cpp's close_asked (which waits for a save)
void quit_now() {
    ffcc::played::event("quit from the options menu");
    SDL_Event ev;
    std::memset(&ev, 0, sizeof ev);
    ev.type = SDL_EVENT_QUIT;
    ev.quit.timestamp = SDL_GetTicksNS();
    SDL_PushEvent(&ev);
}

void answer() {
    g_ask = false;
    ffcc::status::push("options_menu_quit", g_yes ? "quit" : "cancel");
    if (!g_yes) return;
    if (g_dirty) save();
    quit_now();
}

void fold(int heading, bool folded) {
    if (g_unfolded[heading] == !folded) return;
    g_unfolded[heading] = !folded;
    ffcc::status::push("options_menu_folds", (std::string(folded ? "-" : "+") + kRows[heading].label).c_str());
}

void step(int by, bool wrap) {   // wrap: Return, A or a tap, which goes round
    const Row& r = kRows[g_focus];
    if (is_heading(r)) return fold(g_focus, wrap ? g_unfolded[g_focus] : by < 0);
    if (!r.name) return;
    if (is_quit(r)) {
        if (wrap) g_ask = true, g_yes = g_pulled = false;
        return;
    }
    const std::string now = value_of(r);
    if (!std::strcmp(r.name, "volume")) {
        if (!wrap) set(r, std::to_string(std::clamp((std::atoi(now.c_str()) / kVolumeStep + by) * kVolumeStep, 0, 100)));
        return;
    }
    if (idle(r)) return;
    const auto vals = values_for(r);
    const int n = int(vals.size());
    int at = int(std::find(vals.begin(), vals.end(), now) - vals.begin());
    if (at >= n) at = 0;   // texture_pack on, but only other packs are there: off
    const int to = wrap ? (at + by + n) % n : std::clamp(at + by, 0, n - 1);
    set(r, vals[size_t(to)]);
}

void move(int by, bool around) {   // around: up from the first row is the last
    g_pulled = false;
    for (int i = g_focus + by, n = 0; n < kCount; i += by, ++n) {
        if (i < 0 || i >= kCount) {
            if (!around) return;
            i = i < 0 ? kCount - 1 : 0;
        }
        if (choosable(i)) {
            g_focus = i;
            return;
        }
    }
}

void act(Dir d, bool fresh) {   // fresh: pressed, not held
    if (g_ask) {
        if (d == kLeft || d == kRight) g_yes = d == kLeft;
        return;
    }
    if (d == kUp || d == kDown) move(d == kUp ? -1 : 1, fresh);
    if (d == kLeft || d == kRight) step(d == kLeft ? -1 : 1, false);
}

void press() { g_ask ? answer() : step(1, true); }

void hold(Dir d) {
    g_held = d;
    g_again = SDL_GetTicksNS() + kFirst;
    act(d, true);
}
void let_go(Dir d) {
    if (g_held == d) g_held = kNone;
}

void set_open(bool on, const char* by) {
    if (g_open == on) return;
    static uint64_t s_since = 0;
    if (on) ffcc::played::event("the options menu opened (%s)", by);
    else ffcc::played::event("the options menu closed (%s) after %.1f s", by, double(SDL_GetTicksNS() - s_since) / 1e9);
    s_since = SDL_GetTicksNS();
    g_open = on;
    g_held = g_stick[0] = g_stick[1] = kNone;
    g_drag = -1;
    g_click_at = 0;
    g_ask = false;
    g_finger.down = g_pulled = false;
    g_spots.clear();
    ffcc::droid::menu(on);
    if (on) {
        if (is_quit(kRows[g_focus])) g_focus = 0;
        while (!choosable(g_focus)) g_focus = (g_focus + 1) % kCount;
        g_packs = ffcc::texpacks::find(g_user);
        ffcc::status::count("options_menu", "opened");
    } else {
        g_raw = true;
        if (g_dirty) save();
        ffcc::status::count("options_menu", "closed");
    }
}

void back(const char* by) {   // B, Esc
    if (g_ask) g_yes = false, answer();
    else set_open(false, by);
}

// ---- the input ---------------------------------------------------------------------------------------
bool click_is_free(in::SourceId pad) {   // the player gave the right stick's click to something
    // Aurora's own defaults give it a bit of the pad that the game never reads
    static const aurora::binding::ControlId unread = aurora::pad::control_for_ext_button(PAD_BUTTON_RIGHT_STICK);
    const auto uses = [](const std::shared_ptr<const aurora::binding::BindingSet>& set) {
        if (!set) return false;
        for (const auto& b : set->bindings)
            if (b.target == unread || b.scale == 0) continue;
            else if (const auto* g = b.input.control.get_if<aurora::binding::PhysicalInput::GamepadButton>(); g && g->button == SDL_GAMEPAD_BUTTON_RIGHT_STICK)
                return true;
        return false;
    };
    for (uint32_t p = 0; p < 4; ++p)
        if (aurora::pad::port_controller(p) == pad) return !uses(aurora::pad::binding_set(p));
    return !uses(aurora::pad::controller_binding_set(pad));
}

ImVec2 native(SDL_FPoint p) {
    const AuroraWindowSize ws = aurora_get_window_size();
    return ws.width && ws.height ? ImVec2(p.x * float(ws.native_fb_width) / float(ws.width), p.y * float(ws.native_fb_height) / float(ws.height)) : ImVec2(p.x, p.y);
}

void drag(float x) {
    for (const Spot& s : g_spots)
        if (s.row == g_drag) {
            const float at = std::clamp((x - s.left) / std::max(1.0f, s.right - s.left), 0.0f, 1.0f);
            set(kRows[s.row], std::to_string(int(std::lround(at * 100))));
        }
}

void pointer(const in::InputEvent::PointerChanged& e) {
    using Phase = in::InputEvent::PointerChanged::Phase;
    const ImVec2 p = native(e.position);
    if (e.phase == Phase::Up || e.phase == Phase::Cancel) g_drag = -1;
    if (g_drag >= 0) return drag(p.x);
    if (e.phase != Phase::Move && (e.phase != Phase::Down || (e.button != SDL_BUTTON_LEFT && e.button != 0))) return;
    if (e.phase == Phase::Move && e.delta.x == 0 && e.delta.y == 0) return;
    if (g_ask) {
        for (const Spot& s : g_answers) {
            if (p.x < s.a.x || p.x >= s.b.x || p.y < s.a.y || p.y >= s.b.y) continue;
            g_yes = &s == g_answers;
            if (e.phase == Phase::Down) answer();
            return;
        }
        return;
    }
    for (const Spot& s : g_spots) {
        if (p.x < s.a.x || p.x >= s.b.x || p.y < s.a.y || p.y >= s.b.y) continue;
        g_focus = s.row;
        if (e.phase == Phase::Down && (is_quit(kRows[s.row]) || is_heading(kRows[s.row]))) return step(1, true);
        if (e.phase != Phase::Down || p.x < s.left - s.beyond || p.x > s.right + s.beyond) return;
        if (is_volume(kRows[s.row])) g_drag = s.row, drag(p.x);
        else step(p.x < (s.left + s.right) * 0.5f ? -1 : 1, false);
        return;
    }
}

void finger(const in::InputEvent::PointerChanged& e) {
    using Phase = in::InputEvent::PointerChanged::Phase;
    const ImVec2 p = native(e.position);
    Finger& f = g_finger;
    if (e.phase == Phase::Down) {
        for (const Spot& s : g_spots)
            if (!g_ask && p.x >= s.a.x && p.x < s.b.x && p.y >= s.a.y && p.y < s.b.y) ffcc::played::input("touched: %s", kRows[s.row].label ? kRows[s.row].label : g_info[kRows[s.row].name].label.c_str());
        if (f.down) return;
        f = Finger{true, false, e.pointer, p, g_scroll, -1};
        for (const Spot& s : g_spots)
            if (!g_ask && is_volume(kRows[s.row]) && p.x >= s.left - s.beyond && p.x <= s.right + s.beyond && p.y >= s.a.y && p.y < s.b.y) f.slider = s.row;
        return;
    }
    if (!f.down || e.pointer != f.id) return;
    if (e.phase == Phase::Move) {
        const float dx = std::abs(p.x - f.from.x), dy = std::abs(p.y - f.from.y);
        if (!f.pulls && std::max(dx, dy) > float(aurora_get_window_size().native_fb_height) / 40.0f) {
            f.pulls = true;
            if (f.slider >= 0 && dx > dy) g_focus = g_drag = f.slider;
        }
        if (!f.pulls || g_ask) return;
        if (g_drag >= 0) return drag(p.x);
        g_pulled = true;
        g_scroll = f.scroll + f.from.y - p.y;   // compose keeps it within the list
        return;
    }
    f.down = false;
    const bool slid = g_drag >= 0;
    g_drag = -1;
    if (e.phase != Phase::Up || f.pulls || slid) return;
    if (p.x < g_sheet.a.x || p.x >= g_sheet.b.x || p.y < g_sheet.a.y || p.y >= g_sheet.b.y) return back("a tap beside it");
    g_pulled = true;
    in::InputEvent::PointerChanged tap = e;
    tap.phase = Phase::Down;
    pointer(tap);
    g_drag = -1;
}

Dir dir_of(SDL_Scancode s) {
    return s == SDL_SCANCODE_UP ? kUp : s == SDL_SCANCODE_DOWN ? kDown : s == SDL_SCANCODE_LEFT ? kLeft : s == SDL_SCANCODE_RIGHT ? kRight : kNone;
}
Dir dir_of(SDL_GamepadButton b) {
    return b == SDL_GAMEPAD_BUTTON_DPAD_UP ? kUp : b == SDL_GAMEPAD_BUTTON_DPAD_DOWN ? kDown : b == SDL_GAMEPAD_BUTTON_DPAD_LEFT ? kLeft
         : b == SDL_GAMEPAD_BUTTON_DPAD_RIGHT ? kRight : kNone;
}

in::EventResult on_input(const in::InputEvent& ev, void*) {
    using E = in::InputEvent;
    const auto result = [](bool ours) { return ours ? in::EventResult::Consume : in::EventResult::Pass; };
    if (g_open && port_closing()) return in::EventResult::Consume;   // nothing is left to choose
    if (ev.payload.is<E::SourceChanged>() || ev.payload.is<E::Cancelled>()) {
        g_held = kNone;
        g_click_at = 0;
        return in::EventResult::Pass;
    }
    if (const auto* k = ev.payload.get_if<E::KeyChanged>()) {
        if (k->scancode == g_key) {
            if (k->pressed && !k->repeat && (g_open || g_accept)) g_ask ? back("a key") : set_open(!g_open, "a key");
            return in::EventResult::Consume;
        }
        if (kPhone && (k->scancode == SDL_SCANCODE_AC_BACK || k->scancode == SDL_SCANCODE_MENU)) {   // Menu: the button on the screen (TouchControls.java)
            const char* by = k->scancode == SDL_SCANCODE_MENU ? "the button on the screen" : "Back";
            if (k->pressed && !k->repeat && g_open) back(by);
            else if (k->pressed && !k->repeat && g_accept) set_open(true, by);
            return in::EventResult::Consume;
        }
        if (!g_open) return in::EventResult::Pass;
        const Dir d = dir_of(k->scancode);
        if (d && k->pressed && !k->repeat) hold(d);
        if (d && !k->pressed) let_go(d);
        if (k->pressed && !k->repeat && (k->scancode == SDL_SCANCODE_RETURN || k->scancode == SDL_SCANCODE_SPACE)) press();
        if (k->pressed && !k->repeat && k->scancode == SDL_SCANCODE_ESCAPE) back("a key");
        return in::EventResult::Consume;
    }
    if (const auto* b = ev.payload.get_if<E::ButtonChanged>()) {
        if (b->button == SDL_GAMEPAD_BUTTON_RIGHT_STICK && !g_open) {   // opens when held (after_pump)
            if (!b->pressed && ev.source.id == g_click_by) g_click_at = 0;
            else if (b->pressed && g_accept && click_is_free(ev.source.id)) g_click_at = SDL_GetTicksNS(), g_click_by = ev.source.id;
            return in::EventResult::Pass;
        }
        if (!g_open) return in::EventResult::Pass;
        const Dir d = dir_of(b->button);
        if (d) b->pressed ? hold(d) : let_go(d);
        if (b->pressed && b->button == SDL_GAMEPAD_BUTTON_SOUTH) press();
        if (b->pressed && b->button == SDL_GAMEPAD_BUTTON_EAST) back("a controller");
        if (b->pressed && b->button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) set_open(false, "a controller");
        return in::EventResult::Consume;
    }
    if (!g_open) return in::EventResult::Pass;
    if (const auto* a = ev.payload.get_if<E::AxisChanged>(); a && (a->axis == SDL_GAMEPAD_AXIS_LEFTX || a->axis == SDL_GAMEPAD_AXIS_LEFTY)) {
        const bool y = a->axis == SDL_GAMEPAD_AXIS_LEFTY;
        Dir& was = g_stick[y];
        const float v = a->value, on = was ? 0.4f : 0.6f;
        const Dir now = v > on ? (y ? kDown : kRight) : v < -on ? (y ? kUp : kLeft) : kNone;
        if (now != was) {
            if (was) let_go(was);
            was = now;
            if (now) hold(now);
        }
    } else if (const auto* p = ev.payload.get_if<E::PointerChanged>()) {
        ev.source.kind == in::InputSource::Kind::Touch ? finger(*p) : pointer(*p);
    } else if (const auto* s = ev.payload.get_if<E::Scroll>()) {
        if (s->delta.y != 0 && !g_ask) move(s->delta.y > 0 ? 1 : -1, false);   // positive: down
    }
    return result(g_open);
}

bool anything_held() {
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    bool any = false;
    for (int i = 0; ids && i < n && !any; ++i) {
        const in::SourceId s = in::source_for_gamepad(ids[i]);
        for (int b = SDL_GAMEPAD_BUTTON_SOUTH; s && b <= SDL_GAMEPAD_BUTTON_DPAD_RIGHT && !any; ++b) any = in::raw_button_pressed(s, SDL_GamepadButton(b));
    }
    SDL_free(ids);
    return any;
}

// ---- the script (checks) -----------------------------------------------------------------------------
struct Entry {
    long long row;
    std::vector<std::string> steps;
};
std::vector<Entry> g_script;
size_t g_entry = 0, g_step = 0;
int g_wait = 0;
long long g_shots = -1;

std::vector<std::string> split(const std::string& s, char c) {
    std::vector<std::string> out;
    for (size_t a = 0; a <= s.size();) {
        const size_t b = std::min(s.find(c, a), s.size());
        if (b > a) out.push_back(s.substr(a, b - a));
        a = b + 1;
    }
    return out;
}

bool words(const std::vector<std::string>& w, const std::string& s) {
    SDL_Window* win = aurora_get_window();
    const auto num = [&](size_t i) { return i < w.size() ? float(std::atof(w[i].c_str())) : 0.0f; };
    if (w[0] == "pad") return ffcc::gbapads::test_action(s.c_str() + 4);
    if (w[0] == "close") {   // as the X does: the window's own message
#ifdef _WIN32
        void* h = win ? SDL_GetPointerProperty(SDL_GetWindowProperties(win), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr) : nullptr;
        if (h) return PostMessageA(static_cast<HWND>(h), WM_CLOSE, 0, 0);
#endif
        if (!SDL_WasInit(SDL_INIT_EVENTS)) SDL_InitSubSystem(SDL_INIT_EVENTS);
        SDL_Event c;   // no window of the system's (headless): what SDL makes of it
        std::memset(&c, 0, sizeof c);
        c.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
        c.window.windowID = SDL_GetWindowID(win);
        SDL_PushEvent(&c);
        c.type = SDL_EVENT_QUIT;
        return SDL_PushEvent(&c);
    }
    if (w[0] == "size") return win && SDL_SetWindowSize(win, int(num(1)), int(num(2)));
    if (w[0] != "mouse") return false;
    static ImVec2 last;
    SDL_Event ev;
    std::memset(&ev, 0, sizeof ev);
    ev.common.timestamp = SDL_GetTicksNS();
    if (w[1] == "wheel") {
        ev.type = SDL_EVENT_MOUSE_WHEEL;
        ev.wheel.windowID = SDL_GetWindowID(win);
        ev.wheel.y = num(2);
    } else if (w[1] == "move") {
        ev.type = SDL_EVENT_MOUSE_MOTION;
        ev.motion.windowID = SDL_GetWindowID(win);
        ev.motion.x = num(2), ev.motion.y = num(3);
        ev.motion.xrel = ev.motion.x - last.x, ev.motion.yrel = ev.motion.y - last.y;
        last = ImVec2(ev.motion.x, ev.motion.y);
    } else {
        const bool down = w[1] == "down";
        if (!down && w[1] != "up") return false;
        ev.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        ev.button.windowID = SDL_GetWindowID(win);
        ev.button.button = SDL_BUTTON_LEFT;
        ev.button.down = down;
        ev.button.x = num(2), ev.button.y = num(3);
    }
    SDL_PushEvent(&ev);
    return true;
}

void script(long long row) {
    if (g_entry >= g_script.size() || g_script[g_entry].row > row) return;
    if (g_wait > 0 && --g_wait > 0 && (g_shots < 0 || ffcc::shot::taken() <= g_shots)) return;
    g_wait = 0, g_shots = -1;
    const Entry& e = g_script[g_entry];
    if (g_step >= e.steps.size()) {
        ++g_entry, g_step = 0;
        return;
    }
    std::string s = e.steps[g_step++];
    if (const auto w = split(s, ' '); w.size() > 1 || s == "close") {
        if (!words(w, s)) ffcc::status::push("options_menu_script_unknown", s.c_str());
        return;
    }
    const char half = s[0] == '+' || s[0] == '-' ? s[0] : 0;
    if (half) s.erase(0, 1);
    if (s.compare(0, 5, "wait:") == 0) {
        g_wait = std::atoi(s.c_str() + 5) + 1;
    } else if (s.compare(0, 6, "sleep:") == 0) {
        SDL_Delay(Uint32(std::max(0, std::atoi(s.c_str() + 6))));
    } else if (s == "shot") {
        g_shots = ffcc::shot::taken(), g_wait = 120;
        ffcc::shot::request();
    } else {
        const SDL_Scancode code = SDL_GetScancodeFromName(s.c_str());
        if (code == SDL_SCANCODE_UNKNOWN) return ffcc::status::push("options_menu_script_unknown", s.c_str());
        if (!SDL_WasInit(SDL_INIT_EVENTS)) SDL_InitSubSystem(SDL_INIT_EVENTS);
        for (const bool down : {true, false}) {
            if (half && down != (half == '+')) continue;
            SDL_Event ev;
            std::memset(&ev, 0, sizeof ev);
            ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            ev.key.timestamp = SDL_GetTicksNS();
            ev.key.scancode = code;
            ev.key.down = down;
            SDL_PushEvent(&ev);
        }
    }
}

// ---- the picture -------------------------------------------------------------------------------------
float scale(float high) { return std::clamp(high / 720.0f * (kPhone ? 1.5f : 1.0f), 0.75f, 4.0f); }

void init_imgui(const AuroraWindowSize* size) {
    if (g_prev) g_prev(size);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    if (io.Fonts->Fonts.empty()) io.Fonts->AddFontDefault();   // first, so it stays the other overlays'
#ifdef _WIN32
    char dir[MAX_PATH] = {};
    const UINT n = GetWindowsDirectoryA(dir, MAX_PATH);
    const std::string font = n && n < MAX_PATH ? std::string(dir) + "\\Fonts\\segoeui.ttf" : "";
#elif defined(__ANDROID__)
    const std::string font = "/system/fonts/Roboto-Regular.ttf";
#else
    const std::string font = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
#endif
    FILE* f = font.empty() ? nullptr : std::fopen(font.c_str(), "rb");
    if (!f) return;
    std::fclose(f);
    g_font_at = size && size->native_fb_height ? float(size->native_fb_height) : 720.0f;
    const float s = scale(g_font_at);
    g_font = io.Fonts->AddFontFromFileTTF(font.c_str(), std::round(18.0f * s));
    g_small = io.Fonts->AddFontFromFileTTF(font.c_str(), std::round(14.0f * s));
}

void arrow(ImDrawList* dl, ImVec2 c, float r, bool right, ImU32 col) {
    const float d = right ? r : -r;
    dl->AddTriangleFilled(ImVec2(c.x - d * 0.5f, c.y - r), ImVec2(c.x - d * 0.5f, c.y + r), ImVec2(c.x + d * 0.7f, c.y), col);
}

}  // namespace

void configure(AuroraConfig& config) {
    const std::string& v = ffcc::options::get("options_menu");
    if (v == "off") return;
    g_key = SDL_GetScancodeFromName(v.c_str());
    ffcc::status::set("options_menu_key", v.c_str());
    g_prev = config.imGuiInitCallback;
    config.imGuiInitCallback = &init_imgui;
}

void init(const std::string& user, const char* disc, void (*apply)(const char* name)) {
    if (g_key == SDL_SCANCODE_UNKNOWN) return;
    g_user = user;
    g_disc = disc ? disc : "";
    g_apply = apply;
    g_layout = ffcc::options::get("controls_layout");
    for (const auto& o : ffcc::options::registry()) g_info[o.name] = o;
    in::LayerDescriptor d;
    d.label = "options menu";
    d.priority = 150;   // under ImGui's, over the game's
    d.onEvent = &on_input;
    d.capturesSource = [](const in::InputSource&, void*) { return g_open; };
    d.pointerMode = [](void*) { return g_open ? in::PointerMode::Visible : in::PointerMode::None; };
    g_layer = in::register_layer(d);
    if (const char* s = env("FFCC_OPTIONS_MENU_SCRIPT"))
        for (const std::string& e : split(s, ';'))
            if (const size_t c = e.find(':'); c != std::string::npos) g_script.push_back({std::atoll(e.c_str()), split(e.substr(c + 1), ',')});
}

void before_pump(long long row) {
    if (g_key == SDL_SCANCODE_UNKNOWN) return;
    g_accept = true;
    script(row);
}

void after_pump() {
    if (g_key == SDL_SCANCODE_UNKNOWN) return;
    g_accept = false;
    const uint64_t now = SDL_GetTicksNS();
    if (!g_open && g_click_at && now - g_click_at >= kHold) set_open(true, "a controller");
    if (g_open && g_held && now >= g_again && !port_closing()) {
        g_again = now + kThen;
        act(g_held, false);
    }
    if (const std::string to = ffcc::options::get("controls_layout"); to != g_layout) {   // input.json and settings.ini together
        ffcc::gbapads::set_layout(g_user, g_layout, to);
        g_layout = to;
        save();
    }
    if (g_dirty && now - g_dirty_at > 500 * kMs) save();
    if (g_raw && !g_open && !anything_held()) g_raw = false;
}

bool open() { return g_open; }

bool paused() {
    if (!g_open || ffcc::net::active() || port_closing()) {
        port_audio_set_held(0);
        return false;
    }
    port_audio_set_held(1);   // the frames drawn for a change (g_redraw) too: a few of them sounded like static
    static uint32_t w = 0, h = 0;
    if (const AuroraWindowSize ws = aurora_get_window_size(); ws.native_fb_width != w || ws.native_fb_height != h) {
        w = ws.native_fb_width, h = ws.native_fb_height;
        g_redraw = 4;   // a new size: the last picture was drawn for the old one
    }
    if (g_redraw > 0) {
        --g_redraw;
        return false;
    }
    return true;
}

bool holds_raw() { return g_open || g_raw; }

void compose() {
    if (!g_open) return;
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) return;
    const AuroraWindowSize ws = aurora_get_window_size();
    if (!ws.native_fb_width || !ws.native_fb_height) return;
    ImFont *font = g_font ? g_font : ImGui::GetFont(), *small = g_small ? g_small : font;
    const float s = scale(float(ws.native_fb_height));
    const auto px = [s](float v) { return std::round(v * s); };
    const auto ink = [](const ImVec4& c, float a = 1) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, a)); };
    const uint64_t t0 = SDL_GetTicksNS();
    ffcc::skin::open_in_game(g_disc.c_str(), s);
    static bool timed = false;
    if (!timed) timed = true, ffcc::status::set("options_menu_art_us", static_cast<long long>((SDL_GetTicksNS() - t0) / 1000));

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float high = float(ws.native_fb_height), wide = std::min(px(kPhone ? 570 : 520), float(ws.native_fb_width) - px(24));
    // a finger's row: Android's 48 dp, about 9 mm on any screen
    const float finger = kPhone ? std::round(48 * std::max(1.0f, SDL_GetWindowDisplayScale(aurora_get_window()))) : 0;
    SDL_Rect safe{};
    if (kPhone) SDL_GetWindowSafeArea(aurora_get_window(), &safe);   // the camera's hole
    const float edge = px(kPhone ? 8 : 20);
    const ImVec2 a(edge + native(SDL_FPoint{float(safe.x), 0}).x, edge);
    ImVec2 b(a.x + wide, high - edge);
    const float x0 = a.x + px(38), x1 = b.x - px(36), bh = std::max(px(28), finger);   // bh: Quit, Cancel
    const float foot = kPhone && g_ask ? px(40) + bh : px(66);
    const float top = a.y + px(34), rh = kPhone ? std::max(px(36), finger) : px(29), fs = px(18), ss = px(14);
    const float v0 = x0 + px(176), v1 = v0 + px(kPhone ? 220 : 150);   // the value's column
    const float ar = px(kPhone ? 11 : 6), inset = px(kPhone ? 20 : 7), beyond = px(kPhone ? 14 : 0);   // an arrow, and how far in it is

    // scrolled so that the chosen row is in sight, with its heading or a neighbour
    const auto tall = [&](const Row& r) { return r.name || r.label ? rh : px(15); };
    float y = 0, at = 0, next = 0;
    for (int i = 0; i < kCount; ++i) {
        if (!listed(i)) continue;
        if (i == g_focus) at = y;
        y += tall(kRows[i]);
        if (i > g_focus && choosable(i) && !next) next = y - at - rh;   // up to the next row's end: a line may be between
    }
    b.y = std::min(b.y, top + y + foot + px(32));   // as high as what is unfolded, up to the whole picture
    const float bottom = b.y - px(32) - foot;
    g_sheet = {0, a, b, 0, 0};
    ffcc::skin::panel(dl, a, b);
    if (kPhone) {
        const ImVec2 c(b.x + px(26), a.y + px(24));
        const float r = px(6);
        dl->AddCircleFilled(c, px(18), ink(ffcc::skin::rgb(0xFFF6DC), 0.9f), 32);
        dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), ink(ffcc::skin::kInk), px(2));
        dl->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), ink(ffcc::skin::kInk), px(2));
    }
    const float view = bottom - top, most = std::max(0.0f, y - view);
    if (!g_pulled) g_scroll = std::clamp(g_scroll, std::max(0.0f, at + rh + std::max(next, rh) - view), std::max(0.0f, at - rh));
    g_scroll = std::clamp(g_scroll, 0.0f, most);

    const float in = px(kPhone ? 24 : 20);   // the arrow of a heading, and as far in the rows under it
    g_spots.clear();
    dl->PushClipRect(ImVec2(a.x, top), ImVec2(b.x, bottom), true);
    y = top - g_scroll;
    for (int i = 0; i < kCount; ++i) {
        const Row& r = kRows[i];
        if (!listed(i)) continue;
        const float h = tall(r), ty = y + (h - fs) * 0.5f - px(2), cy = y + h * 0.5f;
        if (y + h > top && y < bottom) {
            if (!r.name) {
                float w = 0;
                if (r.label) {
                    if (i == g_focus && !g_ask && !port_closing())
                        dl->AddRectFilled(ImVec2(x0 - px(6), y), ImVec2(x1 + px(2), y + rh), ink(ffcc::skin::rgb(0xFFF6DC), 0.62f), px(4));
                    const float fr = px(kPhone ? 8 : 6);
                    const ImVec2 c(x0 + px(4) + fr, cy);
                    if (g_unfolded[i]) dl->AddTriangleFilled(ImVec2(c.x - fr, c.y - fr * 0.5f), ImVec2(c.x + fr, c.y - fr * 0.5f), ImVec2(c.x, c.y + fr * 0.7f), ink(ffcc::skin::kTitle));
                    else arrow(dl, c, fr, true, ink(ffcc::skin::kTitle));
                    dl->AddText(font, fs, ImVec2(x0 + px(4) + in, ty), ink(ffcc::skin::kTitle), r.label);
                    w = px(4) + in + font->CalcTextSizeA(fs, FLT_MAX, 0, r.label).x + px(10);
                    g_spots.push_back({i, ImVec2(x0 - px(6), std::max(y, top)), ImVec2(x1 + px(2), std::min(y + rh, bottom)), v0, v1});
                }
                const float ly = r.label ? cy + px(1) : y + std::round(h * 0.5f);
                dl->AddLine(ImVec2(x0 + w, ly), ImVec2(x1, ly), ink(ffcc::skin::rgb(0x7B5C2C), 0.55f), std::max(1.0f, px(1)));
            } else if (is_quit(r)) {
                if (i == g_focus && !g_ask && !port_closing())
                    dl->AddRectFilled(ImVec2(x0 - px(6), y), ImVec2(x1 + px(2), y + rh), ink(ffcc::skin::rgb(0xFFF6DC), 0.62f), px(4));
                dl->AddText(font, fs, ImVec2(x0 + px(4), ty), ink(ffcc::skin::kInk), r.label);
                g_spots.push_back({i, ImVec2(x0 - px(6), std::max(y, top)), ImVec2(x1 + px(2), std::min(y + rh, bottom)), v0, v1});
            } else {
                const bool on = i == g_focus;
                if (on) dl->AddRectFilled(ImVec2(x0 - px(6), y), ImVec2(x1 + px(2), y + rh), ink(ffcc::skin::rgb(0xFFF6DC), 0.62f), px(4));
                const ImU32 text = ink(ffcc::skin::kInk, idle(r) ? 0.45f : 1.0f);
                dl->AddText(font, fs, ImVec2(x0 + px(4) + in, ty), text, g_info[r.name].label.c_str());
                const std::string v = shown_value(r);
                if (!std::strcmp(r.name, "volume")) {
                    const float gy = kPhone ? std::round((rh - px(30)) * 0.5f) : px(3);
                    ffcc::skin::groove(dl, ImVec2(v0, y + gy), ImVec2(v1, y + rh - gy), float(std::atoi(v.c_str())) / 100.0f, on);
                    dl->AddText(font, fs, ImVec2(v1 + px(10), ty), ink(ffcc::skin::kInk), (v + "%").c_str());
                } else {
                    const auto vals = values_for(r);
                    const std::string at = value_of(r);
                    const float w = font->CalcTextSizeA(fs, FLT_MAX, 0, v.c_str()).x, side = px(kPhone ? 33 : 15), room = v1 - v0 - 2 * side;
                    dl->PushClipRect(ImVec2(v0 + side, y), ImVec2(v1 - side, y + rh), true);   // a pack's name may be long
                    dl->AddText(font, fs, ImVec2(std::round((v0 + v1 - std::min(w, room)) * 0.5f), ty), text, v.c_str());
                    dl->PopClipRect();
                    if ((on || kPhone) && !idle(r)) {
                        if (vals.empty() || at != vals.front()) arrow(dl, ImVec2(v0 + inset, cy), ar, false, ink(ffcc::skin::kTitle));
                        if (vals.empty() || at != vals.back()) arrow(dl, ImVec2(v1 - inset, cy), ar, true, ink(ffcc::skin::kTitle));
                    }
                }
                if (r.when == kNextStart && !idle(r)) {
                    constexpr const char* kLater = "next start";
                    const float w = small->CalcTextSizeA(ss, FLT_MAX, 0, kLater).x;
                    dl->AddText(small, ss, ImVec2(x1 - w - px(4), y + (rh - ss) * 0.5f - px(1)), ink(ffcc::skin::kDim), kLater);
                }
                g_spots.push_back({i, ImVec2(x0 - px(6), std::max(y, top)), ImVec2(x1 + px(2), std::min(y + rh, bottom)), v0, v1, beyond});
            }
        }
        y += h;
    }
    dl->PopClipRect();
    for (size_t i = 1; i < g_spots.size(); ++i)   // a check's: a click must not land on the neighbour (tools/port/card_tests.py)
        ffcc::status::count("options_menu", g_spots[i].a.y < g_spots[i - 1].b.y ? "rows_overlap" : "rows_apart");
    if (most > 0) {   // how far down the list is
        const float tx = x1 + px(5), h = view * view / (view + most), ty = top + (view - h) * g_scroll / most;
        dl->AddRectFilled(ImVec2(tx, ty), ImVec2(tx + px(4), ty + h), ink(ffcc::skin::kTitle, 0.75f), px(2));
    }
    if (const bool closing = port_closing(); g_ask || closing) {
        dl->AddText(font, fs, ImVec2(x0 + px(4), bottom + px(5)), ink(ffcc::skin::kInk),
                    closing ? "Waiting for the save to finish."
                    : ffcc::net::quit_ends_game() ? "Quit? This ends the game for everyone."
                    : ffcc::net::host_saves() ? "Quit? Progress since the host's last save is lost." : "Quit? Progress since your last save is lost.");
        for (int i = 0; i < 2 && !closing; ++i) {
            const char* t = i ? "Cancel" : "Quit";
            const float bw = px(kPhone ? 160 : 110);
            const ImVec2 q(x0 + px(4) + float(i) * (bw + px(12)), bottom + px(34)), z(q.x + bw, q.y + bh);
            const bool on = g_yes == !i;
            if (on) dl->AddRectFilled(q, z, ink(ffcc::skin::rgb(0xFFF6DC), 0.62f), px(4));
            dl->AddRect(q, z, ink(on ? ffcc::skin::kTitle : ffcc::skin::rgb(0x7B5C2C), on ? 1.0f : 0.8f), px(4), 0, std::max(1.0f, px(1)));
            const float w = font->CalcTextSizeA(fs, FLT_MAX, 0, t).x;
            dl->AddText(font, fs, ImVec2(std::round((q.x + z.x - w) * 0.5f), q.y + (bh - fs) * 0.5f - px(2)), ink(ffcc::skin::kInk), t);
            g_answers[i] = {i, q, z, 0, 0};
        }
    } else if (const Row& r = kRows[g_focus]; r.name && !is_quit(r) && !is_volume(r)) {
        const ffcc::options::Info& o = g_info[r.name];
        std::string d = ffcc::options::is_experimental(o, value_of(r)) ? "Experimental. " + o.desc : o.desc;
        if (idle(r)) d = "No texture pack found. Put one made for Dolphin in the game's user/textures folder";
        else if (is_packs(r) && value_of(r) != "off") d = shown_value(r) + ". " + d;   // the whole name: the column is narrow
        if (!std::strcmp(r.name, "controls_layout")) d += kPhone ? ". The buttons on the screen stay as they are" : ". Single buttons: the launcher's Controls page";
        dl->PushClipRect(ImVec2(x0, bottom), ImVec2(x1, b.y - px(26)), true);
        dl->AddText(small, ss, ImVec2(x0 + px(4), bottom + px(8)), ink(ffcc::skin::kDim), d.c_str(), nullptr, x1 - x0 - px(8));
        dl->PopClipRect();
    }
    ffcc::status::count("options_menu", "presents");
}

}  // namespace ffcc::optmenu
