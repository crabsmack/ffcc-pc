// port/hud/buttons.cpp: see buttons.h.
#include "buttons.h"

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_keyboard.h>
#include <aurora/input.hpp>
#include <aurora/pad.hpp>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../options.h"
#include "../runtime/gba_pads.h"
#include "../runtime/pad_defaults.h"
#include "../status.h"
#include "buttonart.h"

namespace ffcc::hud::buttons {
namespace {

using aurora::binding::Binding;
using aurora::binding::ControlId;
using aurora::binding::PhysicalInput;
using Axis = PhysicalInput::GamepadAxis;
using buttonart::Art;
using buttonart::Colour;
using buttonart::Shape;

enum class Kind { Auto, GameCube, Xbox, PlayStation, Switch, Keyboard };

Kind option() {
    const std::string& v = ffcc::options::get("button_prompts");   // the menu during the game changes it
    return v == "xbox" ? Kind::Xbox : v == "playstation" ? Kind::PlayStation : v == "switch" ? Kind::Switch : v == "keyboard" ? Kind::Keyboard : v == "auto" ? Kind::Auto : Kind::GameCube;
}

bool online() {
    static const bool on = [] {
        const char* net = std::getenv("FFCC_NET");
        return net && *net && std::strcmp(net, "0") != 0;
    }();
    return on;
}

SDL_Gamepad* pad_of(int port) {
    const auto source = aurora::pad::port_controller(uint32_t(port));
    return source ? SDL_GetGamepadFromID(aurora::input::gamepad_for_source(source)) : nullptr;
}

Kind kind_of(SDL_Gamepad* gp) {
    switch (SDL_GetGamepadType(gp)) {
    case SDL_GAMEPAD_TYPE_GAMECUBE: return Kind::GameCube;
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5: return Kind::PlayStation;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return Kind::Switch;
    default: return Kind::Xbox;
    }
}

// ---- which device the player used last ---------------------------------------------------------------
// Noted as SDL reports each press, on whichever thread that is; a prompt may come long after it
std::atomic<uint32_t> g_uses{0};                 // counts the presses
std::atomic<uint32_t> g_key[SDL_SCANCODE_COUNT];   // each key's last one
struct PadUse {
    std::atomic<uint32_t> id{0}, at{0};
};
PadUse g_pad[16];                                // each controller's last one

bool SDLCALL seen(void*, SDL_Event* e) {
    SDL_JoystickID id = 0;
    if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat && unsigned(e->key.scancode) < SDL_SCANCODE_COUNT) g_key[e->key.scancode] = ++g_uses;
    else if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && !(e->gbutton.button >= SDL_GAMEPAD_BUTTON_MISC3 && e->gbutton.button <= SDL_GAMEPAD_BUTTON_MISC6)) id = e->gbutton.which;   // not a Steam Controller's touch sensors
    else if (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && std::abs(int(e->gaxis.value)) > 13000) id = e->gaxis.which;
    if (!id) return true;
    for (PadUse& p : g_pad) {
        uint32_t none = 0;
        if (p.id == id || p.id.compare_exchange_strong(none, id)) {
            p.at = ++g_uses;
            break;
        }
    }
    return true;
}

bool on_keys(int port, SDL_Gamepad* gp) {
    if (!gp) return true;
    uint32_t key = 0, pad = 0;
    for (const PadUse& p : g_pad)
        if (p.id == SDL_GetGamepadID(gp)) pad = p.at;
    if (const auto set = aurora::pad::binding_set(uint32_t(port)))
        for (const Binding& b : set->bindings)
            if (const auto* k = b.input.control.get_if<PhysicalInput::Key>(); k && unsigned(k->scancode) < SDL_SCANCODE_COUNT) key = std::max<uint32_t>(key, g_key[k->scancode]);
    return key > pad;   // neither yet: the controller
}

