// See controls_page.h.
#define _CRT_SECURE_NO_WARNINGS
#include "controls_page.h"

#include <SDL3/SDL.h>
#include <aurora/pad.hpp>
#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <optional>
#include <tuple>
#include <vector>

#include "../options.h"
#include "../phone.h"
#include "../runtime/pad_defaults.h"
#include "gbapreview.h"
#include "skin.h"

// Aurora's own hooks for a controller that came or went (lib/gamepad.hpp, lib/input/sdl_input.hpp): its window calls
// them from SDL's events, and the launcher has no Aurora window
namespace aurora::gamepad {
SDL_JoystickID add_controller(SDL_JoystickID which) noexcept;
void remove_controller(Uint32 instance) noexcept;
}  // namespace aurora::gamepad
namespace aurora::input::sdl {
void gamepad_added(SDL_JoystickID joystick) noexcept;
void gamepad_removed(SDL_JoystickID joystick) noexcept;
}  // namespace aurora::input::sdl

namespace ffcc::controls_page {
namespace {

namespace pad = aurora::pad;
using aurora::binding::Binding;
using aurora::binding::ControlId;
using aurora::binding::PhysicalInput;
using aurora::input::SourceId;
using Axis = PhysicalInput::GamepadAxis;
using Target = pad::ProfileTarget;

const ImVec4 kDim = ffcc::skin::kDim, kWarn = ffcc::skin::kWarn, kGold = ffcc::skin::kTitle;

// One control of the game's. A stick's direction is half of an axis control: the bindings whose scale has its sign. L and R
// are a click and a pull (two controls): one binding drives both. The port's own actions (pad_defaults.h) have no control
// of a GameCube's. `label` is the GameCube's button, which the game's own prompts name. The page is about what it does: in single player, in multiplayer (nullptr: the same), and in short for the picture
// (nullptr: as in single player). B and X are one key of a GBA's, but in single player X is Mog's.
// The menu's two buttons are one action: gba_pads.cpp makes either open it in both modes.
struct Row {
    const char* id;
    const char* label;
    const char* single;
    const char* multi;
    const char* brief;
    ControlId pad::Controls::*control;
    ControlId pad::Controls::*pull;
    float sign;
    int action = -1;   // pads::action()
    ControlId pad::Controls::*also = nullptr;   // a second control of the same action: the menu is a GameCube's Y and a GBA's Select (Z)
};
using C = pad::Controls;
const char kUnused[] = "Not used";
const Row kRows[] = {
    {"a", "A", "Use, talk, confirm", nullptr, nullptr, &C::a, nullptr, 0},
    {"b", "B", "Pick up, cancel", nullptr, nullptr, &C::b, nullptr, 0},
    {"x", "X", "Mog", "Pick up, cancel", nullptr, &C::x, nullptr, 0},
    {"y", "Y", "Menu", nullptr, nullptr, &C::y, nullptr, 0, -1, &C::z},
    {"l", "L", "Previous command", nullptr, nullptr, &C::l, &C::triggerL, 0},
    {"r", "R", "Next command", nullptr, nullptr, &C::r, &C::triggerR, 0},
    {"start", "START", "Pause", nullptr, nullptr, &C::start, nullptr, 0},
    {"up", "D-pad up", "Move up", nullptr, nullptr, &C::up, nullptr, 0},
    {"down", "D-pad down", "Move down", nullptr, nullptr, &C::down, nullptr, 0},
    {"left", "D-pad left", "Move left", nullptr, nullptr, &C::left, nullptr, 0},
    {"right", "D-pad right", "Move right", nullptr, nullptr, &C::right, nullptr, 0},
    {"stick_up", "Stick up", "Move up", nullptr, nullptr, &C::leftY, nullptr, 1},
    {"stick_down", "Stick down", "Move down", nullptr, nullptr, &C::leftY, nullptr, -1},
    {"stick_left", "Stick left", "Move left", nullptr, nullptr, &C::leftX, nullptr, -1},
    {"stick_right", "Stick right", "Move right", nullptr, nullptr, &C::leftX, nullptr, 1},
    {"c_up", "C-stick up", kUnused, nullptr, nullptr, &C::rightY, nullptr, 1},
    {"c_down", "C-stick down", kUnused, nullptr, nullptr, &C::rightY, nullptr, -1},
    {"c_left", "C-stick left", kUnused, nullptr, nullptr, &C::rightX, nullptr, -1},
    {"c_right", "C-stick right", kUnused, nullptr, nullptr, &C::rightX, nullptr, 1},
    {"map", "", kUnused, "Show, hide the map", "Show, hide map", nullptr, nullptr, 0, ffcc::pads::kMapAction},
    {"command1", "", "Command 1: Attack", nullptr, nullptr, nullptr, nullptr, 0, 1},
    {"command2", "", "Command 2: Defend", nullptr, nullptr, nullptr, nullptr, 0, 2},
    {"command3", "", "Command 3", nullptr, nullptr, nullptr, nullptr, 0, 3},
    {"command4", "", "Command 4", nullptr, nullptr, nullptr, nullptr, 0, 4},
    {"command5", "", "Command 5", nullptr, nullptr, nullptr, nullptr, 0, 5},
    {"command6", "", "Command 6", nullptr, nullptr, nullptr, nullptr, 0, 6},
    {"command7", "", "Command 7", nullptr, nullptr, nullptr, nullptr, 0, 7},
    {"command8", "", "Command 8", nullptr, nullptr, nullptr, nullptr, 0, 8},
};
const char* brief(const Row& r) { return r.brief ? r.brief : r.single; }
const Row* row_named(const std::string& id) {
    for (const Row& r : kRows)
        if (id == r.id) return &r;
    return nullptr;
}

// the D-pad's direction beside the stick's: the same action
const Row* twin(const Row& r) {
    if (std::string(r.id).starts_with("stick_")) return row_named(r.id + 6);
    return row_named(std::string("stick_") + r.id);
}

// One input of the controller in the picture: a button, or an axis' direction (dir 0: a trigger's pull). x, y, r: its place
// on the picture, in units of a pad 280 wide, from its middle. The first half are the lines at its left.
struct Part {
    const char* id;
    float x, y, r;
    SDL_GamepadButton button;
    SDL_GamepadAxis axis = SDL_GAMEPAD_AXIS_INVALID;
    int dir = 0;
};
constexpr float kLsX = -78, kLsY = -14, kRsX = 40, kRsY = 24, kDpX = -40, kDpY = 24;
constexpr SDL_GamepadButton kNoButton = SDL_GAMEPAD_BUTTON_INVALID;
const Part kParts[] = {
    {"lt", -84, -84, 16, kNoButton, SDL_GAMEPAD_AXIS_LEFT_TRIGGER},
    {"lb", -84, -65, 12, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
    {"back", -20, -26, 7, SDL_GAMEPAD_BUTTON_BACK},
    {"ls_up", kLsX, kLsY - 17, 8, kNoButton, SDL_GAMEPAD_AXIS_LEFTY, -1},
    {"ls_down", kLsX, kLsY + 17, 8, kNoButton, SDL_GAMEPAD_AXIS_LEFTY, 1},
    {"ls_left", kLsX - 17, kLsY, 8, kNoButton, SDL_GAMEPAD_AXIS_LEFTX, -1},
    {"ls_right", kLsX + 17, kLsY, 8, kNoButton, SDL_GAMEPAD_AXIS_LEFTX, 1},
    {"ls_click", kLsX, kLsY, 8, SDL_GAMEPAD_BUTTON_LEFT_STICK},
    {"d_up", kDpX, kDpY - 12, 7, SDL_GAMEPAD_BUTTON_DPAD_UP},
    {"d_down", kDpX, kDpY + 12, 7, SDL_GAMEPAD_BUTTON_DPAD_DOWN},
    {"d_left", kDpX - 12, kDpY, 7, SDL_GAMEPAD_BUTTON_DPAD_LEFT},
    {"d_right", kDpX + 12, kDpY, 7, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
    {"rt", 84, -84, 16, kNoButton, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER},
    {"rb", 84, -65, 12, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
    {"start", 20, -26, 7, SDL_GAMEPAD_BUTTON_START},
    {"north", 78, -34, 10, SDL_GAMEPAD_BUTTON_NORTH},
    {"west", 58, -14, 10, SDL_GAMEPAD_BUTTON_WEST},
    {"east", 98, -14, 10, SDL_GAMEPAD_BUTTON_EAST},
    {"south", 78, 6, 10, SDL_GAMEPAD_BUTTON_SOUTH},
    {"rs_up", kRsX, kRsY - 15, 7, kNoButton, SDL_GAMEPAD_AXIS_RIGHTY, -1},
    {"rs_down", kRsX, kRsY + 15, 7, kNoButton, SDL_GAMEPAD_AXIS_RIGHTY, 1},
    {"rs_left", kRsX - 15, kRsY, 7, kNoButton, SDL_GAMEPAD_AXIS_RIGHTX, -1},
    {"rs_right", kRsX + 15, kRsY, 7, kNoButton, SDL_GAMEPAD_AXIS_RIGHTX, 1},
    {"rs_click", kRsX, kRsY, 7, SDL_GAMEPAD_BUTTON_RIGHT_STICK},
};
constexpr int kPartCount = int(std::size(kParts)), kSide = kPartCount / 2;

struct Page {
    bool opened = false, loaded = false;
    int player = 0;
    std::string dir, message;
    int view = -1;            // 0 the picture, 1 the list; -1: the picture when the player has a controller
    // a button waiting for its press
    const Row* wait = nullptr;
    bool wait_key = false;
    bool wait_add = false;    // beside what it has, not instead of it
    bool wait_move = false;   // picked in the picture, where the stick's and the D-pad's directions are one action
    SDL_JoystickID wait_pad = 0;
    bool rested[SDL_GAMEPAD_AXIS_COUNT] = {};   // the axis has been near its rest since the wait began
    std::string (*option)(const std::string&) = nullptr;
    void (*set_option)(const std::string&, const std::string&) = nullptr;
    std::vector<SDL_Joystick*> virtuals;        // the test script's
};
Page g;

ControlId id_of(ControlId C::*m) { return pad::controls().*m; }
ControlId id_of(const Row& r) { return r.action >= 0 ? ffcc::pads::action(r.action) : id_of(r.control); }
Target key_target() { return Target::keyboard(uint32_t(g.player)); }
SourceId player_pad() { return pad::port_controller(uint32_t(g.player)); }

// ---- the file ----------------------------------------------------------------------------------------
// Players 2-4 are "none" in Aurora's file until multiplayer gives them a controller by itself (gba_pads.cpp init), and
// single player must keep seeing one pad: here they read as Automatic, and are written as "none" again. Player 1 is
// "none" only when another player took their controller: automatic again too, or single player would have no pad
void automatic_ports() {
    for (uint32_t p = 0; p < 4; ++p)
        if (pad::port_preference(p).state == pad::PortAssignment::None) pad::set_port_auto(p);
}

void save() {
    if (const char* plant = std::getenv("FFCC_LAUNCHER_PLANT"); plant && !std::strcmp(plant, "controls_nosave")) return;
    for (uint32_t p = 1; p < 4; ++p)
        if (pad::port_preference(p).state == pad::PortAssignment::Auto) pad::clear_port(p);
    const bool ok = pad::save_profiles();
    automatic_ports();
    if (!ok) g.message = "The controls could not be written to " + g.dir + "/input.json.";
}

void load() {
    g.loaded = pad::load_profiles(std::filesystem::path(reinterpret_cast<const char8_t*>(g.dir.c_str())));
    if (g.loaded) automatic_ports();
}

bool enhanced() { return g.option && g.option("controls_layout") == "enhanced"; }

void open(const Host& h) {
    g.option = h.option;
    g.set_option = h.set_option;
    if (g.opened) return;
    g.opened = true;
    g.dir = h.user_dir;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) SDL_Log("[launcher] controllers: %s", SDL_GetError());
    ffcc::pads::set_controller_defaults(enhanced());
    ffcc::pads::set_keyboard_defaults(0);
    ffcc::pads::set_keyboard_defaults(1);
    load();
    // connected() may have started SDL's controllers long ago, their events gone by: each one is announced (once) again
    SDL_FlushEvent(SDL_EVENT_GAMEPAD_ADDED);
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; ++i) {
        SDL_Event e;
        std::memset(&e, 0, sizeof e);
        e.type = SDL_EVENT_GAMEPAD_ADDED;
        e.gdevice.which = ids[i];
        SDL_PushEvent(&e);
    }
    SDL_free(ids);
}

// ---- bindings ----------------------------------------------------------------------------------------
bool same(const PhysicalInput& a, const PhysicalInput& b) { return aurora::binding::same_input(a, b); }

bool trigger(const Axis& a) { return a.axis >= SDL_GAMEPAD_AXIS_LEFT_TRIGGER; }

// an axis control's list with a whole-stick binding as its two halves, so a direction can change alone (a trigger has
// one direction: it stays whole, as Aurora's defaults have it)
std::vector<Binding> halves(std::vector<Binding> in) {
    std::vector<Binding> out;
    for (Binding& b : in) {
        const Axis* a = b.input.control.get_if<Axis>();
        if (!a || trigger(*a) || a->direction != Axis::Direction::Full) {
            out.push_back(std::move(b));
            continue;
        }
        const SDL_GamepadAxis axis = a->axis;   // before b's own input changes under it
        Binding neg = b;
        b.input.control = Axis{axis, Axis::Direction::Positive};
        neg.input.control = Axis{axis, Axis::Direction::Negative};
        neg.scale = -neg.scale;
        out.push_back(std::move(b));
        out.push_back(std::move(neg));
    }
    return out;
}

// a control's, but the layouts' "none" (pad_defaults.cpp: a binding with no scale)
std::vector<Binding> bindings_of(Target t, ControlId c) {
    std::vector<Binding> list = pad::bindings_for_control(t, c);
    std::erase_if(list, [](const Binding& b) { return b.scale == 0; });
    return list;
}

// one of the port's own actions has it: Z then does without (pad_defaults.h z_input_taken)
bool action_has(Target t, const PhysicalInput& in) {
    for (int i = ffcc::pads::kMapAction; i <= ffcc::pads::kCommands; ++i)
        for (const Binding& b : bindings_of(t, ffcc::pads::action(i)))
            if (same(b.input, in)) return true;
    return false;
}

std::vector<Binding> bound(Target t, const Row& r) {
    std::vector<Binding> list = bindings_of(t, id_of(r));
    if (r.sign != 0) {
        list = halves(std::move(list));
        std::erase_if(list, [&](const Binding& b) { return b.scale * r.sign <= 0; });
    } else if (r.pull) {   // L and R: the click's own, else the pull it is made from
        if (list.empty()) list = bindings_of(t, id_of(r.pull));
    }
    if (r.also)
        for (Binding& b : bindings_of(t, id_of(r.also)))
            if (!action_has(t, b.input) && std::none_of(list.begin(), list.end(), [&](const Binding& o) { return same(o.input, b.input); })) list.push_back(std::move(b));
    return list;
}

void clear(Target t, const Row& r) {
    const ControlId c = id_of(r);
    std::vector<Binding> list;
    if (r.sign != 0) {
        list = halves(bindings_of(t, c));
        std::erase_if(list, [&](const Binding& b) { return b.scale * r.sign > 0; });
    }
    pad::set_binding(t, c, std::move(list));
    if (r.pull) pad::set_binding(t, id_of(r.pull), std::vector<Binding>{});
    if (r.also) pad::set_binding(t, id_of(r.also), std::vector<Binding>{});
}

// Use and a command may have one button: a command's button is Use as well (cmd_request.h), so nothing is lost
bool may_share(const Row& a, const Row& b) {
    const auto command = [](const Row& r) { return r.action > ffcc::pads::kMapAction; };
    return (a.control == &C::a && command(b)) || (b.control == &C::a && command(a));
}

// `in` off whatever of this layout it drives, but what may share it with row r
void take_off(Target t, const Row& r, const PhysicalInput& in) {
    std::vector<ControlId> all;
    for (const Row& o : kRows) {
        if (may_share(o, r)) continue;
        all.push_back(id_of(o));
        if (o.pull) all.push_back(id_of(o.pull));
        if (o.also) all.push_back(id_of(o.also));
    }
    for (const ControlId c : all) {
        std::vector<Binding> list = bindings_of(t, c);
        const bool whole = std::any_of(list.begin(), list.end(), [](const Binding& b) {
            const Axis* a = b.input.control.get_if<Axis>();
            return a && !trigger(*a) && a->direction == Axis::Direction::Full;
        });
        if (whole) list = halves(std::move(list));
        if (std::erase_if(list, [&](const Binding& b) { return same(b.input, in); })) pad::set_binding(t, c, std::move(list));
    }
}

// `in` drives row r, and nothing else but what may share it does; what r had before goes, unless it is added
void bind(Target t, const Row& r, PhysicalInput in, bool add) {
    in.source = 0;
    take_off(t, r, in);
    if (!add) clear(t, r);
    const ControlId c = id_of(r);
    Binding b;
    b.input = in;
    b.target = c;
    if (r.pull) {
        Binding p = b;
        p.target = id_of(r.pull);
        std::vector<Binding> pulls = bindings_of(t, p.target);
        pulls.push_back(p);
        pad::set_binding(t, p.target, std::move(pulls));
        const pad::Profile* prof = pad::profile(t);
        if (const Axis* a = in.control.get_if<Axis>(); a && trigger(*a) && prof)   // a trigger clicks at the end of its pull
            b.threshold = r.pull == &C::triggerL ? prof->settings.leftTriggerThreshold : prof->settings.rightTriggerThreshold;
    }
    std::vector<Binding> list = bindings_of(t, c);   // the stick's other direction, or none
    if (r.sign != 0) b.scale = r.sign;
    list.push_back(std::move(b));
    pad::set_binding(t, c, std::move(list));
}

std::string name_of(const PhysicalInput& in, SDL_Gamepad* gp) {
    if (const Axis* a = in.control.get_if<Axis>(); a && a->axis < SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
        const bool right = a->axis == SDL_GAMEPAD_AXIS_RIGHTX || a->axis == SDL_GAMEPAD_AXIS_RIGHTY;
        const bool y = a->axis == SDL_GAMEPAD_AXIS_LEFTY || a->axis == SDL_GAMEPAD_AXIS_RIGHTY;
        const bool neg = a->direction == Axis::Direction::Negative;
        return std::string(right ? "Right stick " : "Left stick ") + (y ? (neg ? "up" : "down") : (neg ? "left" : "right"));
    }
    if (const auto* b = in.control.get_if<PhysicalInput::GamepadButton>(); b && b->button == SDL_GAMEPAD_BUTTON_LEFT_STICK) return "Left stick click";
    else if (b && b->button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) return "Right stick click";
    else if (b && gp && SDL_GetGamepadVendor(gp) == 0x28DE)
        switch (b->button) {
        case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1: return "R4";
        case SDL_GAMEPAD_BUTTON_LEFT_PADDLE1: return "L4";
        case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2: return "R5";
        case SDL_GAMEPAD_BUTTON_LEFT_PADDLE2: return "L5";
        case SDL_GAMEPAD_BUTTON_TOUCHPAD: return "Left pad";
        case SDL_GAMEPAD_BUTTON_MISC2: return "Right pad";
        case SDL_GAMEPAD_BUTTON_MISC1: return "Quick access";
        default: break;
        }
    return aurora::binding::input_label(in, gp);
}

std::string text_of(Target t, const Row& r) {
    SDL_Gamepad* gp = t.kind == Target::Kind::Controller ? SDL_GetGamepadFromID(aurora::input::gamepad_for_source(t.id)) : nullptr;
    std::string s;
    for (const Binding& b : bound(t, r)) s += (s.empty() ? "" : " or ") + name_of(b.input, gp);
    return s;
}

// ---- the picture's inputs ----------------------------------------------------------------------------
PhysicalInput input_of(const Part& p) {
    if (p.button != kNoButton) return PhysicalInput{.control = PhysicalInput::GamepadButton{p.button}};
    return PhysicalInput{.control = Axis{p.axis, p.dir == 0 ? Axis::Direction::Full : p.dir > 0 ? Axis::Direction::Positive : Axis::Direction::Negative}};
}

// the rows this input drives
std::vector<const Row*> uses(Target t, const Part& p) {
    const PhysicalInput in = input_of(p);
    const auto has = [&](const std::vector<Binding>& l) { return std::any_of(l.begin(), l.end(), [&](const Binding& b) { return same(b.input, in); }); };
    std::vector<const Row*> out;
    for (const Row& r : kRows)
        if (has(bound(t, r))) out.push_back(&r);
    return out;
}

std::string does(Target t, const Part& p) {
    std::string s;
    for (const Row* r : uses(t, p)) s += (s.empty() ? "" : " + ") + std::string(brief(*r));
    return s.empty() ? kUnused : s;
}

bool pressed(const Part& p, SDL_Gamepad* gp) {
    if (!gp) return false;
    if (p.button != kNoButton) return SDL_GetGamepadButton(gp, p.button);
    const int v = SDL_GetGamepadAxis(gp, p.axis);
    return p.dir < 0 ? v < -13000 : v > 13000;
}

// Not a press: a Steam Controller's and a Steam Deck's sticks and grips feel the hand on them, and SDL (3.4.20,
// SDL_gamepad.c's mappings of theirs) reports that as buttons, misc3 to misc6
bool touch_sensor(SDL_Gamepad* gp, SDL_GamepadButton b) {
    return gp && SDL_GetGamepadVendor(gp) == 0x28DE && b >= SDL_GAMEPAD_BUTTON_MISC3 && b <= SDL_GAMEPAD_BUTTON_MISC6;
}

// a key or button the port itself uses: its use, else ""
std::string reserved(const PhysicalInput& in) {
    const auto opt = [](const char* n) { return g.option ? g.option(n) : std::string(); };
    if (const auto* k = in.control.get_if<PhysicalInput::Key>()) {
        if (k->scancode == SDL_SCANCODE_F11) return "full screen";
        const std::pair<const char*, const char*> keys[] = {
            {"screenshot_key", "the screenshot"}, {"photo_mode", "photo mode"}, {"options_menu", "the options"}};
        for (const auto& [name, what] : keys) {
            const std::string v = opt(name);
            const SDL_Scancode s = v == "Backquote" ? SDL_SCANCODE_GRAVE : v.empty() || v == "off" ? SDL_SCANCODE_UNKNOWN : SDL_GetScancodeFromName(v.c_str());
            if (s != SDL_SCANCODE_UNKNOWN && s == k->scancode) return std::string(what) + " (the Options page's " + ffcc::options::label(name) + ")";
        }
        if (opt("direct_commands") == "on" && k->scancode >= SDL_SCANCODE_1 && k->scancode <= SDL_SCANCODE_8)
            return "the command slots (the option direct_commands)";
    }
    return "";
}

void wait_for(const Row& r, bool key) {
    g.message.clear();
    g.wait = &r;
    g.wait_key = key;
    g.wait_add = g.wait_move = false;
    g.wait_pad = key ? 0 : aurora::input::gamepad_for_source(player_pad());
    for (bool& b : g.rested) b = false;
    if (SDL_Gamepad* gp = key ? nullptr : SDL_GetGamepadFromID(g.wait_pad))
        for (int i = 0; i < SDL_GAMEPAD_AXIS_COUNT; ++i)
            g.rested[i] = std::abs(int(SDL_GetGamepadAxis(gp, SDL_GamepadAxis(i)))) < 13000;
}

void answer(const PhysicalInput& in) {
    const Axis* stick = in.control.get_if<Axis>();
    if (stick && trigger(*stick)) stick = nullptr;
    const Row* other = g.wait_move ? twin(*g.wait) : nullptr;   // a stick is the stick's part of a move, a button the D-pad's
    const Row& r = other && (stick != nullptr) != std::string(g.wait->id).starts_with("stick_") ? *other : *g.wait;
    const Target t = g.wait_key ? key_target() : Target::controller(player_pad());
    const std::string use = reserved(in);
    const std::string name = name_of(in, g.wait_key ? nullptr : SDL_GetGamepadFromID(g.wait_pad));
    g.wait = nullptr;
    if (!use.empty()) {
        g.message = name + " is " + use + ": pick another.";
        return;
    }
    std::vector<const Row*> had;
    for (const Row& o : kRows) {
        const auto l = bound(t, o);
        if (&o != &r && !may_share(o, r) && brief(o) != kUnused && std::any_of(l.begin(), l.end(), [&](const Binding& b) { return same(b.input, in); })) had.push_back(&o);
    }
    bind(t, r, in, g.wait_add);
    for (const Row* o : had)
        if (text_of(t, *o).empty() && (!twin(*o) || text_of(t, *twin(*o)).empty())) g.message += std::string(g.message.empty() ? "" : " ") + brief(*o) + " has no " + (g.wait_key ? "key" : "button") + " now.";
    save();
}

void reset(Target t) {
    pad::reset_to_defaults(t);
    save();
}

// Every controller to a layout, those not connected too. What the player changed in the one they leave is kept beside
// input.json, and comes back when they pick it again
void set_layout(const char* name) {
    const std::string before = enhanced() ? "enhanced" : "classic";
    if (g.loaded) {
        save();
        ffcc::pads::swap_layouts(std::filesystem::path(reinterpret_cast<const char8_t*>(g.dir.c_str())), before, name);
    }
    if (g.set_option) g.set_option("controls_layout", name);
    ffcc::pads::set_controller_defaults(enhanced());
    g.wait = nullptr;
    g.message.clear();
    if (g.loaded) load();
}

// ---- the players' controllers ------------------------------------------------------------------------
struct Controller {
    SourceId id;
    std::string name;
};
std::vector<Controller> controllers() {
    std::vector<Controller> out;
    for (const auto& s : aurora::input::sources())
        if (s.kind == aurora::input::InputSource::Kind::Controller && pad::controller_identity(s.id))
            out.push_back({s.id, pad::controller_identity(s.id)->name});
    std::sort(out.begin(), out.end(), [](const Controller& a, const Controller& b) { return a.id < b.id; });
    for (size_t i = out.size(); i-- > 0;) {   // two of one kind: numbered in the order they connected
        const auto n = std::count_if(out.begin(), out.begin() + i, [&](const Controller& c) { return c.name == out[i].name; });
        if (n) out[i].name += " #" + std::to_string(n + 1);
    }
    return out;
}

std::string assigned_name(const std::vector<Controller>& all) {
    for (const Controller& c : all)
        if (c.id == player_pad()) return c.name;
    return "";
}

void assign(SourceId id) {   // 0: automatic
    g.message.clear();
    if (id) pad::set_port_controller(uint32_t(g.player), id);
    else pad::set_port_auto(uint32_t(g.player));
    automatic_ports();   // a player whose controller was taken goes back to automatic
    save();
}

// ---- drawing -----------------------------------------------------------------------------------------
void text(const ImVec4& c, const std::string& s) {
    ImGui::PushStyleColor(ImGuiCol_Text, c);
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(s.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

// what a button of this controller is called, in as few letters as its line at the picture's side has room for
std::string cap(const Part& p, SDL_Gamepad* gp) {
    const SDL_GamepadType ty = gp ? SDL_GetGamepadType(gp) : SDL_GAMEPAD_TYPE_UNKNOWN;
    const bool ps = ty == SDL_GAMEPAD_TYPE_PS3 || ty == SDL_GAMEPAD_TYPE_PS4 || ty == SDL_GAMEPAD_TYPE_PS5;
    const bool sw = ty >= SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO && ty <= SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR;
    const std::string id = p.id;
    if (id == "lt") return ps ? "L2" : sw ? "ZL" : "LT";
    if (id == "rt") return ps ? "R2" : sw ? "ZR" : "RT";
    if (id == "lb") return ps ? "L1" : sw ? "L" : "LB";
    if (id == "rb") return ps ? "R1" : sw ? "R" : "RB";
    if (id == "back") return ps ? "Share" : sw ? "-" : "Back";
    if (id == "start") return ps ? "Options" : sw ? "+" : "Start";
    if (id[0] == 'd') return "D-pad";
    if (id.ends_with("_click")) return id[0] == 'l' ? "L click" : "R click";
    if (id[1] == 's') return id[0] == 'l' ? "L stick" : "R stick";
    switch (gp ? SDL_GetGamepadButtonLabel(gp, p.button) : SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN) {
    case SDL_GAMEPAD_BUTTON_LABEL_A: return "A";
    case SDL_GAMEPAD_BUTTON_LABEL_B: return "B";
    case SDL_GAMEPAD_BUTTON_LABEL_X: return "X";
    case SDL_GAMEPAD_BUTTON_LABEL_Y: return "Y";
    case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return "Cross";
    case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return "Circle";
    case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: return "Square";
    case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return "Triangle";
    default: return id == "south" ? "A" : id == "east" ? "B" : id == "west" ? "X" : "Y";
    }
}

// the direction a part's line shows as an arrow: 0 none, else u d l r
char arrow(const Part& p) {
    const std::string id = p.id;
    const size_t u = id.find('_');
    return u == std::string::npos || id.ends_with("_click") ? 0 : id[u + 1];
}

void draw_arrow(ImDrawList* dl, ImVec2 c, float r, char way, ImU32 col) {
    const ImVec2 d = way == 'u' ? ImVec2(0, -1) : way == 'd' ? ImVec2(0, 1) : way == 'l' ? ImVec2(-1, 0) : ImVec2(1, 0);
    const ImVec2 n(-d.y, d.x);
    dl->AddTriangleFilled(ImVec2(c.x + d.x * r, c.y + d.y * r), ImVec2(c.x - d.x * r * 0.6f + n.x * r, c.y - d.y * r * 0.6f + n.y * r),
                          ImVec2(c.x - d.x * r * 0.6f - n.x * r, c.y - d.y * r * 0.6f - n.y * r), col);
}

// PlayStation's four, on a button of radius r
void draw_shape(ImDrawList* dl, ImVec2 c, float r, const std::string& name, ImU32 col, float w) {
    r *= 0.5f;
    if (name == "Circle") dl->AddCircle(c, r, col, 0, w);
    else if (name == "Square") dl->AddRect(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, 0, 0, w);
    else if (name == "Triangle") dl->AddTriangle(ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y + r * 0.8f), ImVec2(c.x - r, c.y + r * 0.8f), col, w);
    else {
        dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, w);
        dl->AddLine(ImVec2(c.x + r, c.y - r), ImVec2(c.x - r, c.y + r), col, w);
    }
}

// The controller, k pixels to a unit, its middle at m; `hot`: under the mouse, or an action's that is; `down`: held now
void draw_pad(ImDrawList* dl, ImVec2 m, float k, SDL_Gamepad* gp, const bool (&hot)[kPartCount], const bool (&down)[kPartCount]) {
    const auto at = [&](float x, float y) { return ImVec2(m.x + x * k, m.y + y * k); };
    const bool live = gp != nullptr;
    const ImU32 body = live ? IM_COL32(112, 96, 50, 255) : IM_COL32(138, 118, 80, 255), edge = live ? IM_COL32(48, 38, 14, 255) : IM_COL32(104, 86, 52, 255);
    const ImU32 key = live ? IM_COL32(66, 54, 26, 255) : IM_COL32(116, 98, 62, 255), ink = live ? IM_COL32(250, 242, 216, 255) : IM_COL32(176, 156, 114, 255);
    const ImU32 gold = IM_COL32(244, 200, 80, 255), over = IM_COL32(158, 128, 58, 255);
    const auto fill = [&](int i) { return down[i] ? gold : hot[i] ? over : key; };
    const auto index = [](const char* id) {
        for (int i = 0; i < kPartCount; ++i)
            if (!std::strcmp(kParts[i].id, id)) return i;
        return 0;
    };
    const auto bar = [&](const char* id, float hw, float hh, float round) {
        const Part& p = kParts[index(id)];
        dl->AddRectFilled(at(p.x - hw, p.y - hh), at(p.x + hw, p.y + hh), fill(index(id)), round * k);
        dl->AddRect(at(p.x - hw, p.y - hh), at(p.x + hw, p.y + hh), edge, round * k, 0, 1.2f * k);
        return p;
    };
    const auto word = [&](float x, float y, const std::string& t, ImU32 col, float size) {
        ImFont* f = ImGui::GetFont();
        const ImVec2 s = f->CalcTextSizeA(size * k, FLT_MAX, 0, t.c_str());
        dl->AddText(f, size * k, ImVec2(m.x + x * k - s.x / 2, m.y + y * k - s.y / 2), col, t.c_str());
    };
    const ImU32 dark = IM_COL32(44, 32, 10, 255);
    for (const char* id : {"lt", "rt"}) {
        const Part p = bar(id, 24, 10, 7);
        word(p.x, p.y, cap(p, gp), down[index(id)] ? dark : ink, 11);
    }
    for (const char* id : {"lb", "rb"}) {
        const Part p = bar(id, 32, 6.5f, 5);
        word(p.x, p.y, cap(p, gp), down[index(id)] ? dark : ink, 10);
    }
    // the shell, clockwise from the top
    dl->PathLineTo(at(0, -56));
    dl->PathLineTo(at(62, -56));
    dl->PathBezierCubicCurveTo(at(100, -60), at(116, -40), at(124, -8), 16);
    dl->PathBezierCubicCurveTo(at(136, 36), at(146, 92), at(118, 96), 20);
    dl->PathBezierCubicCurveTo(at(92, 98), at(86, 52), at(54, 48), 16);
    dl->PathLineTo(at(-54, 48));
    dl->PathBezierCubicCurveTo(at(-86, 52), at(-92, 98), at(-118, 96), 16);
    dl->PathBezierCubicCurveTo(at(-146, 92), at(-136, 36), at(-124, -8), 20);
    dl->PathBezierCubicCurveTo(at(-116, -40), at(-100, -60), at(-62, -56), 16);
    const ImVector<ImVec2> shell = dl->_Path;   // the fill clears the path
    dl->PathFillConcave(body);
    dl->AddPolyline(shell.Data, shell.Size, edge, ImDrawFlags_Closed, 1.6f * k);
    for (const char* id : {"back", "start"}) {
        const int i = index(id);
        dl->AddCircleFilled(at(kParts[i].x, kParts[i].y), kParts[i].r * k, fill(i));
        dl->AddCircle(at(kParts[i].x, kParts[i].y), kParts[i].r * k, edge, 0, k);
    }
    for (const char* id : {"north", "west", "east", "south"}) {
        const int i = index(id);
        const Part& p = kParts[i];
        dl->AddCircleFilled(at(p.x, p.y), p.r * k, fill(i));
        dl->AddCircle(at(p.x, p.y), p.r * k, edge, 0, k);
        const std::string t = cap(p, gp);
        if (t.size() == 1) word(p.x, p.y, t, down[i] ? dark : ink, 12);
        else draw_shape(dl, at(p.x, p.y), p.r * k, t, down[i] ? dark : ink, 1.4f * k);
    }
    // the D-pad: a cross, each arm lit by itself
    dl->AddRectFilled(at(kDpX - 18, kDpY - 6), at(kDpX + 18, kDpY + 6), key, 2 * k);
    dl->AddRectFilled(at(kDpX - 6, kDpY - 18), at(kDpX + 6, kDpY + 18), key, 2 * k);
    for (const char* id : {"d_up", "d_down", "d_left", "d_right"}) {
        const int i = index(id);
        const Part& p = kParts[i];
        if (down[i] || hot[i]) dl->AddRectFilled(at(p.x - 6, p.y - 6), at(p.x + 6, p.y + 6), fill(i), 2 * k);
        draw_arrow(dl, at(p.x, p.y), 3 * k, arrow(p), down[i] ? dark : edge);
    }
    // the sticks: a ring with the four directions, and a cap that follows the stick
    for (const auto& [x, y, r, first, ax] : {std::tuple{kLsX, kLsY, 24.f, "ls_up", SDL_GAMEPAD_AXIS_LEFTX}, std::tuple{kRsX, kRsY, 21.f, "rs_up", SDL_GAMEPAD_AXIS_RIGHTX}}) {
        const int i0 = index(first);
        dl->AddCircleFilled(at(x, y), r * k, key);
        dl->AddCircle(at(x, y), r * k, edge, 0, 1.2f * k);
        for (int i = i0; i < i0 + 4; ++i)
            draw_arrow(dl, at(x + (kParts[i].x - x) * 1.12f, y + (kParts[i].y - y) * 1.12f), 3.2f * k, arrow(kParts[i]), down[i] || hot[i] ? gold : edge);
        const float sx = gp ? SDL_GetGamepadAxis(gp, ax) / 32768.f : 0, sy = gp ? SDL_GetGamepadAxis(gp, SDL_GamepadAxis(ax + 1)) / 32768.f : 0;
        dl->AddCircleFilled(at(x + sx * 7, y + sy * 7), r * 0.5f * k, down[i0 + 4] ? gold : hot[i0 + 4] ? over : body);
        dl->AddCircle(at(x + sx * 7, y + sy * 7), r * 0.5f * k, edge, 0, k);
    }
}

// over a row's name: what it does in the other mode, and the letter the game's prompts give it
void hint(const Row& r) {
    if (!ImGui::IsItemHovered()) return;
    std::string t;
    const char* multi = r.multi && r.control == &C::x && enhanced() ? "Mog, when he plays along" : r.multi ? r.multi : r.single;   // gba_pads.cpp: no second B there
    if (r.multi || r.single == kUnused) t = std::string("Single player: ") + r.single + "\nMultiplayer: " + multi;
    if (r.label[0] && !r.label[1]) t += std::string(t.empty() ? "" : "\n") + "The game's prompts call it " + r.label;
    if (!t.empty()) ImGui::SetTooltip("%s", t.c_str());
}

// A click on a button of the picture answers the action that waits for one
void press(const Part& p) {
    if (g.wait && !g.wait_key) answer(input_of(p));
}

// what an action is on, in as few letters as fit its place under the picture
std::string short_text(Target t, const Row& r, SDL_Gamepad* gp) {
    std::string s;
    const auto add = [&](const Row& row) {
        for (const Binding& b : bound(t, row)) {
            std::string n = name_of(b.input, gp);
            for (const Part& p : kParts)
                if (same(input_of(p), b.input)) {
                    n = cap(p, gp);
                    const std::string id = p.id, way = id.substr(id.find('_') + 1);
                    if (arrow(p) && !std::string(r.id).ends_with(way)) n += " " + way;   // "Move up" says which way itself
                }
            s += (s.empty() ? "" : ", ") + n;
        }
    };
    add(r);
    if (const Row* o = twin(r)) add(*o);
    return s;
}

// The controller, and every action under it with the button it has: a click on an action, then the button's press. On a
// phone, wide and low, the first two columns stand at the controller's sides and the commands under it, in two lines
void picture(float s) {
    SDL_Gamepad* gp = player_pad() ? SDL_GetGamepadFromID(aurora::input::gamepad_for_source(player_pad())) : nullptr;
    const Target t = Target::controller(player_pad());
    static const std::vector<const char*> kColumns[] = {{"a", "b", "y", "x", "map", "start"},
                                                        {"l", "r", "stick_up", "stick_down", "stick_left", "stick_right"},
                                                        {"command1", "command2", "command3", "command4"},
                                                        {"command5", "command6", "command7", "command8"}};
    constexpr int kLines = 6, kCols = int(std::size(kColumns));
    const bool phone = ffcc::phone::on();
    const float frame = ImGui::GetFrameHeight();
    const auto& fonts = ImGui::GetIO().Fonts->Fonts;
    ImGui::PushFont(fonts.Size > 1 ? fonts[1] : nullptr);   // the launcher's smaller one
    const ImVec2 o = ImGui::GetCursorScreenPos();
    const float gap = 4 * s, line = ImGui::GetTextLineHeight() + (phone ? 14 : 9) * s, w = ImGui::GetContentRegionAvail().x, cw = (w - (kCols - 1) * gap) / kCols;
    // as high as the page has room for, over the actions and the buttons below them
    const float room = ImGui::GetContentRegionAvail().y - kLines * line - frame - 3 * ImGui::GetStyle().ItemSpacing.y;
    const float side = w * 0.28f, high = phone ? kLines * line - gap : std::clamp(room, 150 * s, 420 * s);
    const float k = std::min((phone ? w - 2 * (side + gap) : w) / 284, (phone ? high - line : high) / 204);
    const ImVec2 m(o.x + w / 2, o.y + (phone ? high - line : high) / 2 - 2 * k);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    bool down[kPartCount], hot[kPartCount] = {};
    for (int i = 0; i < kPartCount; ++i) down[i] = pressed(kParts[i], gp);
    ImGui::BeginDisabled(!gp);
    ImGui::SetCursorScreenPos(ImVec2(m.x - 142 * k, o.y));
    ImGui::InvisibleButton("##pad", ImVec2(284 * k, high));
    if (ImGui::IsItemHovered()) {
        const ImVec2 mouse = ImGui::GetMousePos();
        float best = 1.0f;
        int over = -1;
        for (int i = 0; i < kPartCount; ++i) {
            const Part& p = kParts[i];
            const bool wide = p.r > 11;   // the triggers and bumpers are bars
            const float dx = (mouse.x - m.x) / k - p.x, dy = (mouse.y - m.y) / k - p.y;
            const float d = wide ? std::max(std::fabs(dx) / 32, std::fabs(dy) / (p.r > 15 ? 11.f : 7.f)) : std::sqrt(dx * dx + dy * dy) / (p.r * 1.35f);
            if (d < best) best = d, over = i;
        }
        if (over >= 0) {
            hot[over] = true;
            ImGui::SetTooltip("%s", does(t, kParts[over]).c_str());
            if (ImGui::IsItemClicked()) press(kParts[over]);
        }
    }
    const auto light = [&](const Row& r) {   // the buttons this action has
        for (int i = 0; i < kPartCount; ++i)
            for (const Row* u : uses(t, kParts[i]))
                if (u == &r || u == twin(r)) hot[i] = true;
    };
    if (gp && g.wait && !g.wait_key) light(*g.wait);
    for (int c = 0; c < kCols; ++c)
        for (size_t i = 0; i < kColumns[c].size(); ++i) {
            const Row& r = *row_named(kColumns[c][i]);
            const bool beside = phone && c < 2;
            const int col = phone && c >= 2 ? int(i) : c;
            const ImVec2 a(beside ? o.x + (c ? w - side : 0) : o.x + col * (cw + gap),
                           beside ? o.y + float(i) * line : phone ? o.y + float(kLines + c - 2) * line : o.y + high + float(i) * line);
            const ImVec2 b(a.x + (beside ? side : cw), a.y + line - gap);
            ImGui::SetCursorScreenPos(a);
            const bool waiting = g.wait == &r && !g.wait_key;
            if (ImGui::InvisibleButton((std::string("##") + r.id).c_str(), ImVec2(b.x - a.x, line - gap))) {
                if (waiting) g.wait = nullptr;
                else wait_for(r, false), g.wait_move = true;
            }
            const bool over = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            if (over && gp) light(r);
            hint(r);
            dl->AddRectFilled(a, b, waiting ? IM_COL32(240, 196, 78, 210) : over ? IM_COL32(255, 247, 219, 170) : IM_COL32(107, 74, 28, 40), 4 * s);
            const float ty = (a.y + b.y - ImGui::GetTextLineHeight()) / 2;
            const std::string on = !gp ? "-" : waiting ? "press..." : short_text(t, r, gp);
            const float tw = ImGui::CalcTextSize(on.empty() ? "none" : on.c_str()).x;
            dl->PushClipRect(a, b, true);
            dl->AddText(ImVec2(a.x + 7 * s, ty), ImGui::GetColorU32(ImGuiCol_Text), brief(r));
            dl->AddText(ImVec2(std::max(b.x - 7 * s - tw, a.x + 12 * s + ImGui::CalcTextSize(brief(r)).x), ty), ImGui::GetColorU32(on.empty() ? kDim : kGold), on.empty() ? "none" : on.c_str());
            dl->PopClipRect();
        }
    draw_pad(dl, m, k, gp, hot, down);
    if (phone) {
        const char* say = "Tap an action to change its button.";
        dl->AddText(ImVec2(m.x - ImGui::CalcTextSize(say).x / 2, o.y + (kLines - 1) * line + 7 * s), ImGui::GetColorU32(kDim), say);
    }
    ImGui::SetCursorScreenPos(ImVec2(o.x, o.y + (phone ? (kLines + 2) * line : high + kLines * line) + 2 * s));
    ImGui::Dummy(ImVec2(w, 0));
    ImGui::EndDisabled();
    ImGui::PopFont();
}

void cell(const Row& r, bool key, float px1) {
    const Target t = key ? key_target() : Target::controller(player_pad());
    if (!key && !player_pad()) {
        ImGui::TextColored(kDim, "-");
        return;
    }
    ImGui::PushID(key ? "key" : "pad");
    const bool waiting = g.wait == &r && g.wait_key == key;
    const std::string v = text_of(t, r);
    const std::string label = (waiting ? (key ? "Press a key..." : "Press a button...") : v.empty() ? "(none)" : v) + "##b";
    if (waiting) ImGui::PushStyleColor(ImGuiCol_Text, kGold);
    const float x = 26 * px1;
    if (ImGui::Button(label.c_str(), ImVec2(ImGui::GetContentRegionAvail().x - x, 0))) {
        if (waiting) g.wait = nullptr;
        else wait_for(r, key);
    }
    if (waiting) ImGui::PopStyleColor();
    if (!v.empty()) {
        ImGui::SameLine(0, 4 * px1);
        if (ImGui::SmallButton("x")) {
            g.wait = nullptr;
            g.message.clear();
            clear(t, r);
            save();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Clear");
    }
    ImGui::PopID();
}

}  // namespace

int connected() {
    static bool started = false;
    static int count = 0;
    static Uint64 next = 0;
    if (!started) {
        started = true;
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) SDL_Log("[launcher] controllers: %s", SDL_GetError());
    }
    if (SDL_GetTicks() < next) return count;
    next = SDL_GetTicks() + 500;
    count = 0;
    SDL_free(SDL_GetGamepads(&count));
    return count;
}

void script_hints() {
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    for (const char* h : {SDL_HINT_JOYSTICK_RAWINPUT, SDL_HINT_JOYSTICK_HIDAPI, SDL_HINT_JOYSTICK_DIRECTINPUT,
                          SDL_HINT_XINPUT_ENABLED, SDL_HINT_JOYSTICK_WGI, SDL_HINT_JOYSTICK_GAMEINPUT})
        SDL_SetHint(h, "0");
}

void layout_choice(const Host& h) {
    const bool now = h.option("controls_layout") == "enhanced";
    for (const bool to : {false, true}) {
        if (to) ImGui::SameLine(0, 20 * h.scale);
        if (ffcc::skin::radio(to ? "Enhanced" : "Classic", now == to) && now != to) open(h), set_layout(to ? "enhanced" : "classic");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", to ? "A button for each command." : "As on the GameCube.");
    }
}

void draw(const Host& h, bool locked) {
    open(h);
    const float s = h.scale;
    if (!ffcc::phone::on()) text(kDim, "In online play, you are always player 1.");
    if (!g.loaded) {
        text(kWarn, "The controls file can't be read: " + g.dir + "/input.json. The game would play with the default controls.");
        if (ffcc::skin::button("Start again from the defaults")) {   // the unreadable file is kept beside it
            std::error_code ec;
            const std::filesystem::path p = std::filesystem::path(reinterpret_cast<const char8_t*>(g.dir.c_str())) / "input.json";
            std::filesystem::path old = p;
            old += ".unreadable";
            std::filesystem::rename(p, old, ec);
            load();
        }
        return;
    }
    ImGui::BeginDisabled(locked);
    for (int p = 0; p < 4; ++p) {
        if (p) ImGui::SameLine(0, 20 * s);
        const std::string n = "Player " + std::to_string(p + 1);
        if (ffcc::skin::radio(n.c_str(), g.player == p)) g.player = p, g.wait = nullptr, g.message.clear();
    }
    const auto all = controllers();
    const bool keys = !ffcc::phone::on(), list = g.view < 0 ? !player_pad() : g.view == 1;
    const auto views = [&](float first, float gap) {
        for (int v = 0; v < 2; ++v) {
            ImGui::SameLine(v ? 0 : first, v ? 6 * s : gap);
            if (ffcc::skin::radio(v ? keys ? "List and keys" : "List" : "Picture", list == (v == 1))) g.view = v, g.wait = nullptr;
        }
    };
    if (!keys && !all.empty()) views(0, 60 * s);
    const auto asked = [&] {   // what the page waits for, and what else can be done with that action
        text(kGold, std::string(g.wait_add ? "Which other " : "Which ") + (g.wait_key ? "key is \"" : "button is \"") + brief(*g.wait) +
                        (g.wait_key ? "\"? Press it. Esc cancels." : !keys ? "\"? Press it now." : list ? "\"? Press it, or move the stick. Esc cancels." : "\"? Press it, or click it in the picture. Esc cancels."));
        const Target on = g.wait_key ? key_target() : Target::controller(player_pad());
        const Row* other = g.wait_move ? twin(*g.wait) : nullptr;
        const auto small = [&](const char* t) { return keys ? ImGui::SmallButton(t) : ffcc::skin::button(t); };   // a finger needs more
        if (text_of(on, *g.wait).empty() && (!other || text_of(on, *other).empty())) return;
        if (!g.wait_add) {
            ImGui::SameLine(0, 10 * s);
            if (small(g.wait_key ? "Add a key" : "Add a button")) g.wait_add = true;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Keep the one it has too.");
        }
        if (!list) {
            ImGui::SameLine(0, 6 * s);
            if (small("No button")) {
                clear(on, *g.wait);
                if (other) clear(on, *other);
                g.wait = nullptr;
                save();
            }
        }
    };
    if (!keys && g.wait) {   // in the next line's place, so nothing moves under the finger
        ImGui::AlignTextToFramePadding();
        asked();
    } else {
        const auto pref = pad::port_preference(uint32_t(g.player));
        const bool pinned = pref.state == pad::PortAssignment::Controller;
        const std::string now = assigned_name(all);
        std::string preview = pinned ? (now.empty() ? pref.identity.name + " (not connected)" : now)
                                     : now.empty() ? "Automatic (none for this player yet)" : "Automatic: " + now;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Controller");
        ImGui::SameLine(110 * s);
        ImGui::SetNextItemWidth((keys ? 360 : 320) * s);
        if (ImGui::BeginCombo("##controller", preview.c_str())) {
            if (ImGui::Selectable("Automatic (in the order they connect)", !pinned)) g.wait = nullptr, assign(0);
            for (const Controller& c : all) {
                const bool now = pinned && c.id == player_pad();
                if (ImGui::Selectable((c.name + "##" + std::to_string(c.id)).c_str(), now)) g.wait = nullptr, assign(c.id);
                if (now) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (!keys) ImGui::SameLine(0, 30 * s);   // a phone is wide and low
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Layout");
        if (keys) ImGui::SameLine(110 * s);
        else ImGui::SameLine(0, 14 * s);
        layout_choice(h);
    }
    if (!keys && all.empty()) {   // a phone's own buttons are where they are
        text(kDim, "No controller is connected. Connect one by Bluetooth or USB and it appears here.");
        ImGui::EndDisabled();
        return;
    }
    if (keys) views(500 * s, -1);
    if (all.empty()) text(kDim, "No controller is connected. Plug one in and it appears here.");
    if (!g.message.empty()) text(kWarn, g.message);
    else if (keys && g.wait) asked();
    if (keys && g.message.empty() && !g.wait) text(kDim, list ? "Click an action's button or key to change it." : "Click an action, then press its button. The buttons you hold light up.");
    if (list) {
    // the list scrolls by itself: the line above it (what to press, a refusal) and the buttons below stay in view
    const float below = ImGui::GetFrameHeightWithSpacing() + 3 * ImGui::GetTextLineHeight() + 3 * ImGui::GetStyle().ItemSpacing.y;
    const float high = std::max(160 * s, ImGui::GetContentRegionAvail().y - below);
    // (on a phone the whole page scrolls)
    if (ImGui::BeginTable("controls", keys ? 3 : 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | (keys ? ImGuiTableFlags_ScrollY : 0), ImVec2(0, keys ? high : 0))) {
        if (keys) ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Action", 0, 210 * s);
        ImGui::TableSetupColumn("Controller", ImGuiTableColumnFlags_WidthStretch);
        if (keys) ImGui::TableSetupColumn("Keyboard", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextRow(ImGuiTableRowFlags_Headers, 26 * s);
        for (int c = 0; c < (keys ? 3 : 2); ++c) {
            ImGui::TableSetColumnIndex(c);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2 * s);
            ffcc::gbapreview::text(ImGui::GetStyle().Colors[ImGuiCol_Text], ImGui::TableGetColumnName(c));
        }
        // the C-stick has no line: the game gives it nothing to do
        static const struct { const char* title; std::vector<const char*> ids; } kGroups[] = {
            {"Actions", {"a", "b", "y", "l", "r", "start"}},
            {"Commands", {"command1", "command2", "command3", "command4", "command5", "command6", "command7", "command8"}},
            {"Single player", {"x"}},
            {"Multiplayer", {"map"}},
            {"Movement", {"stick_up", "stick_down", "stick_left", "stick_right"}},
            {"Movement, a second set", {"up", "down", "left", "right"}}};
        for (const auto& group : kGroups) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextColored(kGold, "%s", group.title);
            for (const char* id : group.ids) {
                const Row& r = *row_named(id);
                ImGui::PushID(r.id);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(r.single == kUnused ? r.multi : r.single);
                hint(r);
                ImGui::TableNextColumn();
                cell(r, false, s);
                if (keys) ImGui::TableNextColumn(), cell(r, true, s);
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    } else picture(s);
    ImGui::BeginDisabled(!player_pad());
    if (ffcc::skin::button("Reset this controller")) g.wait = nullptr, g.message.clear(), reset(Target::controller(player_pad()));
    ImGui::EndDisabled();
    if (keys) ImGui::SameLine();
    if (keys && ffcc::skin::button("Reset this player's keys")) g.wait = nullptr, g.message.clear(), reset(key_target());
    if (list)
        text(kDim, "A command button picks that slot of the command list and uses it.");
    ImGui::EndDisabled();
    if (locked) g.wait = nullptr;
}

bool on_event(const SDL_Event& e) {
    if (!g.opened) return false;
    if (e.type == SDL_EVENT_GAMEPAD_ADDED) {
        const SDL_JoystickID id = aurora::gamepad::add_controller(e.gdevice.which);
        if (id && id != SDL_JoystickID(-1)) aurora::input::sdl::gamepad_added(id);
        return false;
    }
    if (e.type == SDL_EVENT_GAMEPAD_REMOVED) {
        aurora::input::sdl::gamepad_removed(e.gdevice.which);
        aurora::gamepad::remove_controller(e.gdevice.which);
        if (g.wait && !g.wait_key && e.gdevice.which == g.wait_pad) g.wait = nullptr;
        return false;
    }
    if (!g.wait) return false;
    if (e.type == SDL_EVENT_KEY_DOWN) {
        if (e.key.repeat) return true;
        if (e.key.scancode == SDL_SCANCODE_ESCAPE) g.wait = nullptr;
        else if (g.wait_key && e.key.scancode != SDL_SCANCODE_UNKNOWN)
            answer(PhysicalInput{.control = PhysicalInput::Key{e.key.scancode}});
        return true;
    }
    if (g.wait_key) return false;
    if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e.gbutton.which == g.wait_pad) {
        if (touch_sensor(SDL_GetGamepadFromID(g.wait_pad), SDL_GamepadButton(e.gbutton.button))) return true;
        answer(PhysicalInput{.control = PhysicalInput::GamepadButton{SDL_GamepadButton(e.gbutton.button)}});
        return true;
    }
    if (e.type == SDL_EVENT_GAMEPAD_AXIS_MOTION && e.gaxis.which == g.wait_pad && e.gaxis.axis < SDL_GAMEPAD_AXIS_COUNT) {
        const int v = e.gaxis.value;
        if (std::abs(v) < 13000) g.rested[e.gaxis.axis] = true;
        else if (std::abs(v) > 20000 && g.rested[e.gaxis.axis]) {
            Axis a{SDL_GamepadAxis(e.gaxis.axis), v > 0 ? Axis::Direction::Positive : Axis::Direction::Negative};
            if (trigger(a)) a.direction = Axis::Direction::Full;
            answer(PhysicalInput{.control = a});
        }
        return true;
    }
    return false;
}

// ---- the test script ---------------------------------------------------------------------------------
bool script(const Host& h, const std::string* w, int n, std::string& error) {
    const auto arg = [&](int i) { return i < n ? w[i] : std::string(); };
    if (w[0] == "pad-attach") {
        open(h);
        SDL_VirtualJoystickDesc d;
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        d.naxes = SDL_GAMEPAD_AXIS_COUNT;
        d.nbuttons = SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1;
        d.button_mask = (1u << d.nbuttons) - 1;
        d.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
        d.name = "FFCC test pad";
        if (arg(1) == "xbox") d.vendor_id = 0x045E, d.product_id = 0x028E;
        if (arg(1) == "switch") d.vendor_id = 0x057E, d.product_id = 0x2009;
        if (arg(1) == "steam") {
            d.vendor_id = 0x28DE, d.product_id = 0x1303;
            d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
            d.button_mask = (1u << d.nbuttons) - 1;
        }
        const SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
        SDL_Joystick* j = id ? SDL_OpenJoystick(id) : nullptr;
        if (!j) return error = std::string("test: pad-attach: ") + SDL_GetError(), true;
        for (const int a : {SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER}) SDL_SetJoystickVirtualAxis(j, a, -32768);
        g.virtuals.push_back(j);
        return true;
    }
    if (w[0] == "pad-button" || w[0] == "pad-axis") {
        const size_t i = size_t(std::atoi(arg(1).c_str()));
        if (i >= g.virtuals.size()) return error = "test: no virtual pad " + arg(1), true;
        if (w[0] == "pad-button") SDL_SetJoystickVirtualButton(g.virtuals[i], SDL_GetGamepadButtonFromString(arg(2).c_str()), arg(3) != "0");
        else SDL_SetJoystickVirtualAxis(g.virtuals[i], SDL_GetGamepadAxisFromString(arg(2).c_str()), Sint16(std::atoi(arg(3).c_str())));
        return true;
    }
    if (w[0] == "key") {
        std::string name = arg(1);
        std::replace(name.begin(), name.end(), '_', ' ');
        for (const bool down : {true, false}) {
            SDL_Event e;
            std::memset(&e, 0, sizeof e);
            e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            e.key.scancode = SDL_GetScancodeFromName(name.c_str());
            e.key.down = down;
            if (e.key.scancode == SDL_SCANCODE_UNKNOWN) return error = "test: no key " + name, true;
            e.key.key = SDL_GetKeyFromScancode(e.key.scancode, SDL_KMOD_NONE, true);
            int windows = 0;
            SDL_Window** all = SDL_GetWindows(&windows);
            if (windows > 0) e.key.windowID = SDL_GetWindowID(all[0]);   // ImGui takes no key without one
            SDL_free(all);
            SDL_PushEvent(&e);
        }
        return true;
    }
    if (w[0] == "mouse") {   // a click at X Y
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(float(std::atoi(arg(1).c_str())), float(std::atoi(arg(2).c_str())));
        io.AddMouseButtonEvent(0, true);
        io.AddMouseButtonEvent(0, false);
        return true;
    }
    if (w[0] != "controls") return false;
    open(h);
    const bool key = arg(3) == "key";
    const Row* row = row_named(arg(2));
    if (arg(1) == "player") g.player = std::clamp(std::atoi(arg(2).c_str()), 1, 4) - 1;
    else if (arg(1) == "assign") {
        const auto all = controllers();
        const size_t i = size_t(std::atoi(arg(2).c_str()));
        if (arg(2) == "auto") assign(0);
        else if (i < all.size()) assign(all[i].id);
        else error = "test: no controller " + arg(2);
    } else if (arg(1) == "layout") set_layout(arg(2) == "enhanced" ? "enhanced" : "classic");
    else if (arg(1) == "bind" && row) wait_for(*row, key);
    else if (arg(1) == "add" && row) wait_for(*row, key), g.wait_add = true;
    else if (arg(1) == "pick" && row) wait_for(*row, false), g.wait_move = true;
    else if (arg(1) == "clear" && row) clear(key ? key_target() : Target::controller(player_pad()), *row), save();
    else if (arg(1) == "view") g.view = arg(2) == "list";
    else if (arg(1) == "press" && player_pad()) {
        for (const Part& p : kParts)
            if (arg(2) == p.id) press(p);
    } else if (arg(1) == "reset") reset(arg(2) == "key" ? key_target() : Target::controller(player_pad()));
    else error = "test: controls " + arg(1) + " " + arg(2) + "?";
    return true;
}

std::string report() {
    const auto q = [](const std::string& s) {
        std::string o = "\"";
        for (const char c : s) {
            if (c == '"' || c == '\\') o += '\\';
            o += static_cast<unsigned char>(c) < 0x20 ? ' ' : c;
        }
        return o + "\"";
    };
    std::string o = std::string("{\"opened\": ") + (g.opened ? "true" : "false") + ", \"loaded\": " + (g.loaded ? "true" : "false") +
                    ", \"message\": " + q(g.message) + ", \"waiting\": " + q(g.wait ? g.wait->id : "") + ", \"controllers\": [";
    if (!g.opened) return o + "], \"players\": []}";
    const auto all = controllers();
    for (size_t i = 0; i < all.size(); ++i) o += (i ? ", " : "") + q(all[i].name);
    o += "], \"players\": [";
    const int was = g.player;
    for (g.player = 0; g.player < 4; ++g.player) {
        const bool pinned = pad::port_preference(uint32_t(g.player)).state == pad::PortAssignment::Controller;
        o += std::string(g.player ? ", " : "") + "{\"pinned\": " + (pinned ? "true" : "false") + ", \"controller\": " + q(assigned_name(all)) + ", \"rows\": {";
        bool first = true;
        for (const Row& r : kRows) {
            o += std::string(first ? "" : ", ") + "\"" + r.id + "\": [" + q(player_pad() ? text_of(Target::controller(player_pad()), r) : "") + ", " +
                 q(text_of(key_target(), r)) + "]";
            first = false;
        }
        o += "}, \"inputs\": {";
        if (player_pad())
            for (const Part& p : kParts) o += std::string(&p == kParts ? "" : ", ") + "\"" + p.id + "\": " + q(does(Target::controller(player_pad()), p));
        o += "}}";
    }
    g.player = was;
    return o + "]}";
}

}  // namespace ffcc::controls_page
