// port/gba/panes.cpp: the GBA corner panes (see panes.h). Own code on Aurora's ImGui (patches
// 0010: textures updated in place, the nearest image draw, ImGui headless; 0011: the present
// readback) and the embedded cores' finished frames (core.h).
#include "panes.h"

#include <aurora/imgui.h>
#include <aurora/present_readback.h>
#include <dolphin/gx.h>
#include <dolphin/mtx.h>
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

#include "../debug/crc32.h"
#include "../debug/trace.h"
#include "../hud/maptoggle.h"
#include "../hud/menuart.h"
#include "../hud/menuview.h"
#include "../hud/minimap.h"
#include "../hud/warmup.h"
#include "../options.h"
#include "../p5/picture.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "core.h"
#include "pane_layout.h"
#include "panels.h"

namespace ffcc::panes {
namespace {

using panels::kBonusBase, panels::kCardMost, panels::kGbaMode, panels::kGbaScreen;
using panels::kBonusLines, panels::kH, panels::kPixels, panels::kW;
constexpr int kMaxPanes = 8;   // channels 0-7 (players 5-8: GBA ports 5-8 at max_players 8)
constexpr int kTestPanes = 4;  // FFCC_GBA_PANES=test's default count

enum class Mode { Off, Gba, Test };
enum class Plant { None, Stale, Scale, Efb, BootLate };

struct Pane {
    int chan = -1;                    // the controller port (0-3): its corner, its core
    ImTextureID tex = 0;
    uint64_t uploaded = ~0ull;        // the frame number in the texture
    uint64_t shown = 0;               // the frame drawn at the last compose
    std::vector<uint32_t> prev;       // FFCC_PANE_PLANT=stale: the frame before the latest
    uint64_t prev_frame = 0, latest_seen = 0;
    std::vector<uint32_t> latest_copy;
};

Mode g_mode = Mode::Off;
}  // namespace
}  // namespace ffcc::panes
extern "C" float port_scene_bars(void);   // game/src/p_graphic.cpp: a story scene's black bars, 0 none to 1 whole
namespace ffcc::panes {
namespace {
enum class Screens { Corner, Full, Panels };   // the option gba_screens (panes.h)
Screens g_screens = Screens::Corner;
bool g_stats = true;   // the option gba_stats: the status window beside the map (gba_screens=panels only)
bool g_bonus_on_map = false;   // gba_bonus=map: the bonus condition along the bottom of the map
bool g_bonus_hearts = false;   // gba_bonus=hearts: by its player's hearts, with a map each too (bonus_apart)
bool g_map_label = false;      // the option gba_map_label: what a player's own map shows, in its corner
int g_bonus_font = -1;   // the option gba_bonus_font: menuart's font, -1 the GBA's lettering
bool g_shared = false;   // shared_map(): the map is the multiplayer HUD's one, a pane's own is left out
bool g_hud = false;   // the hud option on (compose draws nothing)
Plant g_plant = Plant::None;
int g_test_panes = 0;
Pane g_panes[kMaxPanes];
int g_count = 0;
FILE* g_log = nullptr;
long long g_readback_row = -1;
std::string g_readback_prefix;
bool g_readback_requested = false, g_readback_done = false;
std::string g_readback_meta;   // the JSON written beside the pixels once they arrive
long long g_uploads = 0, g_composes = 0, g_repeats = 0, g_drawn = 0;
float g_scale = 0;
uint64_t g_test_frame = 0;
std::vector<uint32_t> g_test_pixels;
// the boot status (panes.h boot_status): per channel the last phase and percent logged, the
// BIOS picture's texture under the band, and the panels drawn
struct BootSeen {
    int phase = -1;
    uint32_t pct = ~0u;
    ImTextureID tex = 0;
    uint64_t tex_frame = ~0ull;
};
BootSeen g_boot[kMaxPanes];
long long g_boot_draws = 0;

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

uint32_t crc_of(const void* p, size_t n) { return ffcc::trace::Crc32{}.bytes(p, n).value; }

void frame_hook(int chan, uint64_t frame, const uint32_t* fb) {
    if (g_log)
        std::fprintf(g_log, "F,%d,%llu,%08X,%u\n", chan, static_cast<unsigned long long>(frame),
                     crc_of(fb, kPixels * 4), port_vi_fields());
}

void init_imgui(const AuroraWindowSize*) {
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;   // no imgui.ini / imgui.log in the user dir: the panes keep no state
    io.LogFilename = nullptr;
}

int pane_lines(int chan);   // how many of its 160 lines a pane uses now (below)
bool on_radar(int chan);
bool bonus_line(int chan);
int pane_columns(int chan);      // ... and of its 240 columns
bool own_middle(int chan);       // the option gba_own_place
constexpr float kBonusEdge = 6.0f;   // from the letters to the picture's edges, of its 448 lines
constexpr float kBonusUnits = 20.0f;   // its height in the game's lettering, of the picture's 448 lines
int bonus_capital(int chan);     // how many lines its capital has

struct Geometry {
    int width = 0, height = 0, margin = 0;
    float scale = 0;
    // players 5-8 share their corner with players 1-4: P5 beside P1 toward the middle, P6
    // beside P2, P7 beside P3, P8 beside P4
    // (port/gba/pane_layout.h). A story scene shows no corner blocks but text where these would be: gba_screens=full goes
    // to the corner meanwhile (panels hides the map: compose_panels)
    void rect(int chan, float r[4]) const {
        const bool below = g_screens == Screens::Panels || (g_screens == Screens::Full && port_scene_bars() <= 0.5f);
        const int pair = chan ^ 2;   // the port whose screen is above or below this one
        const bool alone = (port_gba_ports() >> pair & 1) == 0 || other_seats(pair) || bonus_line(pair);
        const int lines = pane_lines(chan);
        if (below && own_middle(chan)) {
            float a[4];
            block_area(width, height, a);
            const int columns = pane_columns(chan);
            layout::middle(a, scale, ffcc::options::get("gba_own_place") == "top", lines, chan & 1 ? kW - columns : 0, columns, r);
            return;
        }
        layout::rect(chan, width, height, scale, below, port_gba_upper_ports() != 0, alone,
                     lines, on_radar(chan), pane_lines(pair), on_radar(pair), r);
        if (bonus_line(chan)) {
            float a[4];
            block_area(width, height, a);
            bonus_place(chan, a, a[3] / 448.0f, scale, bonus_capital(chan), r);
        }
    }
};

// The 8-player layout (four panes across) when a GBA port 5-8 is configured (or test mode with more
// than 4 panes); else the game's four corners, exactly as before
bool eight_layout() {
    return port_gba_upper_ports() != 0 || (g_mode == Mode::Test && g_test_panes > 4);
}

Geometry geometry() {
    const AuroraWindowSize ws = aurora_get_window_size();
    Geometry g;
    g.width = int(ws.native_fb_width);
    g.height = int(ws.native_fb_height);
    g.scale = pane_scale(g.width, g.height);
    g.margin = int(std::lround(4 * g.scale));
    return g;
}

// ---- gba_screens=panels ------------------------------------------------------------------------------
// The client's picture taken apart (port/gba/panels.h), and what of it is on this window's textures
struct Panels : panels::Picture {
    uint64_t drawn = 0;
    float bonus_reach = 0;                      // how far the bonus reaches from its side of the picture, of the picture's 448 lines
    std::vector<uint32_t> full;                 // the whole picture then: unchanged, nothing is drawn again
    std::vector<uint32_t> scaled;               // the pixels k x k as large
    ImTextureID tex = 0;
    int k = 0;
    int card_k = 0;
    ImTextureID card_tex = 0;
    uint64_t card_drawn = 0;
    int waits = 0;           // its GBA has the player's keys and shows the map: for this many pictures
    bool menu_seen = false;  // ... and showed a menu since it got them
    bool own_map = false;    // so its own map is drawn, shared map or not: with nothing in the corner the menu seemed not to open
};
Panels g_panels[kMaxPanes];
bool shared_for(int chan) { return g_shared && !(chan >= 0 && chan < kMaxPanes && g_panels[chan].own_map); }
long long g_panels_drawn = 0;

// gba_bonus=hearts: every player's bonus condition by their hearts, as with one shared map, and nothing of it in their pane;
// online the other players' too. Not where players 5-8's blocks are, nor without the game's lettering (the disc's)
bool bonus_apart() {
    return g_bonus_hearts && g_mode == Mode::Gba && g_screens == Screens::Panels && !eight_layout() && hud::menuart::loaded();
}

int pane_lines(int chan) {
    if (g_screens != Screens::Panels || chan < 0 || chan >= kMaxPanes || !g_panels[chan].radar) return kH;
    const Panels& p = g_panels[chan];
    if (shared_for(chan)) return kBonusLines;
    return bonus_apart() || (g_bonus_on_map && p.map) ? layout::kStatusH : kH;
}

int pane_columns(int chan) { return on_radar(chan) && !g_stats ? layout::kStatusX : kW; }

// The one screen of an online player goes where the shared map would, unless gba_own_place=side; players 5-8's second row of
// blocks leaves no room there
bool own_middle(int chan) {
    const bool side = ffcc::options::get("gba_own_place") == "side";
    return !side && !eight_layout() && !other_seats(chan) && other_seats(chan ^ 1);
}

// This pane is the radar's panels, not a menu or a whole screen
bool on_radar(int chan) { return g_screens == Screens::Panels && chan >= 0 && chan < kMaxPanes && g_panels[chan].radar; }

// The GBA shows its map (or an enemy's data in its place), not a menu
bool map_screen(int chan) {
    if (g_screens == Screens::Panels) return on_radar(chan);
    return gba::runs_client(chan) && gba::read32(chan, kGbaMode) == 0 && gba::read32(chan, kGbaScreen) == 0;
}

// shared_map(): this player's pane is only the bonus condition, in one line by their hearts (players 5-8's blocks leave no
// room there: theirs, and everyone's then, is the strip below them)
bool bonus_line(int chan) {
    return shared_for(chan) && !eight_layout() && chan >= 0 && chan < 4 && g_panels[chan].radar;
}

int bonus_capital(int chan) { return g_panels[chan].capital; }

void picture_hook(int chan) {
    if (chan < 0 || chan >= kMaxPanes || other_seats(chan)) return;
    gba::MemView m;
    if (!gba::memory_view(chan, &m) || !m.vram || !m.pltt || !m.oam || !m.io) return;
    panels::take(g_panels[chan], m,
                 {&chan, [](const void* c, uint32_t a) { return gba::read8(*static_cast<const int*>(c), a); },
                  [](const void* c, uint32_t a) { return gba::read32(*static_cast<const int*>(c), a); }},
                 true);
    Panels& p = g_panels[chan];
    const bool keys = g_shared && gba::read8(chan, gba::to_native(chan, 0x03002ACC)) != 0;   // gMenuHasInput
    p.menu_seen = keys && (p.menu_seen || !p.radar);
    p.waits = keys && p.radar ? p.waits + 1 : 0;
    // not at once: the menu button opens the menu from there (gba_pads.cpp open_menu), and it closes to there
    const bool own = p.waits > (p.menu_seen ? 15 : 45);
    if (own != p.own_map) p.full.clear();   // drawn again
    p.own_map = own;
}

// False: this GBA's whole picture is to be drawn (no client running, or nothing taken yet)
bool compose_panels(ImDrawList* list, int chan, const uint32_t* px, const float r[4]) {
    if (g_screens != Screens::Panels || !gba::runs_client(chan)) return false;
    Panels& p = g_panels[chan];
    if (!p.taken) return false;
    if (p.see_tv) return true;
    const int k = std::max(1, int(std::ceil(r[2] / float(kW) - 0.01f)));
    if (p.drawn != p.taken || p.k != k) {
        const bool changed = p.drawn != p.taken && (p.moving || p.full.empty() || std::memcmp(p.full.data(), px, kPixels * 4) != 0);
        p.drawn = p.taken;
        if (changed) {   // once per picture taken: draw edits the memory it draws from
            p.full.assign(px, px + kPixels);
            panels::draw(p, chan & 1, bonus_line(chan), {g_stats, g_bonus_on_map, shared_for(chan), bonus_apart() && !shared_for(chan), g_map_label});
            ++g_panels_drawn;
        }
        if (changed || p.k != k) {
            panels::enlarge(p.pixels, kW, kH, k, p.scaled);
            p.tex = aurora_imgui_update_texture(p.tex, uint32_t(kW * k), uint32_t(kH * k), p.scaled.data());
            p.k = k;
        }
    }
    const float seen = p.radar ? 1.0f - std::clamp(port_scene_bars(), 0.0f, 1.0f) : 1.0f;
    if (p.radar) p.bonus_reach = 0;
    hud::menuart::Font* font = g_bonus_font >= 0 && bonus_line(chan) && hud::menuart::loaded() ? hud::menuart::font(g_bonus_font) : nullptr;
    const AuroraWindowSize ws_now = aurora_get_window_size();
    if (font && seen > 0.0f) {   // in the game's lettering, as the names beside it
        float a[4];
        block_area(int(ws_now.native_fb_width), int(ws_now.native_fb_height), a);
        p.bonus_reach = bonus_text(list, *font, p.bonus.c_str(), chan, a, a[3] / 448.0f, seen);
    } else if (seen > 0.0f) {
        if (bonus_line(chan) && p.line_width) {
            float a[4];
            block_area(int(ws_now.native_fb_width), int(ws_now.native_fb_height), a);
            p.bonus_reach = kBonusEdge + float(p.line_width) * r[2] / float(kW) * 448.0f / a[3];
        }
        list->AddImage(p.tex, ImVec2(r[0], r[1]), ImVec2(r[0] + r[2], r[1] + r[3]), ImVec2(0, 0), ImVec2(1, 1),
                       IM_COL32(255, 255, 255, int(seen * 255.0f + 0.5f)));
    }
    return true;
}

// How far a player's block, up to eight hearts wide, reaches from its side of a picture this high; with players 5-8 theirs too
float block_reach(int chan, float height) {
    return (port_gba_ports() >> chan & 1) == 0 ? 0.0f : height * (port_gba_upper_ports() != 0 ? 0.95f : 0.5f);
}

// shared_map(): the enemy data of whoever's GBA shows it, beside the map and over the bonus conditions' line, or above the map
// where the players' blocks leave no room for that. It goes with the map: in a story scene, and
// with the map button
void compose_cards(ImDrawList* list, const Geometry& g) {
    const float seen = 1.0f - std::clamp(port_scene_bars(), 0.0f, 1.0f);
    if (!g_shared || seen <= 0.0f || ffcc::hud::maptoggle::hidden(0)) return;
    float m[4], a[4];
    shared_map_rect(g.width, g.height, m);
    block_area(g.width, g.height, a);
    const float s = m[2] / float(layout::kStatusX), gap = std::round(4 * s), line = std::max(1.0f, s);
    const bool top = m[1] < a[1] + a[3] * 0.5f;
    int n = 0, stacked = 0;
    for (int i = 0; i < g_count && n < 2; ++i) {
        const int chan = g_panes[i].chan;
        Panels& p = g_panels[chan];
        if (!p.radar || p.own_map || p.map || !p.enemy || p.card.empty() || !gba::exists(chan) || ffcc::hud::menus::takes(chan)) continue;
        const int k = std::max(1, int(std::ceil(s - 0.01f)));
        if (p.card_drawn != p.card_made || p.card_k != k) {
            std::vector<uint32_t> big;
            panels::enlarge(p.card, p.card_w, p.card_h, k, big);
            p.card_tex = aurora_imgui_update_texture(p.card_tex, uint32_t(p.card_w * k), uint32_t(p.card_h * k), big.data());
            p.card_drawn = p.card_made;
            p.card_k = k;
        }
        const float w = std::round(float(p.card_w) * s), h = std::round(float(p.card_h) * s);
        const bool left = (n & 1) != 0;
        ImVec2 p0(left ? m[0] - gap - w : m[0] + m[2] + gap, top ? m[1] + m[3] - h : m[1]);
        const int side = (top ? 0 : 2) + (left ? 0 : 1);
        if (left ? p0.x < a[0] + block_reach(side, a[3]) : p0.x + w > a[0] + a[2] - block_reach(side, a[3]) + 2 * s) {
            p0 = ImVec2(std::round(m[0] + (m[2] - w) * 0.5f), top ? m[1] + m[3] + gap + float(stacked) * (h + gap) : m[1] - gap - h - float(stacked) * (h + gap));
            ++stacked;
        }
        const ImVec2 p1(p0.x + w, p0.y + h);
        list->AddImage(p.card_tex, p0, p1, ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, int(seen * 255.0f + 0.5f)));
        list->AddRect(p0, p1, IM_COL32(48, 52, 56, int(seen * 255.0f)), 0, 0, 3 * line);
        list->AddRect(p0, p1, IM_COL32(176, 180, 188, int(seen * 255.0f)), 0, 0, line);
        ++n;
    }
}

// bonus_apart(): the bonus conditions by the hearts; a pane that is one already (bonus_line) is drawn there
void compose_bonuses(ImDrawList* list, const Geometry& g) {
    static bool was = false;
    const bool on = bonus_apart();
    if (on != was)
        for (Panels& p : g_panels) p.full.clear();   // drawn again without theirs, or with it
    was = on;
    const float seen = 1.0f - std::clamp(port_scene_bars(), 0.0f, 1.0f);
    if (!on || seen <= 0.0f) return;
    float a[4];
    block_area(g.width, g.height, a);
    for (int i = 0; i < g_count; ++i) {
        const int chan = g_panes[i].chan;
        if (chan >= 4 || !gba::exists(chan) || !gba::runs_client(chan) || ffcc::hud::menus::takes(chan)) continue;
        Panels& p = g_panels[chan];
        if (other_seats(chan))   // its picture isn't taken
            panels::take_bonus(p, {&chan, [](const void* c, uint32_t at) { return gba::read8(*static_cast<const int*>(c), at); },
                                   [](const void* c, uint32_t at) { return gba::read32(*static_cast<const int*>(c), at); }});
        else if (g_shared && !p.own_map) continue;
        if (p.field && !p.bonus.empty())
            bonus_text(list, *hud::menuart::font(std::max(0, g_bonus_font)), p.bonus.c_str(), chan, a, a[3] / 448.0f, seen);
    }
}

// The synthetic pictures of FFCC_GBA_PANES=test: per pane two, made once, alternating every present
// (so every present uploads, as a GBA frame finishing per field does, at no cost of its own).
const uint32_t* test_frame(int pane, uint64_t frame) {
    if (g_test_pixels.empty()) {
        // FFCC_PANE_TEST_SOLID=1 (the rect check): each pane one solid colour no picture of
        // the game's has in a whole rect, so a readback's bounding box of it is the pane's rect
        static const uint32_t kSolid[kMaxPanes] = {0x00FE00FF, 0x00FFFE01, 0x0001FFFE, 0x0005FC03,
                                                   0x00FA03FD, 0x00FDFA06, 0x0006FDFA, 0x000AF807};
        const bool solid = env("FFCC_PANE_TEST_SOLID") != nullptr;
        g_test_pixels.resize(size_t(kMaxPanes) * 2 * kPixels);
        for (int p = 0; p < kMaxPanes; ++p)
            for (int f = 0; f < 2; ++f)
                for (int y = 0; y < kH; ++y)
                    for (int x = 0; x < kW; ++x) {
                        const uint32_t r = uint32_t(x + f * 96 + p * 64) & 0xFF;
                        const uint32_t g = uint32_t(y * 2 + f * 40) & 0xFF;
                        const uint32_t b = uint32_t((x ^ y) + p * 50) & 0xFF;
                        g_test_pixels[(size_t(p) * 2 + f) * kPixels + size_t(y) * kW + x] =
                            solid ? kSolid[p] : r | g << 8 | b << 16;
                    }
    }
    return g_test_pixels.data() + (size_t(pane) * 2 + (frame & 1)) * kPixels;
}

// The frame a pane shows now and its number: the core's latest finished one (or, planted stale,
// the one before it).
const uint32_t* pick(Pane& p, uint64_t& frame, uint64_t& latest) {
    if (g_mode == Mode::Test) {
        frame = latest = g_test_frame;
        return test_frame(int(&p - g_panes), g_test_frame);
    }
    const uint32_t* fb = gba::finished_frame(p.chan, &latest);
    frame = latest;
    if (!fb || g_plant != Plant::Stale) return fb;
    if (latest != p.latest_seen) {   // keep the previous latest: the plant shows that one
        if (!p.latest_copy.empty()) {
            p.prev = p.latest_copy;
            p.prev_frame = p.latest_seen;
        }
        p.latest_copy.assign(fb, fb + kPixels);
        p.latest_seen = latest;
    }
    if (p.prev.empty()) return fb;
    frame = p.prev_frame;
    return p.prev.data();
}

bool write_file(const std::string& path, const void* data, size_t n) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(data, 1, n, f) == n;
    return std::fclose(f) == 0 && ok;
}

