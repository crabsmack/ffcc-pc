// port/p7/npc_view.cpp: the option
// mes_windows (port/options.cpp; presentation, free per peer): with `own`, in an online session each
// peer draws its own player's message window larger (port_mes_window_zoom below) and the other
// players' windows as small indicators (game/src/mesmenu.cpp CMesMenu::onDraw, TARGET_PC). Draw-only:
// CMesMenu::onCalc, the windows' state and their buttons are untouched, so a run with it is trace-equal
// to one without.
//
// The local seat: FFCC_NET_SEAT while FFCC_NET is on (port/p6/net.h); FFCC_MES_LOCAL_SEAT=S names it
// for a test off line. Without either, `own` draws every window (a shared TV has no "own").
// FFCC_MES_PLANT_SEAT=1 (NT5's control) takes the next seat as the local one.
// Status: mes_windows_full {"seatN": draws}, mes_windows_indicator {"seatN": draws}, mes_windows_local,
// mes_windows_zoomed {"seatN": draws scaled}, mes_windows_own_scale_milli, mes_windows_rect_seatN (the open
// window's last rect: the game's x y w h, then as drawn, then the scale).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../options.h"
#include "../p5/picture.h"
#include "../status.h"

namespace {
int g_local = -2;   // -2 not read, -1 none (every window drawn)

int local_seat() {
    if (g_local != -2) return g_local;
    g_local = -1;
    if (ffcc::options::get("mes_windows") != "own") return g_local;
    const char* t = std::getenv("FFCC_MES_LOCAL_SEAT");
    const char* net = std::getenv("FFCC_NET");
    if (t && *t) {
        g_local = std::atoi(t);
    } else if (net && *net && std::strcmp(net, "0") != 0) {
        const char* s = std::getenv("FFCC_NET_SEAT");
        g_local = s && *s ? std::atoi(s) : 0;
    }
    if (g_local >= 0) {
        if (const char* p = std::getenv("FFCC_MES_PLANT_SEAT"); p && !std::strcmp(p, "1")) g_local = (g_local + 1) % 8;
        ffcc::status::set("mes_windows_local", static_cast<long long>(g_local));
    }
    return g_local;
}
}  // namespace

extern "C" void port_mes_windows_changed(void) { g_local = -2; }   // the option, during the game

extern "C" int port_mes_window_view(int seat) {
    const int local = local_seat();
    if (local < 0 || seat < 0) return 0;
    char key[8];
    std::snprintf(key, sizeof key, "seat%d", seat);
    if (seat == local) {
        ffcc::status::count("mes_windows_full", key);
        return 1;
    }
    ffcc::status::count("mes_windows_indicator", key);
    return 2;
}

// The own window larger: the local seat's window, its text and its
// name/item label drawn scaled about the window's corner on the screen's side (it grows toward the
// middle), by FFCC_MES_OWN_SCALE (default 1.25; 1 = the game's size), less where the scaled window or
// its label would leave the 640x448 screen (a 16-unit margin). Through port/p5/picture.cpp's 2D zoom:
// the game's own draw calls, draw-only. Returns the scale used.
namespace {
float own_scale() {
    static const float s = [] {
        const char* e = std::getenv("FFCC_MES_OWN_SCALE");
        const float v = e && *e ? static_cast<float>(std::atof(e)) : 1.25f;
        const float r = v >= 1.0f && v <= 2.0f ? v : 1.25f;
        ffcc::status::set("mes_windows_own_scale_milli", static_cast<long long>(r * 1000.0f + 0.5f));
        return r;
    }();
    return s;
}
}  // namespace

extern "C" float port_mes_window_zoom(int seat, int maskX, int maskY, float drawX, float drawY, float width, float height,
                                      float fullW, float fullH) {
    float s = own_scale();
    if (s <= 1.0f || fullW <= 0.0f || fullH <= 0.0f) return 1.0f;
    const float ax = maskX ? drawX + width : drawX;    // the corner that stays: on the screen's side
    const float ay = maskY ? drawY + height : drawY;
    const float m = 16.0f, label = 48.0f;              // the name/item label: 48 units past the anchored edge
    s = std::fmin(s, maskX ? (ax - m) / fullW : (640.0f - m - ax) / fullW);
    s = std::fmin(s, maskY ? (ay - m) / fullH : (448.0f - m - ay) / fullH);
    s = std::fmin(s, maskY ? (448.0f - ay) / label : ay / label);
    if (s <= 1.0f) return 1.0f;
    port_p5_2d_zoom(ax, ay, s);
    char key[8];
    std::snprintf(key, sizeof key, "seat%d", seat);
    ffcc::status::count("mes_windows_zoomed", key);
    if (width == fullW && height == fullH) {   // the open window: its rect as drawn, in the game's 640x448
        char rect[96];
        const float x0 = maskX ? ax - s * fullW : ax, y0 = maskY ? ay - s * fullH : ay;
        std::snprintf(rect, sizeof rect, "%.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.3f", drawX, drawY, fullW, fullH, x0, y0,
                      s * fullW, s * fullH, s);
        char k2[32];
        std::snprintf(k2, sizeof k2, "mes_windows_rect_seat%d", seat);
        ffcc::status::set(k2, rect);   // "x y w h (the game's) x y w h (drawn) scale"
    }
    return s;
}

extern "C" void port_mes_window_zoom_end(void) { port_p5_2d_zoom(0.0f, 0.0f, 1.0f); }

// another player's window, drawn for the game's memory alone: the 2D shrunk to a point left of and above the
// picture
extern "C" void port_mes_window_hide(void) { port_p5_2d_zoom(-8000.0f, -8000.0f, 1.0f / 1024.0f); }
