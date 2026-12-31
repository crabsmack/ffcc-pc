// port/p5/window_keep.h: the game's window comes back as the player left it: its size, its place (Windows), maximized,
// full screen. In <user>/window.txt, "w h x y maximized fullscreen"; w and h 0 for a window still at the default size
// (port/window_size.h), which then follows the display. Only in a window whose size nothing names (no FFCC_WINDOW);
// a check's window (FFCC_TEST_WINDOW) only with FFCC_WINDOW_KEEP=1. Status: window_kept, what the start took.
#pragma once

struct SDL_Window;

namespace ffcc::winkeep {
struct Kept {
    int w = 0, h = 0, x = 0, y = 0;
    bool placed = false, maximized = false, fullscreen = false;
};
// Before the window: what is kept, its size only while the display still has room for it.
Kept load(const char* user_dir, int default_w, int default_h);
void start(SDL_Window* window, const Kept& kept);   // after it: its place, maximized
void sample();   // each event pump: the plain window's size and place
void save();     // at the end
}  // namespace ffcc::winkeep