void request_readback(long long row, const Geometry& g, const std::vector<std::pair<int, uint64_t>>& shown) {
    if (!aurora_present_readback_request()) {
        ffcc::status::set("gba_pane_readback_error", "request refused");
        g_readback_done = true;
        return;
    }
    g_readback_requested = true;
    char buf[256];
    std::snprintf(buf, sizeof buf, "{\"row\": %lld, \"field\": %u, \"target\": [%d, %d], \"scale\": %.6g, \"margin\": %d, "
                  "\"plant\": \"%s\", \"panes\": [", row, port_vi_fields(), g.width, g.height, g.scale, g.margin,
                  g_plant == Plant::Stale ? "stale" : g_plant == Plant::Scale ? "scale" : g_plant == Plant::Efb ? "efb" : "");
    std::string meta = buf;
    for (size_t i = 0; i < shown.size(); ++i) {
        const int chan = shown[i].first;
        float r[4];
        g.rect(chan, r);
        // the reference: the core's latest finished frame now (the test frame in test mode)
        uint64_t latest = 0;
        const uint32_t* ref = g_mode == Mode::Test ? test_frame(int(i), g_test_frame) : gba::finished_frame(chan, &latest);
        if (g_mode == Mode::Test) latest = g_test_frame;
        const std::string ref_path = g_readback_prefix + ".p" + std::to_string(chan) + ".rgba";
        if (ref) write_file(ref_path, ref, kPixels * 4);
        std::snprintf(buf, sizeof buf, "%s{\"chan\": %d, \"rect\": [%d, %d, %d, %d], \"shown\": %llu, \"latest\": %llu, "
                      "\"ref\": \"p%d.rgba\"}", i ? ", " : "", chan, int(r[0]), int(r[1]), int(r[2]), int(r[3]),
                      static_cast<unsigned long long>(shown[i].second), static_cast<unsigned long long>(latest), chan);
        meta += buf;
    }
    meta += "]";
    g_readback_meta = meta;
}

