// port/p5/fullscreen.cpp: F11, full screen (contract in fullscreen.h).
#include "fullscreen.h"

#include <SDL3/SDL.h>
#include <aurora/aurora.h>
#include <dolphin/vi.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../debug/played_log.h"
#include "../status.h"
#include "screenshot.h"

namespace ffcc::fullscreen {
namespace {

bool g_on = false;
const char* g_test = nullptr;   // what is left of FFCC_FULLSCREEN_PRESS
long long g_presses = 0;
int g_last_full = -1;
unsigned g_last_w = 0, g_last_h = 0;

}  // namespace

void init(bool headless) {
    g_on = !headless;
    const char* t = std::getenv("FFCC_FULLSCREEN_PRESS");
    g_test = g_on && t && *t ? t : nullptr;
}

void on_event(const SDL_Event& ev) {
    if (!g_on || ev.type != SDL_EVENT_KEY_DOWN || ev.key.repeat || ev.key.scancode != SDL_SCANCODE_F11 ||
        ffcc::shot::is_key(SDL_SCANCODE_F11))
        return;
    VISetWindowFullscreen(!VIGetWindowFullscreen());
    ffcc::status::set("fullscreen_presses", ++g_presses);
    ffcc::played::event("the full screen key (%s)", VIGetWindowFullscreen() ? "on" : "off");
}

void before_pump(long long row) {
    if (!g_test) return;
    const AuroraWindowSize ws = aurora_get_window_size();
    const int full = VIGetWindowFullscreen() ? 1 : 0;
    if (full != g_last_full || ws.native_fb_width != g_last_w || ws.native_fb_height != g_last_h) {
        g_last_full = full;
        g_last_w = ws.native_fb_width;
        g_last_h = ws.native_fb_height;
        char s[64];
        std::snprintf(s, sizeof s, "%lld:%d:%ux%u", row, full, g_last_w, g_last_h);
        ffcc::status::push("fullscreen_log", s);
    }
    char* e = nullptr;
    while (*g_test) {
        const long long at = std::strtoll(g_test, &e, 10);
        if (e == g_test || at > row) break;
        g_test = *e == ',' ? e + 1 : e;
        for (const bool down : {true, false}) {
            SDL_Event k;
            std::memset(&k, 0, sizeof k);
            k.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            k.key.timestamp = SDL_GetTicksNS();
            k.key.scancode = SDL_SCANCODE_F11;
            k.key.down = down;
            SDL_PushEvent(&k);
        }
    }
}

}  // namespace ffcc::fullscreen
