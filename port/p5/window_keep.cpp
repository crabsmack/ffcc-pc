// port/p5/window_keep.cpp: the window as the player left it (contract in window_keep.h).
#include "window_keep.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "../status.h"
#include "../window_size.h"

namespace ffcc::winkeep {
namespace {
std::string g_path;   // empty: nothing is kept in this run
SDL_Window* g_window = nullptr;
int g_def_w = 0, g_def_h = 0;
Kept g_seen, g_plain;   // the last sample, and the last one seen twice: a window on its way to full screen is neither
bool g_have_seen = false, g_have_plain = false;
Uint64 g_next = 0;

bool same(const Kept& a, const Kept& b) { return a.w == b.w && a.h == b.h && a.x == b.x && a.y == b.y; }
}  // namespace

Kept load(const char* user_dir, int default_w, int default_h) {
    g_path = std::string(user_dir) + "/window.txt";
    g_def_w = default_w;
    g_def_h = default_h;
    Kept k;
    // io: one short line: small reads are fine (tools/port/lowio_scan.py)
    if (FILE* f = std::fopen(g_path.c_str(), "rb")) {
        int max = 0, full = 0;
        if (std::fscanf(f, "%d %d %d %d %d %d", &k.w, &k.h, &k.x, &k.y, &max, &full) == 6) {
            k.maximized = max == 1;
            k.fullscreen = full == 1;
            k.placed = k.w > 0 && winsize::fits({k.w, k.h, k.x, k.y});
            if (!k.placed) k.w = k.h = 0;
#ifndef _WIN32
            k.x = k.y = -1;   // the window manager places it, its frame unknown before (window_size.h)
#endif
        } else {
            k = Kept{};
        }
        std::fclose(f);
    }
    char s[96];
    std::snprintf(s, sizeof s, "%dx%d at %d,%d%s%s", k.w, k.h, k.x, k.y, k.maximized ? " maximized" : "", k.fullscreen ? " fullscreen" : "");
    ffcc::status::set("window_kept", s);
    return k;
}

void start(SDL_Window* window, const Kept& kept) {
    if (g_path.empty() || !window) return;
    g_window = window;
    if (kept.placed) {
        g_plain = kept;   // should it stay full screen or maximized until the end
        g_have_plain = true;
    }
    if (kept.fullscreen) return;
#ifdef _WIN32
    if (kept.placed) SDL_SetWindowPosition(window, kept.x, kept.y);   // a display left of the main one: below zero
#endif
    if (kept.maximized) SDL_MaximizeWindow(window);
}

void sample() {
    if (!g_window) return;
    const Uint64 now = SDL_GetTicks();
    if (now < g_next) return;
    g_next = now + 250;
    if (SDL_GetWindowFlags(g_window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED)) {
        g_have_seen = false;
        return;
    }
    Kept k;
    SDL_GetWindowSize(g_window, &k.w, &k.h);
    SDL_GetWindowPosition(g_window, &k.x, &k.y);
    if (g_have_seen && same(k, g_seen)) {
        g_plain = k;
        g_have_plain = true;
    }
    g_seen = k;
    g_have_seen = true;
}

void save() {
    if (!g_window) return;
    g_next = 0;
    sample();
    Kept k = g_have_plain ? g_plain : Kept{};
    if (k.w == g_def_w && k.h == g_def_h) k = Kept{};
    const SDL_WindowFlags f = SDL_GetWindowFlags(g_window);
    if (FILE* o = std::fopen(g_path.c_str(), "wb")) {
        std::fprintf(o, "%d %d %d %d %d %d\n", k.w, k.h, k.x, k.y, f & SDL_WINDOW_MAXIMIZED ? 1 : 0, f & SDL_WINDOW_FULLSCREEN ? 1 : 0);
        std::fclose(o);
    }
}
}  // namespace ffcc::winkeep
