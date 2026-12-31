// port/window_size.h: the window a start opens when nothing names a size (no FFCC_WINDOW).
//
// The window's pixel size is also the internal resolution (Aurora's EFB follows it), so a small default
// is a low-resolution game. Until 2026-12-27 only tools/port/play.py chose a size (its default_window)
// and the package opened Aurora's smallest window, 640x480, on any display. This is the same rule in the
// program: the client area fills the primary display's work area (the screen less the taskbar or panel)
// inside a normal window's frame.
#pragma once

namespace ffcc::winsize {
struct Window {
    int w = 0, h = 0;     // the client area: physical pixels on Windows, SDL's window units on Linux
    int x = -1, y = -1;   // its top-left; -1: the window manager places it (Linux)
};
// False (out unchanged) when the display can't be read, or its work area is under 640x480 inside the frame.
bool default_window(Window& out);
// A window of this size at this place still has room on a display, its title bar in reach (Linux: the size alone).
bool fits(const Window& w);
}  // namespace ffcc::winsize
