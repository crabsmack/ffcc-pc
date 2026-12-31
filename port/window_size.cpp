// port/window_size.cpp: the default window (port/window_size.h).
#include "window_size.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#pragma comment(lib, "user32")
#else
#include <SDL3/SDL.h>

#include <cmath>
#endif

namespace ffcc::winsize {
namespace {
constexpr int kMinW = 640, kMinH = 480;   // Aurora's smallest window

#ifdef _WIN32
// The monitor's DPI (shcore is loaded, not imported: the exe's import table stays as it is)
UINT dpi_of(HMONITOR mon) {
    UINT dx = 96, dy = 96;
    if (HMODULE m = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        if (auto f = reinterpret_cast<Fn>(GetProcAddress(m, "GetDpiForMonitor")); !f || f(mon, 0, &dx, &dy) != S_OK) dx = 96;
        FreeLibrary(m);
    }
    return dx;
}
#endif
}  // namespace

#ifdef _WIN32
// tools/port/play.py's display() and default_window(), step for step. SDL makes the process per-monitor
// DPI aware when Aurora starts its video, after this: the thread is told so for these calls.
bool default_window(Window& out) {
    const DPI_AWARENESS_CONTEXT old = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    MONITORINFO mi = {sizeof mi};
    RECT f = {};
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    const bool ok = mon && GetMonitorInfoW(mon, &mi) && AdjustWindowRectExForDpi(&f, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi_of(mon));
    if (old) SetThreadDpiAwarenessContext(old);
    if (!ok) return false;
    const int w = (mi.rcWork.right - mi.rcWork.left) - (f.right - f.left);
    const int h = (mi.rcWork.bottom - mi.rcWork.top) - (f.bottom - f.top);
    if (w < kMinW || h < kMinH) return false;
    out = {w, h, static_cast<int>(mi.rcWork.left - f.left), static_cast<int>(mi.rcWork.top - f.top)};
    return true;
}

bool fits(const Window& w) {
    if (w.w < kMinW || w.h < kMinH) return false;
    const DPI_AWARENESS_CONTEXT old = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const RECT r = {w.x, w.y, w.x + w.w, w.y + w.h};
    MONITORINFO mi = {sizeof mi};
    HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
    const bool ok = mon && GetMonitorInfoW(mon, &mi);
    if (old) SetThreadDpiAwarenessContext(old);
    if (!ok) return false;
    const RECT &all = mi.rcMonitor, &work = mi.rcWork;
    constexpr int kReach = 100;
    return w.w <= all.right - all.left && w.h <= all.bottom - all.top && w.x < work.right - kReach && w.x + w.w > work.left + kReach &&
           w.y >= work.top && w.y < work.bottom - kReach;
}
#else
// The frame is the window manager's and known only once a window is up, so room is left for a title bar;
// Wayland names no work area (SDL gives the whole display), so there a panel's room is left too. The
// window manager places the window.
bool default_window(Window& out) {
    constexpr float kTitleBar = 40.0f, kPanel = 48.0f;   // at 100 % scale
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) return false;   // Aurora starts it again for itself
    const SDL_DisplayID id = SDL_GetPrimaryDisplay();
    SDL_Rect all = {}, work = {};
    const bool ok = id && SDL_GetDisplayBounds(id, &all) && SDL_GetDisplayUsableBounds(id, &work);
    const float scale = ok ? SDL_GetDisplayContentScale(id) : 0.0f;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    if (!ok) return false;
    const float room = (work.h == all.h ? kTitleBar + kPanel : kTitleBar) * (scale > 0.0f ? scale : 1.0f);
    const int w = work.w, h = work.h - static_cast<int>(std::ceil(room));
    if (w < kMinW || h < kMinH) return false;
    out = {w, h, -1, -1};
    return true;
}

bool fits(const Window& w) {
    if (w.w < kMinW || w.h < kMinH || !SDL_InitSubSystem(SDL_INIT_VIDEO)) return false;
    SDL_Rect all = {};
    const bool ok = SDL_GetDisplayBounds(SDL_GetPrimaryDisplay(), &all) && w.w <= all.w && w.h <= all.h;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    return ok;
}
#endif
}  // namespace ffcc::winsize
