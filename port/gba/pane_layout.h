// port/gba/pane_layout.h: where the GBA screens go over the picture (panes.cpp). No state, no headers of panes.cpp's: the
// launcher's preview takes the GBA's size from here (port/online/launcher_ui.cpp).
#pragma once

#include <algorithm>
#include <cmath>

namespace ffcc::panes::layout {
constexpr int kGbaW = 240, kGbaH = 160;
// The radar screen (radar.c, scouter.c): the map or the enemy's data in the first 160 x 128, the status window beside it
// (the right 80 columns of those lines), the bonus condition below.
constexpr int kStatusX = 160, kStatusH = 128;

// overlay_scale's rule (panes.h): value 0 = auto
inline float scale(float value, int width, int height) {
    if (width <= 0 || height <= 0) return 1.0f;
    // the normal size: the same part of the picture on every screen, 1x per 720 lines of its 16:9 part (2x at 1440 lines);
    // auto is never below 1x, another value is that many times it. At most what lets two panes and three margins fit
    const float normal = std::min(float(height), float(width) * 9.0f / 16.0f) / 720.0f;
    const float fit = std::min(float(width) / float(2 * kGbaW + 12), float(height) / float(2 * kGbaH + 12));
    return std::max(0.25f, std::min(value <= 0.0f ? std::max(1.0f, normal) : value * normal, fit));
}

// The pane of controller port chan (0-7) in a width x height picture: x, y, w, h. below_blocks: clear of the game's corner
// blocks (portrait, name, hearts) and of the players' command labels, which stay up in a fight while their GBA shows a menu:
// from line 112 to 336 of the picture's 448 (144 to 312 with players 5-8's second row). A map is up all the time, so it also
// keeps clear of the players' button prompts ("Carry", ringmenu.cpp): from 144 to 304. The place is the same whatever the
// other screens show, so that nothing moves when a player opens a menu. lines: how many of the pane's 160 lines are used
// (128 with the bonus text on the map), map: it is a map; other, other_map: the same of the pane above or below it. alone: no
// other screen above or below this one. Where two screens above each other need more than there is, both give way by the same
// amount, or the lower one alone if they differ. Players 5-8
// share their corner with players 1-4: P5 beside P1 toward the middle, P6 beside P2, P7 beside P3, P8 beside P4
// .
inline void rect(int chan, int width, int height, float scale, bool below_blocks, bool eight, bool alone, int lines, bool map, int other, bool other_map,
                 float r[4]) {
    const int margin = int(std::lround(4 * scale));
    const int pw = int(std::lround(kGbaW * scale)), ph = int(std::lround(kGbaH * scale));
    const int inner = chan >= 4 ? pw + margin : 0;
    r[0] = float(chan & 1 ? width - margin - pw - inner : margin + inner);
    r[1] = float(chan & 2 ? height - margin - ph : margin);
    if (below_blocks) {
        const float used = std::round(float(lines) * scale);
        const bool upper = chan & 2 ? other_map : map, lower = chan & 2 ? map : other_map;
        const float top = float(height) * (eight || upper ? 144.0f : 112.0f) / 448.0f;
        const float bottom = float(height) * (eight ? 312.0f : lower ? 304.0f : 336.0f) / 448.0f;
        const float over = alone ? 0.0f : std::max(0.0f, used + std::round(float(other) * scale) + float(margin) - (bottom - top));
        const float up = lines == other ? over * 0.5f : 0.0f;   // of two unlike ones the lower gives way: more room there
        r[1] = std::round(chan & 2 ? std::min(bottom + over - up, float(height - margin)) - used : std::max(top - up, float(margin)));
    }
    r[2] = float(pw);
    r[3] = float(ph);
}
// The only screen there is (online, your own): in the middle of area's bottom or top (gba_own_place). first, columns: which of the
// 240 columns have something on them (the map alone: 160)
inline void middle(const float area[4], float scale, bool top, int lines, int first, int columns, float r[4]) {
    const float gap = std::round(4 * scale);
    r[2] = std::round(kGbaW * scale);
    r[3] = std::round(kGbaH * scale);
    r[0] = std::round(area[0] + (area[2] - float(columns) * scale) * 0.5f - float(first) * scale);
    r[1] = std::round(top ? area[1] + gap : area[1] + area[3] - gap - float(lines) * scale);
}
}  // namespace ffcc::panes::layout