// ---- what a key or a button looks like ---------------------------------------------------------------
std::string key_label(SDL_Scancode s) {
    switch (s) {
    case SDL_SCANCODE_UP: return "^";
    case SDL_SCANCODE_DOWN: return "v";
    case SDL_SCANCODE_LEFT: return "<";
    case SDL_SCANCODE_RIGHT: return ">";
    case SDL_SCANCODE_RETURN:
    case SDL_SCANCODE_KP_ENTER: return "ENTER";
    case SDL_SCANCODE_LSHIFT:
    case SDL_SCANCODE_RSHIFT: return "SHIFT";
    case SDL_SCANCODE_LCTRL:
    case SDL_SCANCODE_RCTRL: return "CTRL";
    case SDL_SCANCODE_LALT:
    case SDL_SCANCODE_RALT: return "ALT";
    case SDL_SCANCODE_ESCAPE: return "ESC";
    case SDL_SCANCODE_BACKSPACE: return "BKSP";
    case SDL_SCANCODE_CAPSLOCK: return "CAPS";
    case SDL_SCANCODE_DELETE: return "DEL";
    case SDL_SCANCODE_INSERT: return "INS";
    case SDL_SCANCODE_PAGEUP: return "PGUP";
    case SDL_SCANCODE_PAGEDOWN: return "PGDN";
    case SDL_SCANCODE_KP_PERIOD: return ".";
    case SDL_SCANCODE_KP_PLUS: return "+";
    case SDL_SCANCODE_KP_MINUS: return "-";
    case SDL_SCANCODE_KP_DIVIDE: return "/";
    case SDL_SCANCODE_KP_0: return "0";
    default: break;
    }
    if (s >= SDL_SCANCODE_KP_1 && s <= SDL_SCANCODE_KP_9) return std::string(1, char('1' + (s - SDL_SCANCODE_KP_1)));
    // the letter this keyboard has there; else the one a US keyboard has
    for (const char* name : {SDL_GetKeyName(SDL_GetKeyFromScancode(s, SDL_KMOD_NONE, false)), SDL_GetScancodeName(s)}) {
        std::string t = name ? name : "";
        for (char& c : t)
            if (c >= 'a' && c <= 'z') c = char(c - 32);
        if (t.size() <= 5 && buttonart::can_write(t)) return t;
    }
    return "";
}

std::optional<Art> stick_art(const Axis& a) {
    if (a.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || a.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) return std::nullopt;
    const bool right = a.axis == SDL_GAMEPAD_AXIS_RIGHTX || a.axis == SDL_GAMEPAD_AXIS_RIGHTY, y = a.axis == SDL_GAMEPAD_AXIS_LEFTY || a.axis == SDL_GAMEPAD_AXIS_RIGHTY;
    const char way = a.direction == Axis::Direction::Full ? 0 : a.direction == Axis::Direction::Negative ? (y ? 'u' : 'l') : (y ? 'd' : 'r');
    return Art{.shape = Shape::Stick, .label = right ? "R" : "L", .way = way};
}

std::optional<Art> pad_art(const PhysicalInput& in, Kind kind, SDL_Gamepad* gp) {
    const bool ps = kind == Kind::PlayStation, sw = kind == Kind::Switch;
    if (const auto* a = in.control.get_if<Axis>()) {
        if (a->axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) return Art{.shape = Shape::Trigger, .label = ps ? "L2" : sw ? "ZL" : "LT"};
        if (a->axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) return Art{.shape = Shape::Trigger, .label = ps ? "R2" : sw ? "ZR" : "RT"};
        return stick_art(*a);
    }
    const auto* b = in.control.get_if<PhysicalInput::GamepadButton>();
    if (!b) return std::nullopt;
    switch (b->button) {
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return Art{.shape = Shape::Bumper, .label = ps ? "L1" : sw ? "L" : "LB"};
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return Art{.shape = Shape::Bumper, .label = ps ? "R1" : sw ? "R" : "RB"};
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return Art{.shape = Shape::Round, .label = ps ? "L3" : "LS"};
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return Art{.shape = Shape::Round, .label = ps ? "R3" : "RS"};
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE1: return Art{.shape = Shape::Bumper, .label = "L4"};
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1: return Art{.shape = Shape::Bumper, .label = "R4"};
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE2: return Art{.shape = Shape::Bumper, .label = "L5"};
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2: return Art{.shape = Shape::Bumper, .label = "R5"};
    case SDL_GAMEPAD_BUTTON_START: return sw ? Art{.shape = Shape::Round, .label = "+"} : Art{.shape = Shape::Bumper, .label = ps ? "OPT" : "START"};
    case SDL_GAMEPAD_BUTTON_BACK: return sw ? Art{.shape = Shape::Round, .label = "-"} : Art{.shape = Shape::Bumper, .label = ps ? "SHARE" : "BACK"};
    case SDL_GAMEPAD_BUTTON_SOUTH:
    case SDL_GAMEPAD_BUTTON_EAST:
    case SDL_GAMEPAD_BUTTON_WEST:
    case SDL_GAMEPAD_BUTTON_NORTH: break;
    default: return std::nullopt;   // the D-pad's too: the game's own cross
    }
    const int at = b->button == SDL_GAMEPAD_BUTTON_SOUTH ? 0 : b->button == SDL_GAMEPAD_BUTTON_EAST ? 1 : b->button == SDL_GAMEPAD_BUTTON_WEST ? 2 : 3;
    if (ps) {
        static const Art shapes[] = {{.colour = Colour::Blue, .label = "x"}, {.colour = Colour::Red, .label = "o"}, {.colour = Colour::Pink, .label = "#"}, {.colour = Colour::Green, .label = "t"}};
        return shapes[at];
    }
    char c = (sw ? "BAYX" : "ABXY")[at];
    switch (gp ? SDL_GetGamepadButtonLabel(gp, b->button) : SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN) {   // what is printed on it, where SDL knows
    case SDL_GAMEPAD_BUTTON_LABEL_A: c = 'A'; break;
    case SDL_GAMEPAD_BUTTON_LABEL_B: c = 'B'; break;
    case SDL_GAMEPAD_BUTTON_LABEL_X: c = 'X'; break;
    case SDL_GAMEPAD_BUTTON_LABEL_Y: c = 'Y'; break;
    default: break;
    }
    return Art{.colour = sw ? Colour::Grey : c == 'A' ? Colour::Green : c == 'B' ? Colour::Red : c == 'X' ? Colour::Blue : Colour::Yellow, .label = std::string(1, c)};
}

