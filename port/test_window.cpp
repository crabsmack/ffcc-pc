// port/test_window.cpp: a check's window stays out of the user's way (port/test_window.h).
#include "test_window.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

#include "status.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi")
#pragma comment(lib, "user32")
#endif

namespace ffcc::testwin {
namespace {

enum class Mode { Off, Cloak, Offscreen, Background };
Mode g_mode = Mode::Off;
const char* g_name = "off";
int g_adjusted = 0;

#ifdef _WIN32
HHOOK g_hook = nullptr;

// SDL's own top-level windows only (class "SDL_app"; never its message-only helper, an IME window or
// a dialog)
bool target(HWND h) {
    if (GetWindowLongPtrW(h, GWL_STYLE) & WS_CHILD) return false;
    if (GetAncestor(h, GA_PARENT) != GetDesktopWindow()) return false;
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 63);
    return !std::wcscmp(cls, L"SDL_app");
}

// Before the window procedure sees each sent message on this thread: WM_CREATE (the window exists,
// hidden: Aurora and the launcher create it with SDL_WINDOW_HIDDEN, or SDL shows it after creating it)
// and WM_SHOWWINDOW (about to be shown)
LRESULT CALLBACK on_message(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION) {
        const CWPSTRUCT* m = reinterpret_cast<const CWPSTRUCT*>(l);
        if (m->message == WM_CREATE && target(m->hwnd)) {
            // never activated by a click or a show; WS_EX_NOACTIVATE also keeps it off the taskbar and
            // out of Alt-Tab. It changes no frame metric, so the client area is the size asked for.
            SetWindowLongPtrW(m->hwnd, GWL_EXSTYLE, GetWindowLongPtrW(m->hwnd, GWL_EXSTYLE) | WS_EX_NOACTIVATE);
            if (g_mode == Mode::Cloak) {
                BOOL cloak = TRUE;
                DwmSetWindowAttribute(m->hwnd, DWMWA_CLOAK, &cloak, sizeof cloak);
            }
            ++g_adjusted;
        } else if (m->message == WM_SHOWWINDOW && m->wParam && g_mode == Mode::Background && target(m->hwnd)) {
            // still hidden: shown at the bottom of the z-order, never drawn over the user's windows
            SetWindowPos(m->hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
    return CallNextHookEx(g_hook, code, w, l);
}

struct Monitors {
    RECT r[16] = {};
    HMONITOR h[16] = {};
    int n = 0;
    RECT box = {};   // the virtual desktop
    HMONITOR primary = nullptr;
};

BOOL CALLBACK add_monitor(HMONITOR h, HDC, LPRECT r, LPARAM p) {
    Monitors& m = *reinterpret_cast<Monitors*>(p);
    if (m.n < 16) {
        m.r[m.n] = *r;
        m.h[m.n++] = h;
    }
    if (m.n == 1) m.box = *r;
    m.box.left = r->left < m.box.left ? r->left : m.box.left;
    m.box.top = r->top < m.box.top ? r->top : m.box.top;
    m.box.right = r->right > m.box.right ? r->right : m.box.right;
    m.box.bottom = r->bottom > m.box.bottom ? r->bottom : m.box.bottom;
    MONITORINFO mi = {sizeof mi};
    if (GetMonitorInfoW(h, &mi) && (mi.dwFlags & MONITORINFOF_PRIMARY)) m.primary = h;
    return TRUE;
}

// Physical pixels whatever the process's DPI awareness at the call (SDL sets per-monitor v2 when it
// starts its video; before that the thread is told so for the call)
Monitors monitors() {
    const DPI_AWARENESS_CONTEXT old = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    Monitors m;
    EnumDisplayMonitors(nullptr, nullptr, add_monitor, reinterpret_cast<LPARAM>(&m));
    if (old) SetThreadDpiAwarenessContext(old);
    return m;
}

bool meets(const RECT& a, const RECT& b) {
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}
#endif

}  // namespace

void install() {
    const char* v = std::getenv("FFCC_TEST_WINDOW");
    if (!v || !*v || !std::strcmp(v, "off") || !std::strcmp(v, "0")) return;
    if (!std::strcmp(v, "cloak")) g_mode = Mode::Cloak;
    else if (!std::strcmp(v, "offscreen")) g_mode = Mode::Offscreen;
    else if (!std::strcmp(v, "background")) g_mode = Mode::Background;
    else {
        std::fprintf(stderr, "[port] FFCC_TEST_WINDOW=%s: not cloak, offscreen, background or off; cloak taken\n", v);
        g_mode = Mode::Cloak;
    }
    g_name = g_mode == Mode::Cloak ? "cloak" : g_mode == Mode::Offscreen ? "offscreen" : "background";
    SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_RAISED, "0");
#ifdef _WIN32
    g_hook = SetWindowsHookExW(WH_CALLWNDPROC, on_message, nullptr, GetCurrentThreadId());
    if (!g_hook) std::fprintf(stderr, "[port] FFCC_TEST_WINDOW: SetWindowsHookEx failed (%lu)\n", GetLastError());
#endif
}

bool on() { return g_mode != Mode::Off; }

bool offscreen_pos(int w, int h, int& x, int& y) {
#ifdef _WIN32
    if (g_mode != Mode::Offscreen) return false;
    const Monitors m = monitors();
    if (!m.n) return false;
    RECT p = m.r[0];
    for (int i = 0; i < m.n; ++i)
        if (m.h[i] == m.primary) p = m.r[i];
    // the frame's margin around the client area (generous: the caption at 200% DPI is under 64 px)
    constexpr int kFrame = 96;
    struct Spot {
        int x, y;
    };
    // Aurora takes only x, y >= 0 (else SDL places the window), so right of or below the desktop
    const Spot spots[] = {{m.box.right + kFrame, p.top > 0 ? p.top : 0}, {p.left > 0 ? p.left : 0, m.box.bottom + kFrame},
                          {m.box.right + kFrame, m.box.bottom + kFrame}};
    int pick = -1;
    for (int i = 0; i < 3; ++i) {
        const RECT r = {spots[i].x - kFrame, spots[i].y - kFrame, spots[i].x + w + kFrame, spots[i].y + h + kFrame};
        bool clear = true;
        for (int k = 0; k < m.n; ++k) clear = clear && !meets(r, m.r[k]);
        if (!clear) continue;
        if (pick < 0) pick = i;
        // the primary monitor nearest keeps its DPI (where SDL would have put the window)
        if (MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST) == m.primary) {
            pick = i;
            break;
        }
    }
    if (pick < 0) return false;
    x = spots[pick].x;
    y = spots[pick].y;
    return true;
#else
    (void)w, (void)h, (void)x, (void)y;
    return false;
#endif
}

