// port/test_window.h: a check's window stays out of the user's way.
//
// A check's window should never take over
// the screen of whoever uses the machine. Most checks run headless (Aurora's offscreen
// surface); the ones that measure the window itself (a paced timing that presents, the present path's
// pictures, a window's "Not responding", the launcher's window) still open one. FFCC_TEST_WINDOW,
// set by every check (tools/repo.py) and never by play.py or the package, says how:
//
//   cloak       (the checks' default) the window where SDL would put it (the same monitor, so the
//               same DPI and display scale), cloaked by DWM (DWMWA_CLOAK: never drawn on the
//               screen, swapchain and presents unchanged), never activated, no taskbar button
//   offscreen   the window outside every monitor (to the right of, or below, the virtual desktop),
//               never activated, no taskbar button; its DPI is the nearest monitor's, which can
//               differ from the primary's (status test_window_scale_changed)
//   background  on the screen, never activated, no taskbar button, at the bottom of the z-order
//               (behind every other window, seen only where nothing covers it)
//   off / unset the window as play has it (SDL activates it when shown)
//
// Every mode but off: SDL's window is shown without activation (SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN
// 0, and WS_EX_NOACTIVATE set at its WM_CREATE: no focus, no taskbar button, never in Alt-Tab).
// Measured against the on-screen window: perf's logic_fps, missed
// fields and p99, E7's present count and the present log the same in every mode; offscreen alone
// changes the display scale here (a side monitor's DPI), so cloak is the default. Windows only (the
// Linux runs use SDL's dummy video; there only the activation hint is set).
//
// Status (after aurora_initialize; report()): test_window (the mode), test_window_adjusted (top-level
// SDL windows the hook changed), test_window_foreground (1: the game's window was the foreground
// window: never expected with a mode on), test_window_onscreen (1: its rect meets a monitor and it
// isn't cloaked), test_window_cloaked, test_window_rect "x,y,w,h", test_window_scale (SDL's display
// scale of the window), test_window_scale_changed (offscreen: the scale differs from the primary
// monitor's).
#pragma once

namespace ffcc::testwin {
// First thing in main(), before any window: reads FFCC_TEST_WINDOW, sets SDL's hints and the
// thread's window hook (the launcher's window too).
void install();
// A mode is on (FFCC_TEST_WINDOW named one).
bool on();
// offscreen: the client area's top-left for a w x h window (Aurora's windowPosX/Y), false otherwise
// (or when no off-screen spot was found).
bool offscreen_pos(int w, int h, int& x, int& y);
// After the window exists (aurora_initialize): the status keys above.
void report(void* sdl_window);
}  // namespace ffcc::testwin
