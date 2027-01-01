// port/hud/mphud.cpp: the native multiplayer HUD (see mphud.h). Own code on Aurora's ImGui and the
// shared minimap (minimap.h); the client's globals by its symbols (the decomp's
// gba/config/GCCE01/cli/symbols.txt, the USA client; P4's native layout equal to it).
#include "mphud.h"

#include <aurora/imgui.h>
#include <aurora/present_readback.h>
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
#include "../gba/core.h"
#include "../gba/panes.h"
#include "../options.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "maptoggle.h"
#include "menuview.h"
#include "minimap.h"
#include "radar.h"
#include "view.h"

extern "C" float port_scene_bars(void);   // game/src/p_graphic.cpp: a story scene's black bars, 0 none to 1 whole

namespace ffcc::hud::mp {
namespace {

using minimap::Marker;
using minimap::Window;
using minimap::window_of;
using minimap::s16;
using minimap::u32;

constexpr int kW = 240, kH = 160, kPixels = kW * kH;
constexpr int kPorts = 8;    // controller ports 0-3, and 4-7: players 5-8 (GBA ports 5-8)
constexpr int kQPorts = 4;   // the channels of one GbaQue (the log's Q line: the first's)

// the client's globals (USA ffcc_cli.bin, symbols.txt)
constexpr uint32_t kMenuHasInput = 0x03002ACC;   // u8: LINK_CTRL_MODE gave the menu the keys
constexpr uint32_t kMode = 0x03003094;           // u32: MODE_FIELD 0, CMAKE 1, SHOP 2, SMITH 3, CONTROLLER 4
constexpr uint32_t kScreen = 0x03003090;         // s32
constexpr uint32_t kBonusStr = 0x03002F20;       // char[2][65]
constexpr uint32_t kRadarType = 0x03002ED0;      // the client's own copy of its kind

enum class Plant { None, StaleMarker, WrongPanel };

struct Client {
    bool client = false;   // runs_client
    int menu = 0, mode = 0, screen = 0, radar = 0;
    std::string bonus[2];
    uint32_t bonus_crc = 0;
    const uint32_t* fb = nullptr;
    uint64_t frame = 0;
};

struct Panel {
    ImTextureID tex = 0;
    uint64_t frame = ~0ull;
    int source = -1;
};

bool g_on = false;
bool g_shared = false;   // panes::shared_map(): only the one map (minimap::draw_shared); the panes draw the rest
Plant g_plant = Plant::None;
FILE* g_log = nullptr;
std::vector<uint8_t> g_last_q;
std::vector<Marker> g_prev_enemies;   // the stale plant's previous present
Panel g_panels[kPorts];
long long g_presents = 0, g_minimap = 0, g_markers = 0, g_strips = 0, g_menus = 0, g_panes = 0, g_private = 0;
minimap::Map g_map;
unsigned g_ports = 0;
long long g_drawn[kPorts][3];   // per port: presents with its strip, menu panel, pane drawn

// What a port got this present: counted per port (status hud_seats), and with players 5-8 configured
// (the 8-player layout) an L line per element with its rect: L,row,present,port,strip|menu|pane,x,y,w,h
// (present: the HUD's present count; a row can hold two presents)
void drawn(int c, const char* kind, long long row, float x, float y, float w, float h) {
    g_drawn[c][kind[0] == 's' ? 0 : kind[0] == 'm' ? 1 : 2] += 1;
    if (g_log && (g_ports >> kQPorts))
        std::fprintf(g_log, "L,%lld,%lld,%d,%s,%d,%d,%d,%d\n", row, g_presents, c, kind, int(x), int(y), int(w), int(h));
}

// shots
std::string g_shot_dir;
std::vector<long long> g_shot_rows;
size_t g_shot_next = 0;
bool g_shot_pending = false;
std::string g_shot_prefix;
long long g_shots = 0;

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

uint32_t crc_of(const void* p, size_t n) { return ffcc::trace::Crc32{}.bytes(p, n).value; }

uint8_t cread8(int c, uint32_t a) { return gba::read8(c, gba::to_native(c, a)); }
uint32_t cread32(int c, uint32_t a) { return gba::read32(c, gba::to_native(c, a)); }

Client read_client(int c) {
    Client k;
    if (!gba::exists(c)) return k;
    k.fb = gba::finished_frame(c, &k.frame);
    k.client = gba::runs_client(c);
    if (!k.client) return k;
    k.menu = cread8(c, kMenuHasInput);
    k.mode = int(cread32(c, kMode));
    k.screen = int(cread32(c, kScreen));
    k.radar = int(cread32(c, kRadarType));
    const uint32_t base = gba::to_native(c, kBonusStr);
    char raw[130];
    for (int i = 0; i < 130; ++i) raw[i] = char(gba::read8(c, base + uint32_t(i)));
    for (int l = 0; l < 2; ++l) {
        const char* s = raw + l * 65;
        size_t n = 0;
        while (n < 64 && s[n]) ++n;
        k.bonus[l].assign(s, n);
    }
    const std::string text = k.bonus[0] + "\n" + k.bonus[1];
    k.bonus_crc = crc_of(text.data(), text.size());
    return k;
}

bool menu_open(const Client& k) { return k.client && (k.menu == 1 || (k.mode >= 1 && k.mode <= 3)); }

void init_imgui(const AuroraWindowSize*) {
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
}

// GbaQue's bytes the minimap reads (the log's Q line; hud_tests.py's layout)
void que_bytes(const uint8_t* q, std::vector<uint8_t>& out) {
    out.clear();
    auto add = [&](uint32_t off, size_t n) { out.insert(out.end(), q + off, q + off + n); };
    for (int c = 0; c < kQPorts; ++c) {
        add(kQuePlayerData + uint32_t(c) * kPInfoSize + 3, 1);
        add(kQuePlayerData + uint32_t(c) * kPInfoSize + kPInfoMapPos, 4);
    }
    add(kQueEnemies, size_t(kEnemies) * kEntitySize);
    add(kQueMapItems, size_t(kMapItems) * kEntitySize);
    add(kQueMapItemCount, 1);
    add(kQueScrInitEnd, 4);
    add(kQueRadarType, 4);
    add(kQueSingleMode, 1);
}

void hex_line(FILE* f, const char* tag, long long row, const std::vector<uint8_t>& b) {
    static const char* kHex = "0123456789ABCDEF";
    std::string s;
    s.reserve(b.size() * 2);
    for (uint8_t x : b) {
        s += kHex[x >> 4];
        s += kHex[x & 15];
    }
    std::fprintf(f, "%s,%lld,%s\n", tag, row, s.c_str());
}

// panes::shared_map(): the one map (minimap::draw_shared) in the middle of the bottom (gba_map_place), as large as a player's own:
// the area with GbaQue's m_mapObjWork on it, the enemies and treasure any player's GBA is sent, and the players
constexpr uint32_t kQueMapObjs = 0x2B00;   // u8 count, +4 u32 drawn flags, +8 entries of 12: u8 type, +4 s16 x0, y0, x1, y1
// Port c's GbaQue and its channel there: ports 4-7 (players 5-8) are the second's channels 0-3
const uint8_t* que_of(const GameView& v, int c) { return c < kQPorts ? v.gbaque : v.gbaque2; }

bool active(const GameView& v, int c) {
    const uint8_t* q = que_of(v, c);
    return q && minimap::player_active(q, c & 3);
}

// The minimap's markers: the active players, then the union of what each active channel's GBA is
// sent (absolute map units: the entity's own position; players 5-8's from their own GbaQue)
void minimap_markers(const GameView& v, std::vector<Marker>& out) {
    out.clear();
    bool e_vis[2][kEnemies] = {}, t_vis[2][kMapItems] = {};
    std::vector<Marker> ms;
    for (int c = 0; c < kPorts; ++c) {
        if (!active(v, c)) continue;
        const uint8_t* q = que_of(v, c);
        const int ch = c & 3, k = c < kQPorts ? 0 : 1;
        int x = 0, z = 0;
        minimap::player_pos(q, ch, &x, &z);
        out.push_back(Marker{'P', c, x, z});
        minimap::filter(q, ch, minimap::radar_kind(q, ch), false, ms, nullptr);
        for (const Marker& m : ms) (m.type == 'E' ? e_vis[k] : t_vis[k])[m.index] = true;
    }
    for (int i = 0; i < kEnemies; ++i)
        for (int k = 0; k < 2; ++k)
            if (e_vis[k][i]) {   // the first queue's entry when both send it
                const uint8_t* e = (k ? v.gbaque2 : v.gbaque) + kQueEnemies + size_t(i) * kEntitySize;
                out.push_back(Marker{'E', i, s16(e + 8), s16(e + 10)});
                break;
            }
    for (int i = 0; i < kMapItems; ++i)
        for (int k = 0; k < 2; ++k)
            if (t_vis[k][i]) {
                const uint8_t* t = (k ? v.gbaque2 : v.gbaque) + kQueMapItems + size_t(i) * kEntitySize;
                out.push_back(Marker{'T', i, s16(t + 8), s16(t + 10)});
                break;
            }
}

// ---- shots ------------------------------------------------------------------------------------
bool write_file(const std::string& path, const void* data, size_t n) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(data, 1, n, f) == n;
    return std::fclose(f) == 0 && ok;
}

std::string json_esc(const std::string& s) {
    std::string o;
    for (char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == '"' || c == '\\') { o += '\\'; o += ch; }
        else if (c < 0x20 || c >= 0x7F) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += ch;
    }
    return o;
}

