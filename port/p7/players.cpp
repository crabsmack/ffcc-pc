// port/p7/players.cpp: up to 8 players (port/p7/players.h).
#include "players.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "../options.h"
#include "../runtime/runtime.h"
#include "../status.h"

namespace ffcc::players {
namespace {
int g_max = kGcSeats;
bool g_hp_extended = false;   // player_hp_scaling=extended
bool g_hp_plant = false;      // FFCC_P7_PLANT=hp_step: the extended step one point too large (the control)
int g_hp_notes = 0;
bool g_circle = false;        // party_circle=scaled
}

void init() {
    g_max = ffcc::options::get("max_players") == "8" ? kMaxSeats : kGcSeats;
    ffcc::status::set("players_max", static_cast<long long>(g_max));
    g_hp_extended = ffcc::options::get("player_hp_scaling") == "extended";
    if (g_hp_extended) ffcc::status::set("player_hp_scaling", "extended");
    g_circle = ffcc::options::get("party_circle") == "scaled";
    if (g_circle) ffcc::status::set("party_circle", "scaled");
    const char* p = std::getenv("FFCC_P7_PLANT");
    g_hp_plant = p && !std::strcmp(p, "hp_step");   // armed only on its explicit value
}

int max() { return g_max; }

// Each table once (the status's lock stays off the hot paths: C1's loops reach seats 4-7 per object
// per frame); the value is 1, "touched".
void touch(const char* table) {
    static std::atomic<const char*> seen[32];
    for (auto& s : seen) {
        const char* cur = s.load(std::memory_order_relaxed);
        if (cur == table) return;
        if (!cur) {
            if (!s.compare_exchange_strong(cur, table)) {
                if (cur == table) return;
                continue;
            }
            ffcc::status::count(g_max > kGcSeats ? "players_side_touch" : "players_side_touch_at_4", table);
            return;
        }
    }
}

}  // namespace ffcc::players

extern "C" int port_max_players(void) { return ffcc::players::max(); }

// CMonWork::Init (gobjwork.cpp, TARGET_PC), a monster's max HP percent for a party of
// numPlayer > 4 with player_hp_scaling=extended, the table's own step continued past its 4-player row:
// row 0x33 + (n - 4) x (row 0x33 - row 0x32) (the USA disc: 175 + 25 a player: 200/225/250/275 %).
// -1 otherwise: the game's 4-player row (the clamp, the default). Counted in status
// player_hp_extended {"<n>": monsters}; the plant (a wrong step) in player_hp_plant_fired.
extern "C" int port_player_hp_percent(int numPlayer, int row32, int row33) {
    using namespace ffcc::players;
    if (!g_hp_extended || numPlayer <= kGcSeats) return -1;
    int step = row33 - row32;
    if (g_hp_plant) {
        step += 1;
        ffcc::status::count("player_hp_plant_fired", "hp_step");
    }
    ffcc::status::count("player_hp_extended", std::to_string(numPlayer).c_str());
    return row33 + (numPlayer - kGcSeats) * step;
}

// CMonWork::Init's result with max_players 8 (the HP check's observer, tools/p7/players_tests.py --hp):
// the first 64 monsters' "players before after row" (the max HP before and after the player-count step;
// players as GetNumPlayer counted them, 1 on a menu stage) in status list player_hp_log.
extern "C" void port_player_hp_note(int numPlayer, unsigned before, unsigned after) {
    using namespace ffcc::players;
    if (g_max <= kGcSeats || g_hp_notes >= 64) return;
    ++g_hp_notes;
    const std::string s = std::to_string(numPlayer) + " " + std::to_string(before) + " " + std::to_string(after) + " " +
                          std::to_string(ffcc::runtime::current_row());
    ffcc::status::push("player_hp_log", s.c_str());
}

// For game-flag port code (port/p7/seats_link.cpp: no host headers there): touch() by name.
extern "C" void port_players_touch(const char* table) { ffcc::players::touch(table); }

