// port/hud/buttons.h: the buttons the game's own texts and command display show, as the player's (the option button_prompts).
// The game draws them from its textures as the GameCube's, or the GBA's in multiplayer; its drawing sites
// (game/src/mes.cpp, ringmenu.cpp, cmake.cpp, TARGET_PC) ask here first.
//   auto       what is bound to that button now (the Controls page), on the controller or the keyboard, whichever the player
//              used last; a GameCube controller keeps the game's own pictures
//   gamecube   the game's own, always
//   xbox, playstation, switch, keyboard   that kind's pictures, whatever is connected
// Online every text shows this window's player's. A replay (nobody's hands on a controller) shows the game's own unless a kind
// is named, so recorded pictures stay as they were. Drawing only: no game memory is written, and the texts keep their widths,
// so players with different choices play together. A texture pack's own buttons need gamecube: these are drawn in their place.
#pragma once

#include <dolphin/gx.h>

// The cells of the game's sheet (dvd/menu/common.tex, "button"), in its order
enum PortButton {
    PORT_BUTTON_DPAD, PORT_BUTTON_UP, PORT_BUTTON_RIGHT, PORT_BUTTON_DOWN, PORT_BUTTON_LEFT,
    PORT_BUTTON_Y, PORT_BUTTON_X, PORT_BUTTON_L, PORT_BUTTON_R, PORT_BUTTON_A,
    PORT_BUTTON_B, PORT_BUTTON_GBA_L, PORT_BUTTON_GBA_R, PORT_BUTTON_GBA_A, PORT_BUTTON_GBA_B
};

extern "C" {
// The picture for `button` of player `player` (0-3), a square texture; null: the game draws its own.
const GXTexObj* port_button_texture(int button, int player);
// buttons_game.cpp: draws it round (cx, cy), `size` wide, with the game's colour and alpha as set, then sets the menu texture
// `tex` again. 0: nothing drawn, the game draws its own.
int port_button_draw(int tex, int button, int player, float cx, float cy, float size);
}

namespace ffcc::hud::buttons {
void init();   // from the start, so that the device used last is known when the first text comes
// The same button's name, for the port's own menus; "" when it has no short one, or the game's own stay.
const char* name(int button, int player);
}  // namespace ffcc::hud::buttons