void take_shot(long long row, const GameView& v, const Client* cl, int width, int height) {
    char name[32];
    std::snprintf(name, sizeof name, "/row%06lld", row);
    g_shot_prefix = g_shot_dir + name;
    std::string j = "{\"row\": " + std::to_string(row) + ", \"target\": [" + std::to_string(width) + ", " +
                    std::to_string(height) + "], \"scale\": " + std::to_string(ffcc::panes::overlay_scale(width, height)) +
                    ", \"hud\": " + (g_on ? "true" : "false") + ", \"link_running\": " + std::to_string(v.link_running) +
                    ", \"clients\": [";
    for (int c = 0; c < kPorts; ++c) {
        const Client& k = cl[c];
        if (c) j += ", ";
        if (k.fb) write_file(g_shot_prefix + ".p" + std::to_string(c) + ".rgba", k.fb, kPixels * 4);
        j += "{\"port\": " + std::to_string(c) + ", \"exists\": " + (gba::exists(c) ? "true" : "false") +
             ", \"frame\": " + std::to_string(k.frame) + ", \"client\": " + (k.client ? "true" : "false") +
             ", \"menu\": " + std::to_string(k.menu) + ", \"mode\": " + std::to_string(k.mode) +
             ", \"screen\": " + std::to_string(k.screen) + ", \"radar\": " + std::to_string(k.radar) +
             ", \"bonus\": [\"" + json_esc(k.bonus[0]) + "\", \"" + json_esc(k.bonus[1]) + "\"]";
        const GameView::Cmds& cm = v.cmds[c];
        j += ", \"cmds\": {\"present\": " + std::to_string(cm.present) + ", \"sel\": " + std::to_string(cm.sel) + ", \"items\": [";
        for (int i = 0; i < cm.num; ++i) {
            j += (i ? ", [" : "[") + std::to_string(cm.item[i]) + ", \"" + json_esc(cm.label[i] ? cm.label[i] : "") + "\"]";
        }
        j += "]}}";
    }
    j += "]";
    if (v.gbaque) {
        write_file(g_shot_prefix + ".que", v.gbaque + 0x30, 0x2D64 - 0x30);   // GameCube offsets 0x30.. (view.h)
        j += ", \"que\": {\"offset\": 48, \"length\": " + std::to_string(0x2D64 - 0x30) + "}";
    }
    if (v.map_file && v.map_len) write_file(g_shot_prefix + ".mcd", v.map_file, v.map_len);
    g_shot_pending = aurora_present_readback_request();
    j += std::string(", \"readback_requested\": ") + (g_shot_pending ? "true" : "false") + "}\n";
    write_file(g_shot_prefix + ".json", j.data(), j.size());
    ++g_shots;
}

