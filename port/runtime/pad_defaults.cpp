// See pad_defaults.h.
#include "pad_defaults.h"

#include <aurora/pad.hpp>

#include <array>
#include <vector>
#include <algorithm>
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