void collect_readback() {
    if (!g_readback_requested || g_readback_done) return;
    uint32_t w = 0, h = 0;
    int r = aurora_present_readback_get(nullptr, 0, &w, &h);
    if (r == 0) return;
    if (r == 2) {
        std::vector<uint8_t> px(size_t(w) * h * 4);
        r = aurora_present_readback_get(px.data(), px.size(), &w, &h);
        if (r == 1) {
            const bool ok = write_file(g_readback_prefix + ".rgba", px.data(), px.size());
            char buf[96];
            std::snprintf(buf, sizeof buf, ", \"readback\": [%u, %u], \"written\": %s}\n", w, h, ok ? "true" : "false");
            const std::string meta = g_readback_meta + buf;
            write_file(g_readback_prefix + ".json", meta.data(), meta.size());
            ffcc::status::set("gba_pane_readback", ok ? "ok" : "write failed");
        }
    }
    if (r != 1) ffcc::status::set("gba_pane_readback_error", r < 0 ? "failed" : "short");
    g_readback_done = true;
}

// FFCC_PANE_PLANT=efb: the panes' rects as solid quads drawn into the EFB with GX, in the game's
// 640x448 logical frame, before the capture point (what "panes drawn into the EFB" would do).
void draw_into_efb(const Geometry& g) {
    Mtx44 proj;
    C_MTXOrtho(proj, 0.f, 448.f, 0.f, 640.f, 0.f, 1.f);
    GXSetProjection(proj, GX_ORTHOGRAPHIC);
    Mtx id;
    PSMTXIdentity(id);
    GXLoadPosMtxImm(id, GX_PNMTX0);
    GXSetCurrentMtx(GX_PNMTX0);
    GXSetViewport(0.f, 0.f, 640.f, 448.f, 0.f, 1.f);
    GXSetScissor(0, 0, 640, 448);
    GXClearVtxDesc();
    GXSetVtxDesc(GX_VA_POS, GX_DIRECT);
    GXSetVtxDesc(GX_VA_CLR0, GX_DIRECT);
    GXSetVtxAttrFmt(GX_VTXFMT7, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    GXSetVtxAttrFmt(GX_VTXFMT7, GX_VA_CLR0, GX_CLR_RGBA, GX_RGBA8, 0);
    GXSetNumChans(1);
    GXSetChanCtrl(GX_COLOR0A0, GX_FALSE, GX_SRC_VTX, GX_SRC_VTX, GX_LIGHT_NULL, GX_DF_NONE, GX_AF_NONE);
    GXSetNumTexGens(0);
    GXSetNumTevStages(1);
    GXSetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD_NULL, GX_TEXMAP_NULL, GX_COLOR0A0);
    GXSetTevOp(GX_TEVSTAGE0, GX_PASSCLR);
    GXSetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    GXSetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
    GXSetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    GXSetCullMode(GX_CULL_NONE);
    GXSetColorUpdate(GX_TRUE);
    GXBegin(GX_QUADS, GX_VTXFMT7, u16(4 * g_count));
    for (int i = 0; i < g_count; ++i) {
        float r[4];
        g.rect(g_panes[i].chan, r);
        const float sx = 640.f / float(g.width), sy = 448.f / float(g.height);
        const float x0 = r[0] * sx, y0 = r[1] * sy, x1 = (r[0] + r[2]) * sx, y1 = (r[1] + r[3]) * sy;
        const u8 c = u8(0x40 + 0x30 * i);
        GXPosition3f32(x0, y0, 0.f); GXColor4u8(c, 0xFF, 0x20, 0xFF);
        GXPosition3f32(x1, y0, 0.f); GXColor4u8(c, 0xFF, 0x20, 0xFF);
        GXPosition3f32(x1, y1, 0.f); GXColor4u8(c, 0xFF, 0x20, 0xFF);
        GXPosition3f32(x0, y1, 0.f); GXColor4u8(c, 0xFF, 0x20, 0xFF);
    }
    GXEnd();
}

