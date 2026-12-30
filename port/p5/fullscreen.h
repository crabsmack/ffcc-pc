// port/p5/fullscreen.h: F11 switches between the window and full
// screen. SDL's desktop full screen, as FFCC_FULLSCREEN=1 starts in; the window comes back at its size and place. The
// picture follows the window's size as when it is resized, and nothing reaches the game. screenshot_key=F11 keeps the
// key for screenshots. Off headless.
//
// Env (tests only): FFCC_FULLSCREEN_PRESS=ROW[,ROW..] presses F11 (an SDL key event through the window's queue) at the
// VI wait of those game frames (tools/port/aspect_tests.py). Status: fullscreen_presses, and with the env
// fullscreen_log ("row:0|1:WxH", the window's size in pixels, the window at the first frame and at each change).
#pragma once

union SDL_Event;

namespace ffcc::fullscreen {

void init(bool headless);
// Every SDL event the window delivers (port/main.cpp pump()).
void on_event(const SDL_Event& ev);
// At the VI wait of game frame `row`, before the window's events are pumped: the test presses.
void before_pump(long long row);

}  // namespace ffcc::fullscreen