void collect_shot() {
    if (!g_shot_pending) return;
    uint32_t w = 0, h = 0;
    int r = aurora_present_readback_get(nullptr, 0, &w, &h);
    if (r == 0) return;
    if (r == 2) {
        std::vector<uint8_t> px(size_t(w) * h * 4);
        if (aurora_present_readback_get(px.data(), px.size(), &w, &h) == 1) {
            write_file(g_shot_prefix + ".rgba", px.data(), px.size());
            const std::string meta = "{\"width\": " + std::to_string(w) + ", \"height\": " + std::to_string(h) + "}\n";
            write_file(g_shot_prefix + ".size.json", meta.data(), meta.size());
        }
    }
    g_shot_pending = false;
}

}  // namespace

void configure(AuroraConfig& config) {
    g_on = ffcc::options::on("hud");
    if (const char* d = env("FFCC_HUD_SHOTS")) {
        g_shot_dir = d;
        if (const char* r = env("FFCC_HUD_SHOT_ROWS"))
            for (const char* p = r; *p;) {
                g_shot_rows.push_back(std::atoll(p));
                while (*p && *p != ',') ++p;
                if (*p == ',') ++p;
            }
        std::sort(g_shot_rows.begin(), g_shot_rows.end());
    }
    g_shared = !g_on && (port_gba_ports() | unsigned(port_gba_upper_ports())) != 0 && ffcc::panes::enabled() && ffcc::panes::shared_map();
    if (!g_on && !g_shared && g_shot_rows.empty()) return;
    g_ports = port_gba_ports() | (unsigned(port_gba_upper_ports()) & 0xF) << 4;   // + players 5-8
    if (!config.imGuiInitCallback) config.imGuiInitCallback = &init_imgui;
    if (!g_on) return;
    ffcc::status::set("hud", "native");
    if (const char* p = env("FFCC_HUD_LOG")) g_log = std::fopen(p, "w");
    if (const char* p = env("FFCC_HUD_PLANT")) {
        g_plant = !std::strcmp(p, "stale_marker") ? Plant::StaleMarker : !std::strcmp(p, "wrong_panel") ? Plant::WrongPanel : Plant::None;
        if (g_plant != Plant::None) ffcc::status::set("hud_plant", p);
    }
}