// The boot phase panes.h names: 0 none (the program's picture is up, or no GBA), 1 connecting, 2 loading,
// 3 starting
int boot_phase(int chan, uint32_t* bytes, uint32_t* total) {
    const int v = port_gba_boot_view(chan, bytes, total);
    if (v == PORT_GBA_BOOT_NONE) return 0;
    // FFCC_PANE_PLANT=boot_late (pane_tests --boot-status's control): the status kept 120 GBA frames past the load
    if (v == PORT_GBA_BOOT_LOADED) return gba::load_frames(chan) >= (g_plant == Plant::BootLate ? 120u : 2u) ? 0 : 3;
    return v;   // PORT_GBA_BOOT_WAITING 1, PORT_GBA_BOOT_LOADING 2
}

void text_centred(ImDrawList* list, ImFont* font, float size, float cx, float y, ImU32 col, const char* text) {
    const ImVec2 ts = font->CalcTextSizeA(size, 1e9f, 0.0f, text);
    list->AddText(font, size, ImVec2(std::round(cx - ts.x * 0.5f), std::round(y)), col, text);
}

}  // namespace

bool boot_status(ImDrawList* list, int chan, const float r[4], long long row) {
    if (!list || chan < 0 || chan >= kMaxPanes || r[2] <= 0 || r[3] <= 0) return false;
    uint32_t bytes = 0, total = 0;
    const int ph = boot_phase(chan, &bytes, &total);
    const uint32_t pct = ph == 2 && total ? uint32_t(uint64_t(bytes) * 100 / total) : 0;
    BootSeen& b = g_boot[chan];
    if (g_log && (ph != 0 || ph != b.phase))   // every present while it shows, and the present it goes
        std::fprintf(g_log, "S,%lld,%u,%d,%d,%u,%u\n", row, port_vi_fields(), chan, ph, bytes, total);
    b.phase = ph, b.pct = pct;
    if (ph == 0) return false;
    ++g_boot_draws;
    ImFont* font = ffcc::hud::warmup::font() ? ffcc::hud::warmup::font() : ImGui::GetFont();
    if (!font) return true;
    const float s = r[3] / float(kH);   // window pixels per GBA pixel
    const ImVec2 p0(r[0], r[1]), p1(r[0] + r[2], r[1] + r[3]);
    const ImU32 accent = ffcc::hud::minimap::player_colour(chan);
    // the GBA's own picture so far (the BIOS's intro and wait, with gba_fast_boot off) stays visible: the
    // status then takes a band over its lower part; with none, a dark panel
    uint64_t latest = 0;
    const uint32_t* fb = gba::exists(chan) ? gba::finished_frame(chan, &latest) : nullptr;
    const bool picture = fb && latest != 0;
    float y0 = p0.y;
    if (picture) {
        if (latest != b.tex_frame || !b.tex) {
            b.tex = aurora_imgui_update_texture(b.tex, kW, kH, fb);
            b.tex_frame = latest;
        }
        aurora_imgui_add_image_nearest(list, b.tex, r[0], r[1], r[2], r[3]);
        y0 = p0.y + std::round(r[3] * 0.62f);
    }
    list->AddRectFilled(ImVec2(p0.x, y0), p1, picture ? IM_COL32(10, 16, 40, 215) : IM_COL32(12, 18, 36, 240));
    list->AddRect(p0, p1, accent, 0.0f, 0, std::max(1.0f, s));
    const float cx = p0.x + r[2] * 0.5f, bh = p1.y - y0;
    const float fs = std::max(10.0f, (picture ? 12.0f : 13.0f) * s), fh = std::max(9.0f, (picture ? 9.0f : 10.0f) * s);
    char head[32], line[64];
    std::snprintf(head, sizeof head, "Player %d", chan + 1);
    const char* what = ph == 1 ? "Connecting..." : ph == 3 ? "Starting..." : nullptr;
    if (!what) {
        std::snprintf(line, sizeof line, "Loading the GBA program... %u%%", pct);
        what = line;
    }
    const float bar_h = ph == 2 ? std::max(3.0f, 4.0f * s) : 0.0f;
    const float block = fh + 0.35f * fs + fs + (bar_h > 0 ? 0.5f * fs + bar_h : 0.0f);
    float y = y0 + std::max(0.0f, (bh - block) * 0.5f);
    text_centred(list, font, fh, cx, y, accent, head);
    y += fh + 0.35f * fs;
    text_centred(list, font, fs, cx, y, IM_COL32(235, 240, 250, 255), what);
    if (bar_h > 0) {
        y += fs + 0.5f * fs;
        const float bw = r[2] * 0.7f, bx = cx - bw * 0.5f;
        list->AddRectFilled(ImVec2(bx, y), ImVec2(bx + bw, y + bar_h), IM_COL32(50, 60, 90, 255), bar_h * 0.5f);
        list->AddRectFilled(ImVec2(bx, y), ImVec2(bx + bw * float(pct) / 100.0f, y + bar_h), accent, bar_h * 0.5f);
    }
    return true;
}

