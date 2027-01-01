// port/hud/netwait.cpp: the online session's waiting screen (see netwait.h). Own code on Aurora's ImGui.
#include "netwait.h"

#include <aurora/aurora.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "../phone.h"
#include "../status.h"
#include "warmup.h"

namespace ffcc::hud::netwait {
namespace {

bool g_waiting = false;
std::string g_what;
unsigned g_ms = 0;
int g_seat = 0, g_seats = 0;
long long g_frames = 0;

void centred(ImDrawList* list, ImFont* font, float size, float cx, float y, ImU32 col, const char* text) {
    const ImVec2 ts = font->CalcTextSizeA(size, 1e9f, 0.0f, text);
    list->AddText(font, size, ImVec2(std::round(cx - ts.x * 0.5f), y), col, text);
}

}  // namespace

void progress(const char* what, unsigned waited_ms, int seat, int seats) {
    g_waiting = true;
    g_what = what ? what : "";
    g_ms = waited_ms;
    g_seat = seat, g_seats = seats;
}

void end() { g_waiting = false; }

void compose() {
    if (!g_waiting) return;
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) return;
    const AuroraWindowSize ws = aurora_get_window_size();
    const float W = float(ws.native_fb_width), H = float(ws.native_fb_height);
    if (W <= 0 || H <= 0) return;
    const float s = std::max(0.5f, std::min(H / 1080.0f, W / 1920.0f * 1.25f)) * ffcc::phone::kLarger;
    ImFont* font = ffcc::hud::warmup::font() ? ffcc::hud::warmup::font() : ImGui::GetFont();
    if (!font) return;
    const float fs = 30.0f * s, fs2 = 24.0f * s;
    // the box is as wide as its widest line (the font is wider on some systems), never past the window
#if defined(__ANDROID__)
    static const char* const kLast[2] = {"The game's first start on a phone takes a minute or two.", "Close the app to stop."};
#else
    static const char* const kLast[2] = {"The game's first start on a PC takes a minute or two.", "Close this window to stop."};
#endif
    float widest = 0;
    for (const char* t : kLast) widest = std::max(widest, font->CalcTextSizeA(fs2, 1e9f, 0.0f, t).x);
    const std::string title = "Waiting for " + (g_what.empty() ? std::string("the other players") : g_what);
    widest = std::max(widest, font->CalcTextSizeA(fs, 1e9f, 0.0f, title.c_str()).x);
    const float pw = std::round(std::min(W * 0.95f, std::max(760.0f * s, widest + 64.0f * s))), ph = std::round(232.0f * s);
    const ImVec2 p0(std::round((W - pw) * 0.5f), std::round((H - ph) * 0.5f)), p1(p0.x + pw, p0.y + ph);
    ImDrawList* list = ImGui::GetBackgroundDrawList();
    list->AddRectFilled(p0, p1, IM_COL32(8, 16, 40, 235), 10.0f * s);
    list->AddRect(p0, p1, IM_COL32(160, 190, 240, 200), 10.0f * s, 0, std::max(1.0f, 1.5f * s));
    const float cx = p0.x + pw * 0.5f;
    centred(list, font, fs, cx, p0.y + std::round(24.0f * s), IM_COL32(235, 240, 255, 255), title.c_str());
    char line[160];
    const unsigned secs = g_ms / 1000;
    if (secs >= 60) std::snprintf(line, sizeof line, "%u min %02u s", secs / 60, secs % 60);
    else std::snprintf(line, sizeof line, "%u s", secs);
    centred(list, font, fs2, cx, p0.y + std::round(72.0f * s), IM_COL32(170, 185, 215, 255), line);
    if (g_seats > 0) {
        std::snprintf(line, sizeof line, "You are player %d of %d%s.", g_seat + 1, g_seats, g_seat == 0 ? " (the host)" : "");
        centred(list, font, fs2, cx, p0.y + std::round(108.0f * s), IM_COL32(210, 222, 245, 255), line);
    }
    for (int i = 0; i < 2; ++i)
        centred(list, font, fs2, cx, p0.y + std::round((144.0f + 34.0f * float(i)) * s), IM_COL32(170, 185, 215, 255), kLast[i]);
    ++g_frames;
}

void finish() { ffcc::status::set("net_wait_indicator_frames", g_frames); }

}  // namespace ffcc::hud::netwait