bool on() { return g_on; }

void compose(long long row) {
    const bool shot = g_shot_next < g_shot_rows.size() && row >= g_shot_rows[g_shot_next] && !g_shot_pending;
    if (!g_on && !g_shared && !shot) return;
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx || !ctx->WithinFrameScope) return;
    const AuroraWindowSize ws = aurora_get_window_size();
    const int width = int(ws.native_fb_width), height = int(ws.native_fb_height);
    if (width <= 0 || height <= 0) return;
    GameView v;
    v.want_cmds = 1;
    read_view(&v);
    Client cl[kPorts];
    for (int c = 0; c < kPorts; ++c)
        if (g_ports >> c & 1) cl[c] = read_client(c);
    if (g_shared && v.gbaque && v.link_running && int32_t(u32(v.gbaque + kQueScrInitEnd)) != 0 && int8_t(v.gbaque[kQueSingleMode]) == 0 &&
        port_scene_bars() <= 0.0f && v.hud_alpha > 0.0f && !maptoggle::hidden(0)) {
        std::vector<Marker> ms;
        minimap_markers(v, ms);
        static minimap::Map map;
        float r[4];
        ffcc::panes::shared_map_rect(width, height, r);
        if (!ms.empty())
            minimap::draw_shared(ImGui::GetBackgroundDrawList(), map, v.map_file, v.map_len, v.gbaque + kQueMapObjs, ms, window_of(ms, 5, 4),
                                 ffcc::panes::overlay_scale(width, height), r);
    }
    if (!g_on && !shot) return;
    if (!g_on) {   // a shot of what is on screen without the HUD (the panes or the game alone)
        while (g_shot_next < g_shot_rows.size() && row >= g_shot_rows[g_shot_next]) ++g_shot_next;
        take_shot(row, v, cl, width, height);
        return;
    }
    ++g_presents;
    const uint8_t* q = v.gbaque;
    const float s = ffcc::panes::overlay_scale(width, height);
    ImDrawList* list = ImGui::GetBackgroundDrawList();
    const float fs = 7.0f * s;

    // ---- the log's sources: GbaQue's bytes, the caravans' raw fields, the clients ----------------
    if (g_log) {
        if (q) {
            static std::vector<uint8_t> now;
            que_bytes(q, now);
            if (now != g_last_q) {
                g_last_q = now;
                hex_line(g_log, "Q", row, now);
            }
        }
        for (int c = 0; c < kPorts; ++c) {
            const GameView::Cmds& cm = v.cmds[c];
            if (cm.present && cm.raw) {
                const uint8_t* w = cm.raw;
                auto s16r = [](const uint8_t* p) { int16_t x; std::memcpy(&x, p, 2); return int(x); };
                const int sel = s16r(w + v.off_sel), num = s16r(w + v.off_num);
                const int e0 = s16r(w + v.off_equip), e2 = s16r(w + v.off_equip + 4);
                // m_inventoryItems: 64 items, 96 permanent and 4 temporary artifacts (gobjwork.h)
                auto inv = [&](int slot) { return slot >= 0 && slot < 164 ? s16r(w + v.off_inv + uint32_t(slot) * 2) : 0; };
                std::string ref, ext, invr;
                for (int k = 0; k < 8; ++k) {
                    const int r = s16r(w + v.off_slot_ref + uint32_t(k) * 2);
                    ref += (k ? ";" : "") + std::to_string(r);
                    ext += (k ? ";" : "") + std::to_string(s16r(w + v.off_extra + uint32_t(k) * 2));
                    invr += (k ? ";" : "") + std::to_string(inv(r));
                }
                std::fprintf(g_log, "R,%lld,%d,%d,%d,%d,%d,%d,%s,%s,%d,%d,%s\n", row, c, sel, num, v.menu_stage_mode, e0, e2,
                             ref.c_str(), ext.c_str(), inv(e0), inv(e2), invr.c_str());
            }
            if (g_ports >> c & 1) {
                // read again here, apart from the drawing's copy: the latest frame and the globals
                uint64_t fr = 0;
                const uint32_t* fb = gba::finished_frame(c, &fr);
                const Client k = read_client(c);
                std::fprintf(g_log, "G,%lld,%d,%d,%d,%d,%llu,%08X,%08X,%zu\n", row, c, k.client ? 1 : 0, k.menu, k.mode,
                             static_cast<unsigned long long>(fr), fb ? crc_of(fb, kPixels * 4) : 0u, k.bonus_crc,
                             k.bonus[0].size() + k.bonus[1].size());
            }
        }
    }

    // ---- the minimap ----------------------------------------------------------------------------
    bool any_active = false;
    if (q)
        for (int c = 0; c < kPorts; ++c) any_active = any_active || active(v, c);
    const bool stage = q && v.link_running && int32_t(u32(q + kQueScrInitEnd)) != 0 && any_active;
    const bool single = q && int8_t(q[kQueSingleMode]) != 0;
    const bool radar_on = ffcc::hud::radar::on();
    const bool shown = stage && !(single && radar_on) && !maptoggle::hidden(0);
    std::vector<Marker> ms;
    Window win;
    if (shown) {
        minimap_markers(v, ms);
        if (g_plant == Plant::StaleMarker) {   // planted: the first enemy from the previous present
            std::vector<Marker> enemies;
            for (const Marker& m : ms)
                if (m.type == 'E') enemies.push_back(m);
            if (!enemies.empty() && !g_prev_enemies.empty())
                for (Marker& m : ms)
                    if (m.type == 'E') {
                        m = g_prev_enemies.front();
                        break;
                    }
            g_prev_enemies = enemies;
        }
        win = window_of(ms, 3, 2);
    }
    if (g_log) {
        std::string m;
        char b[48];
        for (size_t i = 0; i < ms.size(); ++i) {
            std::snprintf(b, sizeof b, "%s%c%d:%d:%d", i ? ";" : "", ms[i].type, ms[i].index, ms[i].dx, ms[i].dz);
            m += b;
        }
        std::fprintf(g_log, "F,%lld,%d,%d,%d,%d,%d,%d,%d,%s\n", row, shown ? 1 : 0, v.link_running, radar_on ? 1 : 0, win.cx,
                     win.cz, win.ww, win.wh, m.c_str());
    }
    if (shown) {
        ++g_minimap;
        g_markers += static_cast<long long>(ms.size());
        const float pw = std::round(192 * s), ph = std::round(128 * s);
        const ImVec2 p0(std::round((float(width) - pw) * 0.5f), std::round(4 * s)), p1(p0.x + pw, p0.y + ph);
        list->AddRectFilled(p0, p1, IM_COL32(8, 16, 40, 150), 6.0f * s);
        const float k = pw / float(win.ww);   // pixels per map unit
        minimap::load(g_map, v, int(std::lround(k)));
        const int vx0 = win.cx - win.ww / 2, vz0 = win.cz - win.wh / 2;
        list->PushClipRect(p0, p1, true);
        minimap::draw_map(list, g_map, p0, k, vx0, vz0, win.ww, win.wh);
        const float ms_scale = std::max(1.0f, s * 0.9f);
        for (const Marker& m : ms) {
            const ImVec2 at(p0.x + float(m.dx - vx0) * k, p0.y + float(m.dz - vz0) * k);
            if (m.type == 'E') minimap::draw_enemy(list, at, ms_scale);
            else if (m.type == 'T') minimap::draw_treasure(list, at, ms_scale);
        }
        for (const Marker& m : ms)   // the players last, on top
            if (m.type == 'P')
                minimap::draw_player(list, ImVec2(p0.x + float(m.dx - vx0) * k, p0.y + float(m.dz - vz0) * k), ms_scale * 1.2f,
                                     minimap::player_colour(m.index));
        list->PopClipRect();
        list->AddRect(p0, p1, IM_COL32(160, 190, 240, 200), 6.0f * s, 0, std::max(1.0f, s * 0.75f));
    }

    // ---- per player: the panel (menu or classic pane) or the strip -------------------------------
    int gba_ports[kPorts], n_gba = 0;
    for (int c = 0; c < kPorts; ++c)
        if ((g_ports >> c & 1) && cl[c].fb && cl[c].frame) gba_ports[n_gba++] = c;
    for (int c = 0; c < kPorts; ++c) {
        if (!(g_ports >> c & 1)) continue;
        const Client& k = cl[c];
        float r[4];
        ffcc::panes::pane_rect(c, width, height, r);
        const bool theirs = ffcc::panes::other_seats(c);   // online: another player's GBA is not on this screen
        if (!theirs && ffcc::panes::boot_status(list, c, r, row)) continue;   // the GBA still boots: its status
        if (ffcc::hud::menus::takes(c)) continue;   // the menu view draws this player's menu
        const bool as_pane = !theirs && !stage && k.fb && k.frame;
        const bool as_menu = !theirs && stage && menu_open(k) && k.fb && k.frame;
        if (as_pane || as_menu) {
            int src = c;   // planted: the next GBA's picture and private text
            if (g_plant == Plant::WrongPanel && as_menu && n_gba > 1)
                for (int i = 0; i < n_gba; ++i)
                    if (gba_ports[i] == c) src = gba_ports[(i + 1) % n_gba];
            const Client& ks = cl[src];
            Panel& p = g_panels[c];
            if (ks.frame != p.frame || src != p.source || !p.tex) {
                p.tex = aurora_imgui_update_texture(p.tex, kW, kH, ks.fb);
                p.frame = ks.frame;
                p.source = src;
            }
            aurora_imgui_add_image_nearest(list, p.tex, r[0], r[1], r[2], r[3]);
            if (as_menu) {
                list->AddRect(ImVec2(r[0], r[1]), ImVec2(r[0] + r[2], r[1] + r[3]), minimap::player_colour(c), 3.0f * s, 0,
                              std::max(1.0f, s));
                ++g_menus;
            } else {
                ++g_panes;
            }
            if (g_log)
                std::fprintf(g_log, "P,%lld,%d,%s,%llu,%08X\n", row, c, as_menu ? "menu" : "pane",
                             static_cast<unsigned long long>(ks.frame), crc_of(ks.fb, kPixels * 4));
            drawn(c, as_menu ? "menu" : "pane", row, r[0], r[1], r[2], r[3]);
            // private information: the bonus objective, only with its player's open menu panel, on a
            // band joined to the panel's inner edge (under it for P1/P2, over it for P3/P4), never
            // over the client's own picture
            if (as_menu && (!ks.bonus[0].empty() || !ks.bonus[1].empty())) {
                const bool top = (c & 2) == 0;
                const float lh = fs + 3 * s;
                float y = top ? r[1] + r[3] + 2 * s : r[1] - 2 * lh - 2 * s;
                list->AddRectFilled(ImVec2(r[0], y - s), ImVec2(r[0] + r[2], y + 2 * lh), IM_COL32(8, 16, 40, 215), 2.0f * s);
                list->AddRect(ImVec2(r[0], y - s), ImVec2(r[0] + r[2], y + 2 * lh), minimap::player_colour(c), 2.0f * s, 0,
                              std::max(1.0f, s * 0.75f));
                for (int l = 0; l < 2; ++l, y += lh)
                    if (!ks.bonus[l].empty())
                        list->AddText(ImGui::GetFont(), fs, ImVec2(r[0] + 4 * s, y), IM_COL32(255, 230, 150, 255), ks.bonus[l].c_str());
                ++g_private;
                if (g_log) {
                    const std::string text = ks.bonus[0] + "\n" + ks.bonus[1];
                    std::fprintf(g_log, "B,%lld,%d,%d,%08X,%zu\n", row, c, src, crc_of(text.data(), text.size()),
                                 ks.bonus[0].size() + ks.bonus[1].size());
                }
            }
            continue;
        }
        // the strip: role and command list at the player's corner, inside the pane's rect
        const GameView::Cmds& cm = v.cmds[c];
        if (!stage || !cm.present || !active(v, c)) continue;
        ++g_strips;
        const int kind = minimap::radar_kind(que_of(v, c), c & 3);
        const bool eight = (g_ports >> kQPorts) != 0;   // players 5-8 configured
        const float lh = fs + (eight ? 2 : 3) * s;
        const bool extra = c >= kQPorts;
        const int rows = 1 + cm.num;
        const float bw = std::round(96 * s), bh = lh * float(rows) + 4 * s;
        const bool right = (c & 1) != 0, bottom = (c & 2) != 0;
        // at the window's edge, beside the game's own corner block (portrait, name, hearts, and in a
        // fight the current command's name at y 96 / 288 of the 640x448 picture, ringmenu.cpp;
        // the design notes), toward the middle: below it for P1/P2, above the bottom block for P3/P4
        // (in the pillarbox's bar when the picture is 4:3). With players 5-8 (the design notes "8
        // players"): their strips beside players 1-4's, one strip further toward the middle, and all
        // below / above players 5-8's own corner blocks (mesmenu.cpp: the second row of blocks, to
        // y 144 / from 312 of 448), rows a little tighter so a top and a bottom strip of 8 commands
        // never meet
        const float inner = extra ? bw + std::round(4 * s) : 0.0f;
        float a[4];
        ffcc::panes::corner_area(width, height, a);
        const float x = right ? std::round(a[0] + a[2]) - std::round(4 * s) - bw - inner : std::round(a[0]) + std::round(4 * s) + inner;
        const float top = eight ? 152.0f : 112.0f, end = eight ? 304.0f : 376.0f;
        const float y = bottom ? std::round(float(height) * (end / 448.0f)) - bh : std::round(float(height) * (top / 448.0f));
        list->AddRectFilled(ImVec2(x, y), ImVec2(x + bw, y + bh), IM_COL32(8, 16, 40, 150), 4.0f * s);
        list->AddRect(ImVec2(x, y), ImVec2(x + bw, y + bh), minimap::player_colour(c), 4.0f * s, 0, std::max(1.0f, s * 0.75f));
        char head[48];
        std::snprintf(head, sizeof head, "P%d  %s", c + 1, minimap::kind_name(kind));
        list->AddText(ImGui::GetFont(), fs, ImVec2(x + 3 * s, y + 2 * s), minimap::player_colour(c), head);
        drawn(c, "strip", row, x, y, bw, bh);
        std::string items;
        for (int i = 0; i < cm.num; ++i) {
            const float ty = y + 2 * s + lh * float(i + 1);
            const bool sel = i == cm.sel;
            if (sel) list->AddRectFilled(ImVec2(x + 2 * s, ty - s), ImVec2(x + bw - 2 * s, ty + lh - 2 * s), IM_COL32(90, 120, 200, 170), 2.0f * s);
            const char* label = cm.label[i] ? cm.label[i] : "-";
            list->AddText(ImGui::GetFont(), fs, ImVec2(x + 6 * s, ty), sel ? IM_COL32(255, 255, 255, 255) : IM_COL32(200, 210, 230, 230), label);
            items += (i ? ";" : "") + std::to_string(cm.item[i]);
        }
        if (g_log) std::fprintf(g_log, "C,%lld,%d,%d,%d,%s\n", row, c, cm.sel, cm.num, items.c_str());
    }
    if (shot) {
        while (g_shot_next < g_shot_rows.size() && row >= g_shot_rows[g_shot_next]) ++g_shot_next;
        take_shot(row, v, cl, width, height);
    }
}