float bonus_text(ImDrawList* list, hud::menuart::Font& font, const char* text, int chan, const float a[4], float u, float seen) {
    const float size = kBonusUnits / float(font.gh);
    const hud::menuart::Ink ink = hud::menuart::ink(font, text, 1.0f);
    hud::menuart::draw_text(list, font, text, ImVec2(a[0], a[1]),
                            chan & 1 ? a[2] / u - kBonusEdge - ink.right * size : kBonusEdge - ink.left * size,
                            chan & 2 ? a[3] / u - kBonusEdge - ink.bottom * size : kBonusEdge - ink.top * size, u, size, 1.0f,
                            0x180A00FF, 0xFDF9EEFF, seen);
    return kBonusEdge + (ink.right - ink.left) * size;
}

void bonus_place(int chan, const float a[4], float u, float scale, int capital, float r[4]) {
    const float edge = kBonusEdge * u;
    r[0] = std::round(chan & 1 ? a[0] + a[2] - edge - r[2] + scale : a[0] + edge - scale);
    r[1] = std::round(chan & 2 ? a[1] + a[3] - edge - float(kBonusBase) * scale : a[1] + edge - float(kBonusBase - capital) * scale);
}

float overlay_scale(int width, int height) {
    const std::string& v = ffcc::options::get("overlay_scale");
    return layout::scale(v == "auto" ? 0.0f : std::strtof(v.c_str(), nullptr), width, height);
}