// ---- what is bound to a button of the game's ---------------------------------------------------------
// the controls that do what the game's text means, the first bound one shown; a GBA's B is X's too (gba_pads.cpp gba_keys)
std::vector<ControlId> controls_of(int button) {
    const auto& c = aurora::pad::controls();
    switch (button) {
    case PORT_BUTTON_Y: return {c.y};
    case PORT_BUTTON_X: return {c.x};
    case PORT_BUTTON_L:
    case PORT_BUTTON_GBA_L: return {c.l, c.triggerL};
    case PORT_BUTTON_R:
    case PORT_BUTTON_GBA_R: return {c.r, c.triggerR};
    case PORT_BUTTON_A:
    case PORT_BUTTON_GBA_A: return {c.a};
    case PORT_BUTTON_B: return {c.b};
    case PORT_BUTTON_GBA_B:
        if (ffcc::options::get("controls_layout") == "enhanced") return {c.b};   // there X is Mog's alone
        return {c.b, c.x};
    case PORT_BUTTON_UP: return {c.up};
    case PORT_BUTTON_DOWN: return {c.down};
    case PORT_BUTTON_LEFT: return {c.left};
    case PORT_BUTTON_RIGHT: return {c.right};
    default: return {};
    }
}

template <class Input>
const Binding* bound(const std::vector<Binding>& all, int button) {
    for (const ControlId id : controls_of(button))
        for (const Binding& b : all)
            if (b.target == id && b.scale != 0 && b.held.empty()) {
                if (b.input.control.template get_if<Input>()) return &b;
            }
    return nullptr;
}

// a kind that isn't connected: where its buttons are by default
std::optional<PhysicalInput> usual(int button) {
    const auto on = [](SDL_GamepadButton b) { return PhysicalInput{.control = PhysicalInput::GamepadButton{b}}; };
    switch (button) {
    case PORT_BUTTON_A:
    case PORT_BUTTON_GBA_A: return on(SDL_GAMEPAD_BUTTON_SOUTH);
    case PORT_BUTTON_B:
    case PORT_BUTTON_GBA_B: return on(SDL_GAMEPAD_BUTTON_EAST);
    case PORT_BUTTON_X: return on(SDL_GAMEPAD_BUTTON_WEST);
    case PORT_BUTTON_Y: return on(SDL_GAMEPAD_BUTTON_NORTH);
    case PORT_BUTTON_L:
    case PORT_BUTTON_GBA_L: return PhysicalInput{.control = Axis{SDL_GAMEPAD_AXIS_LEFT_TRIGGER, Axis::Direction::Positive}};
    case PORT_BUTTON_R:
    case PORT_BUTTON_GBA_R: return PhysicalInput{.control = Axis{SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, Axis::Direction::Positive}};
    default: return std::nullopt;
    }
}

std::optional<Art> key_art(const std::vector<Binding>& all, int button) {
    const auto label = [&](int b) {
        const Binding* k = bound<PhysicalInput::Key>(all, b);
        return k ? key_label(k->input.control.get_if<PhysicalInput::Key>()->scancode) : std::string();
    };
    if (button == PORT_BUTTON_DPAD) {
        Art a{.shape = Shape::Keys4, .label = label(PORT_BUTTON_UP), .more = {label(PORT_BUTTON_LEFT), label(PORT_BUTTON_DOWN), label(PORT_BUTTON_RIGHT)}};
        if (a.label.empty() || a.more[0].empty() || a.more[1].empty() || a.more[2].empty()) return std::nullopt;
        return a;
    }
    const std::string l = label(button);
    if (l.empty()) return std::nullopt;
    return Art{.shape = Shape::Key, .label = l};
}