void report(void* sdl_window) {
    ffcc::status::set("test_window", g_name);
    if (g_mode == Mode::Off || !sdl_window) return;
    SDL_Window* win = static_cast<SDL_Window*>(sdl_window);
    ffcc::status::set("test_window_adjusted", static_cast<long long>(g_adjusted));
    const float scale = SDL_GetWindowDisplayScale(win);
    char text[64];
    std::snprintf(text, sizeof text, "%.4f", scale);
    ffcc::status::set("test_window_scale", text);
    const float primary = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    ffcc::status::set("test_window_scale_changed", static_cast<long long>(primary > 0.0f && scale != primary));
#ifdef _WIN32
    HWND h = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(win), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!h) return;
    ffcc::status::set("test_window_foreground", static_cast<long long>(GetForegroundWindow() == h));
    BOOL cloaked = FALSE;
    DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    ffcc::status::set("test_window_cloaked", static_cast<long long>(cloaked != FALSE));
    const DPI_AWARENESS_CONTEXT old = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    RECT r = {};
    GetWindowRect(h, &r);
    if (old) SetThreadDpiAwarenessContext(old);
    std::snprintf(text, sizeof text, "%ld,%ld,%ld,%ld", r.left, r.top, r.right - r.left, r.bottom - r.top);
    ffcc::status::set("test_window_rect", text);
    const Monitors m = monitors();
    bool seen = false;
    for (int k = 0; k < m.n; ++k) seen = seen || meets(r, m.r[k]);
    ffcc::status::set("test_window_onscreen", static_cast<long long>(seen && !cloaked && IsWindowVisible(h)));
#endif
}

}  // namespace ffcc::testwin