float pane_scale(int width, int height) {
    const float s = overlay_scale(width, height);
    if (!eight_layout() || width <= 0 || height <= 0) return s;
    // four panes and five margins across (240 s x 4 + 4 s x 5 = 980 s)
    if (ffcc::options::get("overlay_scale") == "auto") {
        int k = std::max(1, int(s));
        while (k > 1 && 4 * kW * k + 20 * k > width) --k;
        return float(k);
    }
    const float fit = std::min(float(width) / float(4 * kW + 20), float(height) / float(2 * kH + 12));
    return std::max(0.25f, std::min(s, fit));
}

void pane_rect(int chan, int width, int height, float r[4]) {
    Geometry g;
    g.width = width;
    g.height = height;
    g.scale = pane_scale(width, height);
    g.margin = int(std::lround(4 * g.scale));
    g.rect(chan, r);
}

void reread() {
    g_stats = ffcc::options::get("gba_stats") != "hidden";
    const std::string& bonus = ffcc::options::get("gba_bonus");
    g_bonus_hearts = bonus == "hearts";
    g_bonus_on_map = bonus != "below";   // hearts: where that can't be
    g_map_label = ffcc::options::on("gba_map_label");
    const std::string& lettering = ffcc::options::get("gba_bonus_font");
    g_bonus_font = lettering == "bold" ? 0 : lettering == "thin" ? 1 : -1;
    for (Panels& p : g_panels) p.full.clear();   // the next picture is drawn again, changed or not
}

