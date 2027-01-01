// See pad_defaults.h.
#include "pad_defaults.h"

#include <aurora/input.hpp>
#include <aurora/pad.hpp>

#include <array>
#include <vector>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>

namespace ffcc::pads {

aurora::binding::ControlId action(int which) {
    using namespace aurora::binding;
    static const ControlId map = register_control({.name = "ffcc.map", .kind = ControlKind::Button});
    static const auto commands = [] {
        std::array<ControlId, kCommands> c;
        for (int i = 0; i < kCommands; ++i) c[i] = register_control({.name = "ffcc.command" + std::to_string(i + 1), .kind = ControlKind::Button});
        return c;
    }();
    return which == kMapAction ? map : commands[size_t(which - 1)];
}

void set_controller_defaults(bool enhanced) {
    using namespace aurora::binding;
    for (int i = 1; i <= kCommands; ++i) (void)action(i);
    const auto& c = aurora::pad::controls();
    std::vector<Binding> all;
    const auto on = [&](SDL_GamepadButton button, ControlId target, float scale = 1.0f) {
        Binding b;
        b.input.control = PhysicalInput::GamepadButton{button};
        b.target = target;
        b.scale = scale;
        all.push_back(b);
    };
    const auto push = [&](SDL_GamepadAxis axis, PhysicalInput::GamepadAxis::Direction to, ControlId target) {
        Binding b;
        b.input.control = PhysicalInput::GamepadAxis{axis, to};
        b.target = target;
        all.push_back(b);
    };
    if (!enhanced) on(SDL_GAMEPAD_BUTTON_BACK, action(kMapAction));
    else {
        // A button for each command, the first one Use's own; the right stick has what they displaced
        using enum PhysicalInput::GamepadAxis::Direction;
        on(SDL_GAMEPAD_BUTTON_SOUTH, c.a), on(SDL_GAMEPAD_BUTTON_EAST, c.b);
        on(SDL_GAMEPAD_BUTTON_SOUTH, action(1)), on(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, action(2)), on(SDL_GAMEPAD_BUTTON_WEST, action(3));
        on(SDL_GAMEPAD_BUTTON_NORTH, action(4)), on(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, action(5));
        push(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, Positive, action(6)), push(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, Positive, action(7));
        push(SDL_GAMEPAD_AXIS_RIGHTY, Positive, action(8)), push(SDL_GAMEPAD_AXIS_RIGHTY, Negative, c.x);
        for (const ControlId l : {c.l, c.triggerL}) push(SDL_GAMEPAD_AXIS_RIGHTX, Negative, l);
        for (const ControlId r : {c.r, c.triggerR}) push(SDL_GAMEPAD_AXIS_RIGHTX, Positive, r);
        on(SDL_GAMEPAD_BUTTON_BACK, c.y), on(SDL_GAMEPAD_BUTTON_LEFT_STICK, action(kMapAction));
        // no scale: none, where a controller has one of its own
        for (const ControlId none : {c.rightX, c.rightY, c.z}) on(SDL_GAMEPAD_BUTTON_GUIDE, none, 0.0f);
    }
    aurora::pad::set_default_controller_bindings(std::move(all));
}

static std::string read_text(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return f ? std::string(std::istreambuf_iterator<char>(f), {}) : std::string();
}

// where the controllers' list is in an input.json, its brackets not counted
static bool controllers_list(const std::string& s, size_t& at, size_t& n) {
    const std::string key = "\n  \"controllers\": [";
    const size_t a = s.find(key);
    if (a == std::string::npos) return false;
    at = a + key.size();
    if (at < s.size() && s[at] == ']') return n = 0, true;
    const size_t b = s.find("\n  ]", at);
    n = b == std::string::npos ? 0 : b - at;
    return b != std::string::npos;
}

bool swap_layouts(const std::filesystem::path& dir, const std::string& from, const std::string& to) {
    std::string s = read_text(dir / "input.json");
    size_t at = 0, n = 0, kept_at = 0, kept_n = 0;
    if (from == to || !controllers_list(s, at, n)) return false;
    std::ofstream(dir / ("input-" + from + ".json"), std::ios::binary) << s;
    const std::string kept = read_text(dir / ("input-" + to + ".json"));
    std::string list;
    if (controllers_list(kept, kept_at, kept_n)) list = kept.substr(kept_at, kept_n);
    s.replace(at, n, list);
    if (list.empty()) {   // "[" and "]" on one line, as Aurora writes an empty list
        if (const size_t end = s.find(']', at); end != std::string::npos) s.erase(at, end - at);
    } else if (s.compare(at + list.size(), 1, "]") == 0) {
        s.insert(at + list.size(), "\n  ");
    }
    std::ofstream(dir / "input.json", std::ios::binary) << s;
    return true;
}

// but Z: z_input_taken
static std::array<aurora::binding::ControlId, 17> gamecube_controls() {
    const auto& c = aurora::pad::controls();
    return {c.a, c.b, c.x, c.y, c.start, c.l, c.r, c.up, c.down, c.left, c.right, c.leftX, c.leftY, c.rightX,
            c.rightY, c.triggerL, c.triggerR};
}

bool map_input_taken(uint32_t port) {
    const auto mine = aurora::pad::bindings_for_control(port, action(kMapAction));
    for (const auto id : gamecube_controls())
        for (const auto& o : aurora::pad::bindings_for_control(port, id))
            if (std::any_of(mine.begin(), mine.end(), [&](const auto& m) { return aurora::binding::same_input(m.input, o.input); })) return true;
    return false;
}

bool z_input_taken(uint32_t port) {
    const auto z = aurora::pad::bindings_for_control(port, aurora::pad::controls().z);
    for (int i = kMapAction; i <= kCommands; ++i)
        for (const auto& o : aurora::pad::bindings_for_control(port, action(i)))
            if (o.scale != 0 && std::any_of(z.begin(), z.end(), [&](const auto& m) { return aurora::binding::same_input(m.input, o.input); })) return true;
    return false;
}

static SDL_JoystickID s_touch = 0;
static bool s_touch_bound = false;

void touch_pad(SDL_JoystickID id) { s_touch = id, s_touch_bound = false; }
void touch_gone(SDL_JoystickID id) {
    if (id == s_touch) s_touch = 0;
}

bool touch(uint32_t port) {
    const auto source = s_touch ? aurora::pad::port_controller(port) : aurora::input::SourceId{};
    return source && aurora::input::gamepad_for_source(source) == s_touch;
}

void touch_bind(bool again) {
    using namespace aurora::binding;
    if (again) s_touch_bound = false;
    const auto source = s_touch && !s_touch_bound ? aurora::input::source_for_gamepad(s_touch) : aurora::input::SourceId{};
    if (!source) return;
    const auto& c = aurora::pad::controls();
    const auto on = [&](ControlId target, std::initializer_list<SDL_GamepadButton> buttons) {
        std::vector<Binding> all;
        for (const SDL_GamepadButton button : buttons) all.push_back({.input = {.control = PhysicalInput::GamepadButton{button}}, .target = target});
        s_touch_bound = aurora::pad::set_binding(aurora::pad::ProfileTarget::controller(source), target, std::move(all));   // none: it has no such button
    };
    const auto stick = [&](ControlId target, SDL_GamepadAxis axis, float scale) {
        Binding b{.input = {.control = PhysicalInput::GamepadAxis{axis, PhysicalInput::GamepadAxis::Direction::Full}}, .target = target};
        b.scale = scale;
        aurora::pad::set_binding(aurora::pad::ProfileTarget::controller(source), target, {b});
    };
    stick(c.leftX, SDL_GAMEPAD_AXIS_LEFTX, 1.0f), stick(c.leftY, SDL_GAMEPAD_AXIS_LEFTY, -1.0f);
    for (const ControlId none : {c.z, c.up, c.down, c.left, c.right, c.rightX, c.rightY}) on(none, {});
    for (int i = 1; i <= kCommands; ++i) on(action(i), {});
    on(c.a, {SDL_GAMEPAD_BUTTON_SOUTH}), on(c.x, {SDL_GAMEPAD_BUTTON_EAST}), on(c.b, {SDL_GAMEPAD_BUTTON_WEST}), on(c.y, {SDL_GAMEPAD_BUTTON_NORTH});
    on(c.start, {SDL_GAMEPAD_BUTTON_START}), on(action(kMapAction), {SDL_GAMEPAD_BUTTON_BACK});
    for (const ControlId l : {c.l, c.triggerL}) on(l, {SDL_GAMEPAD_BUTTON_MISC3});
    for (const ControlId r : {c.r, c.triggerR}) on(r, {SDL_GAMEPAD_BUTTON_MISC4});
}

void set_keyboard_defaults(uint32_t port) {
    using aurora::binding::Binding;
    using aurora::binding::PhysicalInput;
    const auto& c = aurora::pad::controls();
    const auto k = [](SDL_Scancode s, aurora::binding::ControlId t, float scale = 1.0f) {
        Binding b;
        b.input.control = PhysicalInput::Key{s};
        b.target = t;
        b.scale = scale;
        return b;
    };
    if (port == 0)
        aurora::pad::set_default_keyboard_bindings(0, {
            k(SDL_SCANCODE_D, c.leftX), k(SDL_SCANCODE_A, c.leftX, -1.0f), k(SDL_SCANCODE_W, c.leftY), k(SDL_SCANCODE_S, c.leftY, -1.0f),
            k(SDL_SCANCODE_L, c.rightX), k(SDL_SCANCODE_J, c.rightX, -1.0f), k(SDL_SCANCODE_I, c.rightY), k(SDL_SCANCODE_K, c.rightY, -1.0f),
            k(SDL_SCANCODE_UP, c.up), k(SDL_SCANCODE_DOWN, c.down), k(SDL_SCANCODE_LEFT, c.left), k(SDL_SCANCODE_RIGHT, c.right),
            k(SDL_SCANCODE_SPACE, c.a), k(SDL_SCANCODE_LSHIFT, c.b), k(SDL_SCANCODE_F, c.x), k(SDL_SCANCODE_R, c.y),
            k(SDL_SCANCODE_C, c.z), k(SDL_SCANCODE_Q, c.l), k(SDL_SCANCODE_E, c.r), k(SDL_SCANCODE_RETURN, c.start),
            k(SDL_SCANCODE_M, action(kMapAction)),
        });
    else if (port == 1)
        aurora::pad::set_default_keyboard_bindings(1, {
            k(SDL_SCANCODE_KP_8, c.up), k(SDL_SCANCODE_KP_5, c.down), k(SDL_SCANCODE_KP_4, c.left), k(SDL_SCANCODE_KP_6, c.right),
            k(SDL_SCANCODE_KP_0, c.a), k(SDL_SCANCODE_KP_PERIOD, c.b), k(SDL_SCANCODE_KP_ENTER, c.start), k(SDL_SCANCODE_KP_PLUS, c.z),
            k(SDL_SCANCODE_KP_7, c.l), k(SDL_SCANCODE_KP_9, c.r),
        });
}

}  // namespace ffcc::pads
