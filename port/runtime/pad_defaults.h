// port/runtime/pad_defaults.h: the keyboard's default keys, one table for the game (gba_pads.cpp init) and the
// launcher's Controls page (port/online/controls_page.cpp). Aurora has none of its own; a binding in input.json for
// the same control replaces one. Player 1 (tools/port/play.py's KEYBOARD, the same keys): W A S D the control stick,
// the arrows the D-pad, I J K L the C-stick, Space A, Left Shift B, F X, R Y, C Z, Q / E L / R, Enter START; in
// multiplayer they become the GBA's keys as a controller's do (gba_keys). Player 2 (multiplayer), the keypad: 8 4 5 6
// up left down right, 0 A, . B, Enter START, + Z (GBA Select), 7 / 9 L / R. Players 3 and 4 have none.
// Also the port's own actions, beside the GameCube's controls in the same input.json: show or hide the map
// (port/hud/maptoggle.h) and the command list's slots 1-8 (port/runtime/cmd_request.h).
#pragma once

#include <SDL3/SDL_gamepad.h>
#include <aurora/binding.hpp>

#include <cstdint>

namespace ffcc::pads {

void set_keyboard_defaults(uint32_t port);   // 0-3
// every controller's, beside Aurora's: the classic layout, or the enhanced one, which has buttons for commands too (the
// option controls_layout). In both the menu is on Y and the map on Back
void set_controller_defaults(bool enhanced);

constexpr int kMapAction = 0;                             // action(): the map
constexpr int kCommands = 8;                              // action(1) to action(8): command slots 1-8
aurora::binding::ControlId action(int which);
// The input that made player `port`'s map button go down is also one of their GameCube controls (a layout saved before
// the map had a button, or a controller whose left shoulder is L): that control has it
bool map_input_taken(uint32_t port);
// Z's, though, is the action's: Aurora puts Z on a controller's Back, and the map is there (a GameCube controller has a Z of
// its own, and that is still the menu)
bool z_input_taken(uint32_t port);

}  // namespace ffcc::pads