void configure(AuroraConfig& config) {
    g_hud = ffcc::options::on("hud");
    const std::string& screens = ffcc::options::get("gba_screens");
    reread();
    g_shared = shared_map();
    g_screens = screens == "panels" || g_shared ? Screens::Panels : screens == "full" ? Screens::Full : Screens::Corner;
    const char* v = env("FFCC_GBA_PANES");
    const unsigned ports = port_gba_ports();
    if (v && !std::strncmp(v, "test", 4)) {
        g_mode = Mode::Test;
        g_test_panes = v[4] == ':' ? std::clamp(std::atoi(v + 5), 1, kMaxPanes) : kTestPanes;
    } else if (v && !std::strcmp(v, "0")) {
        g_mode = Mode::Off;
    } else {
        g_mode = ports ? Mode::Gba : Mode::Off;
    }
    if (const char* p = env("FFCC_PANE_PLANT"))
        g_plant = !std::strcmp(p, "stale") ? Plant::Stale : !std::strcmp(p, "scale") ? Plant::Scale
                : !std::strcmp(p, "efb") ? Plant::Efb : !std::strcmp(p, "boot_late") ? Plant::BootLate : Plant::None;
    ffcc::status::set("gba_pane_mode", g_mode == Mode::Gba ? "gba" : g_mode == Mode::Test ? "test" : "off");
    if (g_mode == Mode::Off) return;
    g_count = 0;
    const unsigned all = ports | (unsigned(port_gba_upper_ports()) & 0xF) << 4;   // + players 5-8
    for (int c = 0; c < kMaxPanes; ++c)
        if (g_mode == Mode::Test ? c < g_test_panes : (all >> c & 1) != 0) g_panes[g_count++].chan = c;
    if (g_mode == Mode::Gba && g_screens == Screens::Panels && !g_hud) gba::set_picture_hook(&picture_hook);
    // another player's picture isn't drawn at all; a trace compares every GBA's, so a traced run draws them
    if (g_mode == Mode::Gba && !ffcc::trace::enabled())
        for (int i = 0; i < g_count; ++i)
            if (other_seats(g_panes[i].chan)) gba::hide_picture(g_panes[i].chan);
    config.imGuiInitCallback = &init_imgui;
    if (const char* p = env("FFCC_PANE_LOG")) {
        g_log = std::fopen(p, "w");
        if (g_log && g_mode == Mode::Gba) gba::set_frame_hook(&frame_hook);
    }
    if (const char* r = env("FFCC_PANE_READBACK_ROW")) g_readback_row = std::atoll(r);
    if (const char* p = env("FFCC_PANE_READBACK")) g_readback_prefix = p;
    if (g_readback_prefix.empty()) g_readback_row = -1;
    if (g_plant != Plant::None) ffcc::status::set("gba_pane_plant", env("FFCC_PANE_PLANT"));
}

bool enabled() { return g_mode != Mode::Off; }

bool bonus_lettered() { return g_bonus_hearts && g_mode == Mode::Gba && g_screens == Screens::Panels; }

bool other_seats(int chan) {
    static const int seat = [] {
        const char *net = env("FFCC_NET"), *s = env("FFCC_NET_SEAT"), *spec = env("FFCC_NET_SPECTATOR"), *all = env("FFCC_NET_PANES");
        if (all && !std::strcmp(all, "own")) return s ? std::atoi(s) : 0;   // as online, without a session: for pictures
        if (!net || !std::strcmp(net, "0") || !s || (spec && !std::strcmp(spec, "1")) || (all && !std::strcmp(all, "all"))) return -1;
        if (ffcc::options::get("gba_online") == "all") return -1;
        return std::atoi(s);
    }();
    return seat >= 0 && chan != seat;
}

bool shared_map() {
    static const bool on = [] {
        const char* net = env("FFCC_NET");
        return ffcc::options::get(net && std::strcmp(net, "0") ? "gba_online" : "gba_maps") == "shared";
    }();
    return on;
}

void shared_map_rect(int width, int height, float r[4]) {
    const bool top = ffcc::options::get("gba_map_place") == "top";
    float area[4];
    block_area(width, height, area);
    const float s = overlay_scale(width, height);
    r[2] = std::round(float(layout::kStatusX) * s);
    r[3] = std::round(float(layout::kStatusH) * s);
    // in the middle, or as far left of it as the enemy's data beside it needs, and clear of the bonus conditions on its line
    const int pl = top ? 0 : 2, pr = pl + 1;
    const float right = area[0] + area[2], gap = 4 * s;
    float x = (float(width) - r[2]) * 0.5f;
    const float room = right - block_reach(pr, area[3]) - (float(kCardMost) * s + gap) - r[2];
    if (x > room && room >= area[0] + block_reach(pl, area[3])) x = room;
    const float lo = area[0] + g_panels[pl].bonus_reach * area[3] / 448.0f + gap;
    const float hi = right - g_panels[pr].bonus_reach * area[3] / 448.0f - gap - r[2];
    x = lo > hi ? (lo + hi) * 0.5f : std::clamp(x, lo, hi);
    r[0] = std::round(x);
    r[1] = std::round(top ? area[1] + 4 * s : area[1] + area[3] - 4 * s - r[3]);
}

