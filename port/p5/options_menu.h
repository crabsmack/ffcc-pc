// port/p5/options_menu.h: the options, changed while playing (a player's request; which option may change
// and why).
//
// The option options_menu names the key (Esc in play; in photo mode it leaves that); on a controller the right stick's click, held. A sheet in the
// launcher's look over the left of the picture, in sections that fold (folded at the game's start): up and down choose, left and right change, B, Esc or the key closes; or the
// mouse. A change holds at once, or from the next start (the row says so), and is kept in <user>/settings.ini, the launcher's
// file.
//
// Offline the game stands still meanwhile: port/main.cpp stays in its VI wait, between two frames, and presents the
// last picture again with the overlays (Aurora's present hold), so no game code, field or virtual time passes. A change the
// game must draw (Row::redraw) lets it run a few frames. Online nothing stops: the sheet is drawn over a game that goes on.
//
// "Quit game", the last row (up from the first reaches it), asks once and then ends as closing the window does, which waits
// for a save being written (port/main.cpp close_asked); offline the game goes on meanwhile.
//
// While it is open an input layer between ImGui's and the game's takes every device (aurora/input.hpp): the game's pads
// read as at rest, and a button still held when it closes stays unseen until it is pressed again.
//
// FFCC_OPTIONS_MENU_SCRIPT=ROW:STEP,STEP;ROW:.. (checks: rows stand still while the game does, so FFCC_TEST_PADS can't
// reach it): from the VI wait of game frame ROW one step a present: a key by SDL's name (F1, Down, Left, Escape; +KEY only down, -KEY only up), shot (a
// screenshot, needs screenshot_key), wait:N, sleep:MS; "pad ACTION ARGS", an action of FFCC_TEST_PADS (gba_pads.h); "mouse move|down|up X Y"
// and "mouse wheel N" in the window's units; "size W H", the window; close (its X).
#pragma once

#include <aurora/aurora.h>

#include <string>

namespace ffcc::optmenu {

void configure(AuroraConfig& config);   // after the other overlays: the menu's letters, beside the fonts they load
// apply: an option port/main.cpp itself reads changed
void init(const std::string& user, const char* disc, void (*apply)(const char* name));
void before_pump(long long row);        // only the game's VI wait: elsewhere the key does nothing
void after_pump();
bool open();
bool paused();                          // stay in the VI wait
bool holds_raw();                       // a reader of the devices themselves gets nothing: open, or a button held since
void compose();                         // each present, over the other overlays

}  // namespace ffcc::optmenu
