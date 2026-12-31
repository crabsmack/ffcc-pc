// port/hud/radar.cpp: the single-player TV radar (see radar.h). Own code on Aurora's ImGui; the
// filter, the area map and the markers are the shared minimap's (port/hud/minimap.h), whose
// facts are the decomp's GbaQueue::GetEnemyPos / GetTreasurePos (game/src/gbaque.cpp) and the GBA
// client's radar map (game/gba/src/cli/main/radarmap.c), read for facts.
#include "radar.h"

#include <aurora/imgui.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../gba/panes.h"
#include "../options.h"
#include "../status.h"
#include "maptoggle.h"
#include "menuart.h"
#include "minimap.h"
#include "view.h"

extern "C" float port_scene_bars(void);   // game/src/p_graphic.cpp: a story scene's black bars, 0 none to 1 whole

namespace ffcc::hud {

namespace {
ViewSource g_source = nullptr;
}

void set_view_source(ViewSource source) { g_source = source; }
void read_view(GameView* view) {
    if (g_source) g_source(view);
}

namespace radar {
namespace {

using minimap::kRangeX;
using minimap::kRangeZ;
using minimap::kWinH;
using minimap::kWinW;
using minimap::Marker;
using minimap::s16;
using minimap::u32;

enum class Mode { Off, Faithful, AllInOne };

Mode g_mode = Mode::Off;
bool g_plant = false;
int g_kind_override = -1;   // FFCC_RADAR_KIND (checks only)
FILE* g_log = nullptr;
std::vector<uint8_t> g_last_state;
long long g_presents = 0, g_shown = 0, g_drawn = 0, g_markers = 0, g_maps = 0;
minimap::Map g_map;
bool g_bonus = false;
long long g_bonus_drawn = 0;
std::string g_bonus_text;

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

void load_map(const GameView& v, float scale, long long row) {
    const int r = minimap::load(g_map, v, int(std::lround(scale)));
    if (r < 0 && g_log) std::fprintf(g_log, "M,%lld,%08X,bad\n", row, g_map.key);
    if (r <= 0) return;
    ++g_maps;
    if (g_log)
        std::fprintf(g_log, "M,%lld,%08X,%d,%d,%d,%d,%08X\n", row, g_map.key, g_map.ox, g_map.oy, g_map.w, g_map.h, g_map.index_crc);
}

// ---- the markers -------------------------------------------------------------------------------
// The radar's bytes of GbaQue, in radar.h's order (the log's S line).
void state_bytes(const uint8_t* q, std::vector<uint8_t>& out) {
    out.clear();
    auto add = [&](uint32_t off, size_t n) { out.insert(out.end(), q + off, q + off + n); };
    add(kQuePlayerData + kPInfoMapPos, 4);
    add(kQueEnemies, size_t(kEnemies) * kEntitySize);
    add(kQueMapItems, size_t(kMapItems) * kEntitySize);
    add(kQueMapItemCount, 1);
    add(kQueScrInitEnd, 4);
    add(kQueRadarType, 4);
    add(kQueSingleMode, 1);
}

// single mode, once the stage's script is up, while no GBA pane is (a GBA in single player shows its own radar, in the same corner)
bool playing_alone(const GameView& view) {
    const uint8_t* q = view.gbaque;
    return view.link_running && int8_t(q[kQueSingleMode]) != 0 && int32_t(u32(q + kQueScrInitEnd)) != 0 && minimap::player_active(q, 0) &&
           !ffcc::panes::enabled();
}

void compose_bonus(const GameView& view, long long row) {
    if (!g_bonus || !view.bonus || !*view.bonus || !menuart::loaded() || !playing_alone(view)) return;
    if (view.hud_alpha <= 0.0f || port_scene_bars() > 0.0f) return;
    menuart::Font* font = menuart::font(0);
    const AuroraWindowSize ws = aurora_get_window_size();
    if (!font || !ws.native_fb_width || !ws.native_fb_height) return;
    if (g_bonus_text != view.bonus) {
        g_bonus_text = view.bonus;
        ffcc::status::push("bonus_condition_texts", (std::to_string(row) + ":" + g_bonus_text).c_str());
    }
    float a[4];
    ffcc::panes::block_area(int(ws.native_fb_width), int(ws.native_fb_height), a);
    ffcc::panes::bonus_text(ImGui::GetBackgroundDrawList(), *font, view.bonus, 0, a, a[3] / 448.0f, view.hud_alpha);
    ++g_bonus_drawn;
}

void init_imgui(const AuroraWindowSize*) {
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
}

}  // namespace

void configure(AuroraConfig& config) {
    g_bonus = ffcc::options::on("bonus_condition");
    if (g_bonus && !config.imGuiInitCallback) config.imGuiInitCallback = &init_imgui;
    const std::string& v = ffcc::options::get("tv_radar");
    g_mode = v == "faithful" ? Mode::Faithful : v == "all_in_one" ? Mode::AllInOne : Mode::Off;
    if (g_mode == Mode::Off) return;
    if (!config.imGuiInitCallback) config.imGuiInitCallback = &init_imgui;
    if (const char* p = env("FFCC_RADAR_LOG")) g_log = std::fopen(p, "w");
    if (const char* p = env("FFCC_RADAR_PLANT"); p && !std::strcmp(p, "outside_filter")) {
        g_plant = true;
        ffcc::status::set("tv_radar_plant", "outside_filter");
    }
    if (const char* k = env("FFCC_RADAR_KIND")) {
        g_kind_override = std::clamp(std::atoi(k), 0, 3);
        ffcc::status::set("tv_radar_kind_override", static_cast<long long>(g_kind_override));
    }
}

bool on() { return g_mode != Mode::Off; }
bool bonus_shown() { return g_bonus; }

void compose(long long row) {
    if (g_mode == Mode::Off && !g_bonus) return;
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) return;
    GameView view;
    read_view(&view);
    const uint8_t* q = view.gbaque;
    if (q) compose_bonus(view, row);
    if (g_mode == Mode::Off) return;
    ++g_presents;
    if (!q) return;
    if (g_log) {
        static std::vector<uint8_t> now;
        state_bytes(q, now);
        if (now != g_last_state) {
            g_last_state = now;
            std::string hex;
            hex.reserve(now.size() * 2);
            static const char* kHex = "0123456789ABCDEF";
            for (uint8_t b : now) {
                hex += kHex[b >> 4];
                hex += kHex[b & 15];
            }
            std::fprintf(g_log, "S,%lld,%s\n", row, hex.c_str());
        }
    }
    const int kind = g_kind_override >= 0 ? g_kind_override : minimap::radar_kind(q, 0);
    const bool shown = playing_alone(view) && !maptoggle::hidden(0);
    std::vector<Marker> ms;
    Marker plant{};
    if (shown && minimap::filter(q, 0, kind, g_mode == Mode::AllInOne, ms, g_plant ? &plant : nullptr)) ms.push_back(plant);
    if (g_log) {
        std::string m;
        char b[48];
        for (size_t i = 0; i < ms.size(); ++i) {
            std::snprintf(b, sizeof b, "%s%c%d:%d:%d", i ? ";" : "", ms[i].type, ms[i].index, ms[i].dx, ms[i].dz);
            m += b;
        }
        std::fprintf(g_log, "F,%lld,%d,%d,%s\n", row, shown ? 1 : 0, kind, m.c_str());
    }
    if (!shown) return;
    ++g_shown;
    g_markers += static_cast<long long>(ms.size());
    // a cutscene hides the game's hearts and names; the map goes with them, by the same fade
    if (view.hud_alpha <= 0.0f || port_scene_bars() > 0.0f) return;
    ++g_drawn;