void block_area(int width, int height, float r[4]) {
    const float w = float(width), h = float(height), wide = 16.0f / 9.0f;
    const float set = ffcc::p5::widescreen_aspect(), aspect = set > 0.0f ? set : 4.0f / 3.0f;   // auto: the window's own
    r[3] = std::min(h, w / aspect);
    r[2] = r[3] * (ffcc::options::get("hud_placement") == "16:9" ? std::min(aspect, wide) : aspect);
    r[0] = (w - r[2]) * 0.5f;
    r[1] = (h - r[3]) * 0.5f;
}

void corner_area(int width, int height, float r[4]) {
    block_area(width, height, r);
    if (r[2] >= r[3] * (16.0f / 9.0f) - 1.0f) return;
    r[1] = 0.0f;
    r[3] = float(height);
    r[2] = ffcc::options::get("hud_placement") == "16:9" ? std::min(float(width), r[3] * (16.0f / 9.0f)) : float(width);
    r[0] = (float(width) - r[2]) * 0.5f;
}

void before_capture() {
    if (g_mode == Mode::Off || g_plant != Plant::Efb || g_count == 0) return;
    draw_into_efb(geometry());
}

void compose(long long row) {
    if (g_mode == Mode::Off || g_hud) return;   // the HUD draws the GBA pictures
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) return;   // Aurora began no ImGui frame (no target yet)
    ++g_composes;
    if (g_mode == Mode::Test) ++g_test_frame;
    const Geometry g = geometry();
    if (g.width <= 0 || g.height <= 0) return;
    g_scale = g.scale;
    ImDrawList* list = ImGui::GetBackgroundDrawList();
    std::vector<std::pair<int, uint64_t>> shown;
    int drawn = 0, booting = 0;   // booting: panes showing the boot status (a readback takes those too)
    for (int i = 0; i < g_count; ++i) {
        Pane& p = g_panes[i];
        if (g_mode == Mode::Gba && other_seats(p.chan)) continue;
        if (g_mode == Mode::Gba) {   // while the GBA boots, its status instead of its screen (panes.h)
            float br[4];
            g.rect(p.chan, br);
            if (boot_status(list, p.chan, br, row)) {
                ++booting;
                continue;
            }
        }
        if (g_mode == Mode::Gba && !gba::exists(p.chan)) continue;
        if (g_mode == Mode::Gba && ffcc::hud::menus::takes(p.chan)) continue;   // the menu view draws it
        // the map button; with one map for all that is mphud.cpp's, and a pane here the bonus condition or an enemy's data
        if (g_mode == Mode::Gba && !g_shared && ffcc::hud::maptoggle::hidden(p.chan) && map_screen(p.chan)) continue;
        uint64_t frame = 0, latest = 0;
        const uint32_t* px = pick(p, frame, latest);
        if (!px || latest == 0) continue;   // no frame finished yet (a GBA with no program): no pane
        float pr[4];
        g.rect(p.chan, pr);
        const bool panels = g_mode == Mode::Gba && compose_panels(list, p.chan, px, pr);
        if (panels) {
            p.uploaded = ~0ull;   // the whole picture isn't in the texture
        } else if (frame != p.uploaded || !p.tex) {
            p.tex = aurora_imgui_update_texture(p.tex, kW, kH, px);
            p.uploaded = frame;
            ++g_uploads;
            if (g_log)
                std::fprintf(g_log, "U,%d,%llu,%08X\n", p.chan, static_cast<unsigned long long>(frame), crc_of(px, kPixels * 4));
        } else if (i == 0) {
            ++g_repeats;   // pane 0 showed the same frame as at the last present
        }
        p.shown = frame;
        float r[4];
        g.rect(p.chan, r);
        if (g_plant == Plant::Scale) {   // planted: drawn one scale step off (s - 1, or s + 1 at s < 1.5)
            const float s = g.scale >= 1.5f ? g.scale - 1 : g.scale + 1;
            r[2] = float(std::lround(kW * s));
            r[3] = float(std::lround(kH * s));
        }
        if (!panels) aurora_imgui_add_image_nearest(list, p.tex, r[0], r[1], r[2], r[3]);
        ++drawn;
        shown.emplace_back(p.chan, frame);
        if (g_log)
            std::fprintf(g_log, "P,%lld,%u,%d,%llu,%llu\n", row, port_vi_fields(), p.chan,
                         static_cast<unsigned long long>(frame), static_cast<unsigned long long>(latest));
    }
    if (g_mode == Mode::Gba) compose_cards(list, g), compose_bonuses(list, g);
    g_drawn = drawn;
    if (g_readback_row >= 0 && !g_readback_requested && !g_readback_done && row >= g_readback_row && (drawn || booting))
        request_readback(row, g, shown);
}

void after_present() {
    if (g_mode == Mode::Off) return;
    collect_readback();
}

void finish(void (*present)()) {
    if (g_mode == Mode::Off) return;
    for (int i = 0; i < 8 && g_readback_requested && !g_readback_done; ++i) {
        if (present) present();
        collect_readback();
    }
    int cores = 0;
    for (int c = 0; c < gba::kChans; ++c) cores += gba::exists(c) ? 1 : 0;
    ffcc::status::set("gba_cores", cores);
    ffcc::status::set("gba_panes", g_drawn);
    ffcc::status::set("gba_pane_scale", static_cast<long long>(std::lround(g_scale)));
    char sc[32];
    std::snprintf(sc, sizeof sc, "%.6g", g_scale);
    ffcc::status::set("gba_pane_scale_exact", sc);
    ffcc::status::set("gba_pane_uploads", g_uploads);
    ffcc::status::set("gba_pane_composes", g_composes);
    ffcc::status::set("gba_pane_repeats", g_repeats);
    ffcc::status::set("gba_boot_status_draws", g_boot_draws);
    ffcc::status::set("gba_panels_drawn", g_panels_drawn);
    if (g_log) {
        std::fflush(g_log);
        std::fclose(g_log);
        g_log = nullptr;
    }
}

}  // namespace ffcc::panes
