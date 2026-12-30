// port/p5/screenshot.h: the screenshot key (G3: "screenshot").
//
// The option screenshot_key (port/options.cpp: off | F12 | F11 | F10 | F9 | PrintScreen; play's default
// F12) names the key. A press asks for the next present's readback (Aurora patch 0011: the picture as
// the window gets it, the GBA panes and HUD composited, at the window's size) and writes it as a PNG
// to <user>/screenshots/ffcc-YYYYMMDD-HHMMSS-NNN.png. Render-only: nothing reaches the game (a key the
// game never sees; the readback copies the present, after the frame). The PNG is compressed and written on a
// thread of its own, so the game goes on meanwhile.
//
// Env (tests only): FFCC_SCREENSHOT_PRESS=ROW[,ROW..] presses the key (an SDL key event through the
// window's queue, the same path as a real press) at the VI wait of those game frames
// (tools/port/visual_pictures.py --part screenshot). Status: screenshot_key, screenshot_presses (key
// events handled), screenshots_written, screenshot_items ("seq:WxH:file" per picture), screenshot_error,
// screenshot_shared (pictures taken from the present log's stream).
//
// With FFCC_PRESENT_LOG streaming the next present, Aurora refuses a second readback (one at a time); the
// press then takes that present's picture from the stream (port/present_log.h want/take), so a test can
// compare the PNG with the same run's logged present. Two runs of one replay are not the same picture
// everywhere (the 2026-12-03 addendum: a box at the top of the dungeon picture differs run
// to run), so the check stays within one run.
#pragma once

#include <string>

union SDL_Event;

namespace ffcc::shot {

void init(const std::string& user);
// Every SDL event the window delivers (port/main.cpp pump()).
void on_event(const SDL_Event& ev);
// At the VI wait of game frame `row`, before the window's events are pumped: the test presses.
void before_pump(long long row);
// After each present: collects a finished readback, writes the PNG, retries a press the readback refused.
void after_present();
// At exit: a few more presents via `present` while a picture is still being read back.
void finish(void (*present)());
// port/p5/photo.h: photo mode's capture through the same path, the key bound or not
// (status screenshot_requests); busy() while a picture is asked and not yet copied; is_key(): the
// screenshot key's scancode (photo mode leaves that key to this module); taken(): pictures copied so far.
void request();
bool busy();
bool is_key(int scancode);
long long taken();

}  // namespace ffcc::shot