    // the panel: the radar's 160 x 128 window at the overlay scale, top right
    const AuroraWindowSize ws = aurora_get_window_size();
    const int width = int(ws.native_fb_width), height = int(ws.native_fb_height);
    if (width <= 0 || height <= 0) return;
    const float s = ffcc::panes::overlay_scale(width, height);
    const float margin = std::round(4 * s);
    const float pw = std::round(kWinW * s), ph = std::round(kWinH * s);
    const ImVec2 p0(float(width) - margin - pw, margin), p1(p0.x + pw, p0.y + ph);
    ImDrawList* list = ImGui::GetBackgroundDrawList();
    const int first = list->VtxBuffer.Size;
    list->AddRectFilled(p0, p1, IM_COL32(8, 16, 40, 150), 6.0f * s);
    const ImVec2 c(p0.x + pw * 0.5f, p0.y + ph * 0.5f);
    // the map: the part of the area map inside the window around the player
    load_map(view, s, row);
    {
        int bx = 0, bz = 0;
        minimap::player_pos(q, 0, &bx, &bz);
        minimap::draw_map(list, g_map, p0, s, bx - kWinW / 2, bz - kWinH / 2, kWinW, kWinH);
    }
    list->AddRect(p0, p1, IM_COL32(160, 190, 240, 200), 6.0f * s, 0, std::max(1.0f, s * 0.75f));
    for (const Marker& m : ms) {
        const ImVec2 at(c.x + float(m.dx) * s, c.y + float(m.dz) * s);
        if (m.type == 'E') minimap::draw_enemy(list, at, s);
        else minimap::draw_treasure(list, at, s);
    }
    minimap::draw_player(list, c, s, minimap::player_colour(0));   // the player: a diamond at the centre
    if (ImFont* font = ImGui::GetFont()) {   // the kind's name on a dark tab under the panel (never over a marker)
        const char* name = minimap::kind_name(kind);
        const float fs = 7.0f * s;
        const ImVec2 ts = font->CalcTextSizeA(fs, 1e9f, 0.0f, name);
        const ImVec2 t0(p1.x - ts.x - 4 * s, p1.y + 2 * s);
        list->AddRectFilled(t0, ImVec2(t0.x + ts.x + 4 * s, t0.y + ts.y + 2 * s), IM_COL32(8, 16, 40, 210), 2.0f * s);
        list->AddText(font, fs, ImVec2(t0.x + 2 * s, t0.y + 1 * s), IM_COL32(220, 230, 255, 240), name);
    }
    if (view.hud_alpha < 1.0f)
        for (int i = first; i < list->VtxBuffer.Size; ++i) {
            ImU32& col = list->VtxBuffer[i].col;
            const ImU32 a = ImU32(float(col >> IM_COL32_A_SHIFT) * view.hud_alpha);
            col = (col & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
        }
}

void finish() {
    if (g_bonus) ffcc::status::set("bonus_condition_drawn", g_bonus_drawn);
    if (g_mode == Mode::Off) return;
    ffcc::status::set("tv_radar_presents", g_presents);
    ffcc::status::set("tv_radar_shown", g_shown);
    ffcc::status::set("tv_radar_drawn", g_drawn);
    ffcc::status::set("tv_radar_markers", g_markers);
    ffcc::status::set("tv_radar_maps", g_maps);
    if (g_log) {
        std::fflush(g_log);
        std::fclose(g_log);
        g_log = nullptr;
    }
}

}  // namespace radar
}  // namespace ffcc::hud