// The seats' observer (seats_link.cpp port_seats_observe, max_players 8): one line per change of a
// seat, "row seat wm obj hp maxhp gil items member" in status list players_seat_log (the first 4,000
// lines; players_seat_log_dropped counts the rest), and the invariants' violations by kind.
extern "C" void port_players_seat_obs(int seat, const int* v, int n) {
    static int lines = 0;
    if (lines >= 4000) {
        ffcc::status::count("players_seat_log_dropped", "lines");
        return;
    }
    ++lines;
    std::string s = std::to_string(ffcc::runtime::current_row()) + " " + std::to_string(seat);
    for (int k = 0; k < n; ++k) s += " " + std::to_string(v[k]);
    ffcc::status::push("players_seat_log", s.c_str());
}
// npc_tests.py --seats: a bound seat's GBA link mode changed (1 = the GBA in a menu: a shop's or a
// smith's list), status list players_ctrl_log "row seat mode"; seats 0-7 alike (the trace has 0-3 only)
extern "C" void port_players_ctrl_obs(int seat, int mode) {
    static int lines = 0;
    if (lines >= 2000) {
        ffcc::status::count("players_ctrl_log_dropped", "lines");
        return;
    }
    ++lines;
    const std::string s = std::to_string(ffcc::runtime::current_row()) + " " + std::to_string(seat) + " " + std::to_string(mode);
    ffcc::status::push("players_ctrl_log", s.c_str());
}
// a CCharaPcs load stage's least free bytes over the run (seats_link.cpp's observer, 5-8 runs), by
// CCharaPcs::LOAD_STAGE_* (0 model, 1 texture, 2 anim, 3 weapon texture, 4 weapon model, 5 family model):
// status players_chara_<name>_min_free (every stage, for 8 distinct characters' fit); 6: MEM1's
// largest gap between stages (players_mem1_gap_min: what a larger stage could still take)
extern "C" void port_players_stage_free(int stage, int unused) {
    static const char* const names[7] = {"players_chara_model_min_free", "players_chara_tex_min_free",
                                         "players_chara_anim_min_free", "players_chara_weptex_min_free",
                                         "players_chara_wepmodel_min_free", "players_chara_famodel_min_free",
                                         "players_mem1_gap_min"};
    static long long least[7] = {-1, -1, -1, -1, -1, -1, -1};
    if (stage < 0 || stage >= 7) return;
    if (least[stage] < 0 || unused < least[stage]) {
        least[stage] = unused;
        ffcc::status::set(names[stage], least[stage]);
    }
}
extern "C" void port_players_seat_violation(const char* kind) {
    ffcc::status::count("players_seat_violations", kind);
}
// FFCC_P7_PROBE=N,FILE (tools/p7/players_sessions.py's route authoring; off when unset): every N rows the
// observer writes "row G map variant chalice_x chalice_z radius bound", "row P seat x z hp maxhp" per bound
// seat and "row M index type hp maxhp x z" per live monster to FILE. Reads only; the game's state unchanged.
namespace {
std::FILE* g_probe_file = nullptr;
long long g_probe_every = -1;
}
extern "C" int port_players_probe_due(void) {
    if (g_probe_every < 0) {
        g_probe_every = 0;
        const char* v = std::getenv("FFCC_P7_PROBE");
        const char* comma = v ? std::strchr(v, ',') : nullptr;
        if (comma && std::atoll(v) > 0) {
            g_probe_file = std::fopen(comma + 1, "w");
            if (g_probe_file) g_probe_every = std::atoll(v);
        }
    }
    return g_probe_every > 0 && ffcc::runtime::current_row() % g_probe_every == 0;
}
extern "C" long long port_players_row(void) { return ffcc::runtime::current_row(); }
// FFCC_P7_BOT=FILE (seats_link.cpp port_seats_bot: the steps and what they do). FILE: "start ROW", then one
// step a line, "KIND [numbers..] [max FRAMES]" (# comments); the step list in status players_bot_steps,
// each step's end "row step kind outcome" (1 done, 0 its frame limit) in list players_bot_log.
namespace {
struct BotStep {
    int kind;
    float a[6];
};
std::vector<BotStep> g_bot;
long long g_bot_start = -1;
bool g_bot_read = false;
void bot_read() {
    if (g_bot_read) return;
    g_bot_read = true;
    const char* path = std::getenv("FFCC_P7_BOT");
    if (!path || !*path) return;
    // io: a bot script of a few lines: small reads are fine (tools/port/lowio_scan.py)
    std::FILE* f = std::fopen(path, "r");
    if (!f) {
        ffcc::status::set("players_bot_error", "cannot open FFCC_P7_BOT");
        return;
    }
    static const char* kinds[] = {"", "go", "untilmap", "drop", "pickup", "fight", "key", "spread", "boss", "wait", "rest", "tactic", "walk", "talk", "press", "mes"};
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        if (char* h = std::strchr(line, '#')) *h = 0;
        std::istringstream in(line);
        std::string w;
        if (!(in >> w)) continue;
        if (w == "start") {
            in >> g_bot_start;
            continue;
        }
        BotStep s{0, {0, 0, 0, 0, 0, 3000}};
        for (int k = 1; k < 16; ++k)
            if (w == kinds[k]) s.kind = k;
        if (!s.kind) {
            ffcc::status::set("players_bot_error", w.c_str());
            continue;
        }
        int n = 0;
        std::string v;
        while (in >> v) {
            if (v == "max") {
                if (in >> v) s.a[5] = static_cast<float>(std::atof(v.c_str()));
            } else if (n < 5) {
                s.a[n++] = static_cast<float>(std::atof(v.c_str()));
            }
        }
        g_bot.push_back(s);
    }
    std::fclose(f);
    ffcc::status::set("players_bot_steps", static_cast<long long>(g_bot.size()));
}
}  // namespace
extern "C" long long port_bot_start(void) {
    bot_read();
    return g_bot.empty() ? -1 : g_bot_start;
}
extern "C" int port_bot_step(int i, int* kind, float* a) {
    bot_read();
    if (i < 0 || i >= static_cast<int>(g_bot.size())) return 0;
    *kind = g_bot[i].kind;
    std::memcpy(a, g_bot[i].a, sizeof g_bot[i].a);
    return 1;
}
extern "C" void port_bot_note(int step, int kind, int outcome) {
    const std::string s = std::to_string(ffcc::runtime::current_row()) + " " + std::to_string(step) + " " +
                          std::to_string(kind) + " " + std::to_string(outcome);
    ffcc::status::push("players_bot_log", s.c_str());
}
// the bot's view every N rows (FFCC_P7_BOT_DIAG=N; 0 or unset: off), for authoring a route: status
// players_bot_diag "row step kind carrier cx cz hp0..hp7 | monster:type:hp:maxhp:dist ..." (seats_link.cpp)
extern "C" int port_bot_diag_period(void) {
    static int s_period = -1;
    if (s_period < 0) {
        const char* v = std::getenv("FFCC_P7_BOT_DIAG");
        s_period = v && *v ? std::atoi(v) : 0;
    }
    return s_period;
}
extern "C" void port_bot_diag(const char* line) { ffcc::status::push("players_bot_diag", line); }
extern "C" void port_players_probe_rec(char kind, const float* v, int n) {
    if (!g_probe_file) return;
    std::fprintf(g_probe_file, "%lld %c", ffcc::runtime::current_row(), kind);
    for (int k = 0; k < n; ++k) std::fprintf(g_probe_file, " %.1f", static_cast<double>(v[k]));
    std::fputc('\n', g_probe_file);
    if (kind == 'G') std::fflush(g_probe_file);
}
// The results screen (game/src/bonus_menu.cpp, TARGET_PC), max_players 8 only: status list
// players_bonus_log, "row row SLOT RANK TOTAL" per player as the screen opens and "row pick SLOT RANK ITEM"
// per player as it hands the picks out (ITEM -1: none).
extern "C" void port_bonus_obs(int what, int slot, int rank, int value) {
    if (ffcc::players::max() <= ffcc::players::kGcSeats) return;
    const std::string s = std::to_string(ffcc::runtime::current_row()) + (what ? " pick " : " row ") +
                          std::to_string(slot) + " " + std::to_string(rank) + " " + std::to_string(value);
    ffcc::status::push("players_bonus_log", s.c_str());
}
// party_circle (seats_link.cpp port_party_circle_scale / port_party_camera_scale): 1 when
// scaled; 2 with FFCC_P7_PLANT=circle_unscaled (the control: the camera scaled, the circle left the game's).
extern "C" int port_party_circle_mode(void) {
    if (ffcc::players::max() <= ffcc::players::kGcSeats || !ffcc::players::g_circle) return 0;
    static const int plant = [] {
        const char* p = std::getenv("FFCC_P7_PLANT");
        const bool armed = p && !std::strcmp(p, "circle_unscaled");
        if (armed) ffcc::status::set("players_plant", "circle_unscaled");
        return armed ? 1 : 0;
    }();
    return 1 + plant;
}
// D5c's observer (seats_link.cpp): per frame with 5-8 players bound, the players outside the camera's view
// and outside the chalice circle (status players_camera / players_circle {"n<N>": frames, "n<N>_outside":
// frames with one outside, "n<N>_players_outside": player-frames}) and the radius in effect
// (players_circle_radius_n<N>: the last, in hundredths).
extern "C" void port_players_camera_frame(int bound, int outside) {
    const std::string n = "n" + std::to_string(bound);
    ffcc::status::count("players_camera", n.c_str());
    if (outside) {
        ffcc::status::count("players_camera", (n + "_outside").c_str());
        ffcc::status::count("players_camera", (n + "_players_outside").c_str(), outside);
    }
}
extern "C" void port_players_circle_frame(int bound, int outside, float radius) {
    const std::string n = "n" + std::to_string(bound);
    ffcc::status::count("players_circle", n.c_str());
    if (outside) {
        ffcc::status::count("players_circle", (n + "_outside").c_str());
        ffcc::status::count("players_circle", (n + "_players_outside").c_str(), outside);
    }
    ffcc::status::set(("players_circle_radius_" + n).c_str(), static_cast<long long>(radius * 100.0f + 0.5f));
}
// nt7b: CCharaPcs::create's texture stage ("CCharaPcs LoadTex", the GameCube's
// 0x130000 = 1,245,184; game/src/p_chara.cpp, TARGET_PC) holds every distinct character's textures: 6 distinct
// characters in Marr's Pass ran it out (stage_alloc_failures, a crash in CChunkFile::Get at the map's load).
// Measured there (status players_chara_tex_min_free): 980,864 bytes used with 4 distinct, + 149,952 per distinct
// character more (5: 1,130,816; 6: 1,280,768): a distinct look costs its cNNN_root.tex less 512,
// so 8 players' worst (the 8 largest files: card8.py --looks worst) used 1,790,016, over nt7b's 1,769,472. Now
// the game's size plus the 4 next-largest looks' after the game's own worst 4 (c401 150,464 and three Yuke
// 148,288, less 512 each: 593,280), rounded up to 64 KiB: FFCC_P7_TEX_EXTRA default 0xA0000, 1,900,544 in all
// (110,528 free with the worst 8 at Marr's Pass; inferred: the game keeps 48,000 there for its own worst 4). Only while
// players 5-8 can join (max_players 8 and a GBA port 5-8, as port/p7/seats_link.cpp's second JoyBus): else
// the game's size.
extern "C" int port_gba_upper_ports(void);   // port/sdk/gba.cpp
// The game declares these with `unsigned long` (p_chara.cpp), which the Linux build's mirror rewrites to `int`
// (tools/linux/inwsl.py long32): the port's side is spelled with 32-bit types so both builds agree (
// tools/port/clong_scan.py)
extern "C" uint32_t port_chara_tex_stage_size(uint32_t gameSize) {
    if (!(port_max_players() > 4 && port_gba_upper_ports())) return gameSize;
    static const uint32_t extra = [] {
        const char* e = std::getenv("FFCC_P7_TEX_EXTRA");
        return e && *e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 0)) : 0xA0000u;
    }();
    ffcc::status::set("players_chara_tex_stage", static_cast<long long>(gameSize + extra));
    return gameSize + extra;
}
// the model stage ("CCharaPcs LoadModel", the GameCube's 0x177000 = 1,536,000) ran out at
// Marr's Pass's load with 8 distinct looks (a request of 5,120 at chara.cpp:2001, the town's merge file after the
// players' models), where the 6 distinct of nt7b's run fit. Measured (a stage of +1 MiB): 1,235,584 used with 4
// distinct, 1,619,520 with the worst textures' 8, 1,593,984 with one of every tribe and gender: about 909 KB of
// the town's plus 1.065 x each look's cNNN_root.chm (x64's larger model structures). Larger by
// FFCC_P7_MODEL_EXTRA bytes, default the 4 next-largest models' after the worst 4 (c500, c601, c603, c401: 332,416
// file bytes x 1.065), rounded up to 64 KiB: 0x60000, 1,929,216 in all; under the same condition as the texture
// stage's; status players_chara_model_stage.
extern "C" uint32_t port_chara_model_stage_size(uint32_t gameSize) {
    if (!(port_max_players() > 4 && port_gba_upper_ports())) return gameSize;
    static const uint32_t extra = [] {
        const char* e = std::getenv("FFCC_P7_MODEL_EXTRA");
        return e && *e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 0)) : 0x60000u;
    }();
    ffcc::status::set("players_chara_model_stage", static_cast<long long>(gameSize + extra));
    return gameSize + extra;
}
// FFCC_P7_PLANT=smith_chan (the control, game/src/gbaque.cpp GbaQueue::SetSmithData): a craft is made on
// the character of the queue's channel (the GameCube's own indexing: player 5's craft on player 1's character),
// as before nt7b's fix.
extern "C" int port_players_plant_smith(void) {
    static const int on = [] {
        const char* p = std::getenv("FFCC_P7_PLANT");
        const bool armed = p && !std::strcmp(p, "smith_chan");
        if (armed) ffcc::status::set("players_plant", "smith_chan");
        return armed ? 1 : 0;
    }();
    return on;
}
// FFCC_P7_PLANT=alias_p5 (the control, seats_vm.cpp port_wm_backup_seat): seat 4's wmBackupParams
// word is seat 0's.
extern "C" int port_players_plant_alias(void) {
    static const int on = [] {
        const char* p = std::getenv("FFCC_P7_PLANT");
        const bool armed = p && !std::strcmp(p, "alias_p5");
        if (armed) ffcc::status::set("players_plant", "alias_p5");
        return armed ? 1 : 0;
    }();
    return on;
}