void after_present() { collect_shot(); }

void finish(void (*present)()) {
    for (int i = 0; i < 8 && g_shot_pending; ++i) {
        if (present) present();
        collect_shot();
    }
    if (g_shots) ffcc::status::set("hud_shots", g_shots);
    if (!g_on) return;
    ffcc::status::set("hud_presents", g_presents);
    ffcc::status::set("hud_minimap_shown", g_minimap);
    ffcc::status::set("hud_markers", g_markers);
    ffcc::status::set("hud_strips", g_strips);
    ffcc::status::set("hud_panels_menu", g_menus);
    ffcc::status::set("hud_panels_pane", g_panes);
    ffcc::status::set("hud_private_drawn", g_private);
    if (g_ports >> kQPorts) {   // the 8-player layout: what each port got
        static const char* kKinds[3] = {"strip", "menu", "pane"};
        for (int c = 0; c < kPorts; ++c)
            for (int k = 0; k < 3; ++k)
                if (g_drawn[c][k]) {
                    char key[16];
                    std::snprintf(key, sizeof key, "p%d_%s", c + 1, kKinds[k]);
                    ffcc::status::count("hud_seats", key, g_drawn[c][k]);
                }
    }
    if (g_log) {
        std::fflush(g_log);
        std::fclose(g_log);
        g_log = nullptr;
    }
}

}  // namespace ffcc::hud::mp