std::optional<Art> art_of(int button, int port) {
    if (ffcc::pads::touch(uint32_t(port))) return std::nullopt;   // the screen's buttons have the GameCube's names: the game's own pictures
    const Kind wanted = option();
    SDL_Gamepad* gp = pad_of(port);
    const auto set = aurora::pad::binding_set(uint32_t(port));
    static const std::vector<Binding> none;
    const std::vector<Binding>& all = set ? set->bindings : none;
    if (wanted == Kind::Keyboard) {   // the player's keys, also while a controller has the port
        std::vector<Binding> keys;
        for (int b = PORT_BUTTON_DPAD; b <= PORT_BUTTON_GBA_B; ++b)
            for (const ControlId id : controls_of(b))
                for (const Binding& k : aurora::pad::bindings_for_control(aurora::pad::ProfileTarget::keyboard(uint32_t(port)), id)) keys.push_back(k);
        return key_art(keys, button);
    }
    if (wanted == Kind::Auto && on_keys(port, gp)) return key_art(all, button);
    const Kind kind = wanted != Kind::Auto ? wanted : kind_of(gp);
    if (kind == Kind::GameCube) return std::nullopt;
    if (button == PORT_BUTTON_DPAD) {   // the game's own cross, unless the stick alone moves
        const auto& c = aurora::pad::controls();
        if (!gp || bound<PhysicalInput::GamepadButton>(all, PORT_BUTTON_UP)) return std::nullopt;
        for (const Binding& b : all)
            if (const auto* a = b.input.control.get_if<Axis>(); a && b.target == c.leftX) {
                Axis whole = *a;
                whole.direction = Axis::Direction::Full;
                return stick_art(whole);
            }
        return std::nullopt;
    }
    if (const Binding* b = bound<PhysicalInput::GamepadButton>(all, button)) return pad_art(b->input, kind, wanted == Kind::Auto ? gp : nullptr);
    if (const Binding* a = bound<Axis>(all, button)) return pad_art(a->input, kind, gp);
    if (gp) return std::nullopt;
    const auto in = usual(button);
    return in ? pad_art(*in, kind, nullptr) : std::nullopt;
}

// ---- the textures ------------------------------------------------------------------------------------
constexpr int kSize = 128, kSmallest = 8;   // the picture and its halves, down to this

struct Texture {
    std::unique_ptr<uint8_t[]> data;   // the GPU's copy is made from it when it is first drawn: kept for good
    GXTexObj obj;
};
std::map<std::string, Texture> g_made;   // a player's few buttons

const GXTexObj* texture(const Art& art) {
    const auto [it, fresh] = g_made.try_emplace(art.key());
    Texture& t = it->second;
    if (!fresh) return &t.obj;
    std::vector<uint8_t> bytes;
    int levels = 0;
    for (int n = kSize; n >= kSmallest; n /= 2, ++levels) {
        const std::vector<uint8_t> px = buttonart::draw(art, n);
        for (int ty = 0; ty < n; ty += 4)   // GX_TF_RGBA8: blocks of 4x4, their alpha and red, then their green and blue
            for (int tx = 0; tx < n; tx += 4)
                for (int half = 0; half < 2; ++half)
                    for (int i = 0; i < 16; ++i) {
                        const uint8_t* p = &px[size_t((ty + i / 4) * n + tx + i % 4) * 4];
                        bytes.push_back(half ? p[1] : p[3]);
                        bytes.push_back(half ? p[2] : p[0]);
                    }
    }
    t.data = std::make_unique<uint8_t[]>(bytes.size());
    std::copy(bytes.begin(), bytes.end(), t.data.get());
    GXInitTexObj(&t.obj, t.data.get(), kSize, kSize, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_TRUE);
    GXInitTexObjLOD(&t.obj, GX_LIN_MIP_LIN, GX_LINEAR, 0.0f, float(levels - 1), 0.0f, GX_FALSE, GX_FALSE, GX_ANISO_1);
    ffcc::status::count("button_prompts", "pictures", 1);
    return &t.obj;
}

std::optional<Art> shown(int button, int player) {
    const Kind k = option();
    if (k == Kind::GameCube || (k == Kind::Auto && !ffcc::gbapads::host_input())) return std::nullopt;
    return art_of(button, online() || player < 0 || player > 3 ? 0 : player);
}

}  // namespace

void init() {
    SDL_AddEventWatch(seen, nullptr);
}

const char* name(int button, int player) {
    static std::string s;
    const auto art = shown(button, player);
    s = art && art->shape != Shape::Keys4 && art->shape != Shape::Stick ? art->label : "";
    for (const char c : s)
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) s.clear();
    return s.c_str();
}

}  // namespace ffcc::hud::buttons

extern "C" const GXTexObj* port_button_texture(int button, int player) {
    const auto art = ffcc::hud::buttons::shown(button, player);
    if (!art) return nullptr;
    ffcc::status::count("button_prompts", art->key().c_str(), 1);
    return ffcc::hud::buttons::texture(*art);
}
