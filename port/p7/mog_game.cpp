// port/p7/mog_game.cpp: Mog in multiplayer, the game side (port/p7/mog_game.h). Compiled with the game's
// flags and headers (tools/port/build.py GAME_FLAG_PORT) and linked only into ffcc.exe (SKELETON_SKIP).
// Its statics (the leader, the observer's state) are simulated state, restored with the snapshot as
// every port/ object's statics are (owner port_main).
#include "ffcc/chara.h"
#include "ffcc/cflat_runtime2.h"
#include "ffcc/combi.h"
#include "ffcc/game.h"
#include "ffcc/gobjwork.h"
#include "ffcc/itemobj.h"
#include "ffcc/monobj.h"
#include "ffcc/p_camera.h"
#include "ffcc/pad.h"
#include "ffcc/partyobj.h"

#include <dolphin/mtx.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../p6/net.h"
#include "mog.h"
#include "mog_game.h"

// the status, through mog.cpp (the game's flags see no host headers)
#define port_status_set_int port_mog_status_set
#define port_status_count port_mog_status_count
#define port_status_push port_mog_status_push
extern "C" long long port_players_row(void);   // port/p7/players.cpp: the game frame's trace row
#define port_trace_row port_players_row
extern "C" int port_link_seats_exist(void);   // port/p7/seats_link.cpp: seats 4-7 linked (max_players 8)
extern "C" int port_link_seats_exist(void);   // port/p7/seats_link.cpp: seats 4-7 linked (max_players 8)

namespace {
int g_leader = 0;   // the seat Mog follows (0: player 1)

inline bool multi_mog_seat_object(CGObject* obj, int seat)
{
    return seat >= 0 && Game.m_gameWork.IsBattleStage() && obj->IsKindOf(0x6D) &&
           reinterpret_cast<CCaravanWork*>(obj->m_scriptHandle)->m_joybusCaravanId == seat;
}

// The seats a player or Mog may hold: 8 while seats 4-7 are linked (max_players 8), else the
// GameCube's 4 (the side tables untouched).
inline int mog_seats()
{
    return port_link_seats_exist() ? 8 : 4;
}
}  // namespace

extern "C" int port_mog_seat(void)
{
    if (!port_mog_option() || Game.m_gameWork.m_menuStageMode != 0) {
        return -1;
    }
    const int seats = mog_seats();
    int players = 0;
    for (int i = 0; i < seats; i++) {
        const int wm = PortWmBackup(i);
        if (wm >= 0 && wm < 8) {
            players++;
        }
    }
    if (port_mog_plant("seat1")) {
        return 1;   // MG0's control: the predicate names seat 1 (player 2) in multiplayer
    }
    if (players >= 1 && players <= 3) {
        return players;   // the GameCube's own seats (variant a)
    }
    // 4 players + Mog (variant b, mg6 2026-12-04): seat 4, the side tables, while seats 4-7
    // are linked (max_players 8: the second JoyBus is made for Mog's seat with no GBA port 5-8, seats_link.cpp)
    return players == 4 && seats > 4 ? 4 : -1;
}

extern "C" int port_mog_script_seat(void) { return port_mog_seat(); }

// ------------------------------------------------------------------------------- his fur at a moogle house
// Single player paints Mog at a moogle house (mog_0): the script's paint mode
// (sysControl 14: CFlat flag bit 1, CChara::ChangeMogMode) puts the talking player's party object in command
// mode 8 (the ring picks the tool with L / R, B is "done") and CChara::CModel::MogFurFrame paints his fur
// texture at a cursor from pad 0: the stick moves it, A paints, the D-pad turns him. With the script mod
// (tools/p7/mog_s2.py `comog`) a multiplayer moogle house has him too; the painting then reads the painter's
// pad, and a GBA has no stick, so its D-pad moves the cursor and, pushed past the picture's edge, turns him
// (its SELECT opens the GBA's own menu, measured: no modifier is free).
namespace {
int fur_painter_seat()
{
    if (!port_mog_option() || Game.m_gameWork.m_menuStageMode != 0 || !CFlat.m_gameFlagBits.m_flagBit1) {
        return -1;   // the original: pad 0 (single player, or the option off)
    }
    for (int i = 0; i < mog_seats(); ++i) {
        CGPartyObj* p = PortPartyObj(i);
        if (p != 0 && (p->m_partyData.commandMode & 8) != 0) {
            return i;
        }
    }
    return -1;
}
}  // namespace

// game/src/chara_fur.cpp: an online game keeps Mog's texels as 1.0-1.2 have them, for the state they compare
extern "C" int port_fur_as_before(void) { return ffcc::net::active() ? 1 : 0; }

extern "C" int port_mog_fur_port(void)
{
    const int seat = fur_painter_seat();
    if (seat < 0) {
        return 0;
    }
    const int port = PortPartyObj(seat)->m_animStateMisc;
    return port >= 0 && port < mog_seats() ? port : 0;
}

// MogFurFrame's frame as the observer sees it (reads only; status mog_paint_turn {left, right, pose} frames and
// mog_paint_mes {message: times}: his comments, the system messages 8 + id)
extern "C" void port_mog_fur_seen(int rotateButtons, int state, int message)
{
    if (!port_mog_observing()) {
        return;
    }
    if (state == 0 && (rotateButtons & 1) != 0) {
        port_status_count("mog_paint_turn", "left", 1);
    } else if (state == 0 && (rotateButtons & 2) != 0) {
        port_status_count("mog_paint_turn", "right", 1);
    }
    if (state == 1) {
        port_status_count("mog_paint_turn", "pose", 1);
    }
    if (message >= 0) {
        char b[8];
        snprintf(b, sizeof b, "%d", message);
        port_status_count("mog_paint_mes", b, 1);
    }
}

// Every multiplayer player's pad is a GBA's key word (the console's rule; the port's seats and netplay rows carry
// GBA keys, the host pads drive them): no stick, so the D-pad moves the cursor whenever a player paints.
extern "C" int port_mog_fur_dpad(void) { return fur_painter_seat() >= 0 ? 1 : 0; }

extern "C" int port_mog_counted(void)
{
    const int seat = port_mog_seat();
    return seat >= 0 && PortWmBackup(seat) >= 0 ? 1 : 0;
}

extern "C" int port_mog_script_counted(void)
{
    // MG2's control (FFCC_MOG_PLANT=count): the scripts count Mog as a player (their monster set by party
    // size, gil, puzzle variants). Measured first on GetNumPlayer too: the radar deal (GbaQueue::SetRadarType)
    // then waits for a third radar kind that no GBA seat takes, a hang at the dungeon's first frame (row
    // 3,517, exit 4) - why GetNumPlayer must leave him out
    return port_mog_plant("count") ? 0 : port_mog_counted();
}

extern "C" int port_mog_leader_seat(void)
{
    const int seat = port_mog_seat();
    if (seat < 0) {
        return 0;
    }
    if (g_leader > 0 && g_leader < mog_seats() && g_leader != seat && PortPartyObj(g_leader) != 0) {
        return g_leader;
    }
    return 0;
}

bool PortIsMog(CGObject* obj)
{
    if (Game.m_gameWork.m_menuStageMode != 0) {
        return Game.m_gameWork.IsBattleStage() && obj->IsKindOf(0x6D) &&
               reinterpret_cast<CCaravanWork*>(obj->m_scriptHandle)->m_joybusCaravanId != 0;
    }
    return multi_mog_seat_object(obj, port_mog_seat());
}

bool PortIsMogMulti(CGObject* obj)
{
    return Game.m_gameWork.m_menuStageMode == 0 && multi_mog_seat_object(obj, port_mog_seat());
}

bool PortIsMogForMonsters(CGObject* obj)
{
    return PortIsMog(obj);
}

bool PortMogSeatIs(int seat)
{
    return seat >= 0 && seat == port_mog_seat();
}

CGPartyObj* PortMogLeader()
{
    return PortPartyObj(port_mog_leader_seat());
}

bool PortMogCountsHit(CGPartyObj* member)
{
    if (Game.m_gameWork.m_menuStageMode != 0) {
        return true;   // the original: every party member's hit (in single player only player 1 fights)
    }
    const int seat = port_mog_seat();
    if (seat < 0 || PortIsMogMulti(member)) {
        return false;   // multiplayer without Mog: the original's (no counters); Mog's own hits never count
    }
    return port_mog_counters_all() || member == PortMogLeader();
}

namespace {
constexpr int kSteps = 256;          // the player's last steps, kStep units apart
constexpr float kStep = 8.0f;
constexpr float kReach = 20.0f;      // Mog has reached a step (a catwalk is about 35 wide)
constexpr float kReachY = 20.0f;     // not on the floor above or below it
constexpr float kJoin = 45.0f;       // less than a catwalk's gap
constexpr float kJump = 60.0f;       // placed elsewhere, not walked
constexpr float kFar = 90.0f;        // the original's own "Wait for me, kupo!" (ghostPartyMog)
constexpr int kNoWay = 30;           // frames he pushes without getting further along the player's way
Vec g_steps[kSteps];
long long g_step_n = 0;      // steps made so far; step i is g_steps[i % kSteps]
long long g_step_at = -1;    // the newest step Mog has reached (-1: none)
bool g_step_follow = false;
int g_step_wait = 0;         // frames he has pushed and reached no newer step
int g_step_rest = 0;         // frames left to the original's own rule, after the steps didn't help
long long g_step_row = -1;
Vec g_step_mog;

void steps_clear()
{
    g_step_n = 0;
    g_step_at = -1;
    g_step_follow = false;
    g_step_wait = 0;
    g_step_rest = 0;
}

float flat(const Vec& a, const Vec& b)
{
    const float x = a.x - b.x, z = a.z - b.z;
    return sqrtf(x * x + z * z);
}
}  // namespace

void PortMogPath(CGPartyObj* mog, Vec* dir, float* dist)
{
    if (!port_mog_path_option() || Game.m_gameWork.m_menuStageMode == 0 || ffcc::net::active()) {
        return;
    }
    const Vec me = mog->m_worldPosition;
    const Vec to = PortMogLeader()->m_worldPosition;
    const long long row = port_trace_row();
    if (row > g_step_row + 30 || row < g_step_row || flat(me, g_step_mog) > kJump ||
        (g_step_n > 0 && flat(to, g_steps[(g_step_n - 1) % kSteps]) > kJump)) {
        steps_clear();
    }
    g_step_row = row;
    g_step_mog = me;
    if (g_step_n == 0 || flat(to, g_steps[(g_step_n - 1) % kSteps]) >= kStep) {
        g_steps[g_step_n++ % kSteps] = to;
    }
    const long long oldest = g_step_n > kSteps ? g_step_n - kSteps : 0;
    if (g_step_at < oldest) {
        g_step_at = -1;
    }
    const long long before = g_step_at;
    for (long long i = g_step_n - 1; i > g_step_at && i >= oldest; --i) {
        const Vec& s = g_steps[i % kSteps];
        if (flat(me, s) < kReach && fabsf(me.y - s.y) < kReachY) {
            g_step_at = i;
            break;
        }
    }
    const bool pushing = CGPartyObj::m_ghostWork.carrySpeed > 0.5f;
    g_step_wait = pushing && g_step_at == before ? g_step_wait + 1 : 0;
    if (g_step_rest > 0) {
        --g_step_rest;
    }
    if (g_step_at < 0 || g_step_at >= g_step_n - 2) {
        g_step_follow = false;   // never on the player's way, or caught up: the original's own rule
        return;
    }
    if (g_step_follow && g_step_wait >= 2 * kNoWay) {
        g_step_follow = false;   // the steps don't lead him on either (a door that shut behind the player)
        g_step_rest = 4 * kNoWay;
        g_step_wait = 0;
        port_status_count("mog_path", "gave_up", 1);
    }
    if (!g_step_follow) {
        if (g_step_rest > 0 || flat(me, to) < kFar ||
            (CGPartyObj::m_ghostWork.activeTrailCount != 0 && g_step_wait < kNoWay)) {
            return;
        }
        g_step_follow = true;
        g_step_wait = 0;
        port_status_count("mog_path", "followed", 1);
        float best = kJoin;   // he joins the way where it is nearest, not where he left it
        for (long long i = g_step_at + 1; i < g_step_n - 2; ++i) {
            const Vec& s = g_steps[i % kSteps];
            if (flat(me, s) < best && fabsf(me.y - s.y) < kReachY) {
                best = flat(me, s);
                g_step_at = i;
            }
        }
    }
    const Vec& next = g_steps[(g_step_at + 1) % kSteps];
    dir->x = next.x - me.x;
    dir->y = 0.0f;
    dir->z = next.z - me.z;
    *dist = flat(me, next) + kStep * static_cast<float>(g_step_n - 2 - g_step_at);
}

namespace {
long long g_cmd_log_n = 0;
void cmd_log(int seat, const char* what)
{
    if (g_cmd_log_n++ >= 400) {
        return;
    }
    char b[64];
    snprintf(b, sizeof b, "%lld %d %s", port_trace_row(), seat, what);
    port_status_push("mog_cmd_log", b);
}
}  // namespace

void PortMogCommand(CGPartyObj* player)
{
    const int mogSeat = port_mog_seat();
    if (mogSeat < 0 || PortIsMogMulti(player)) {
        return;
    }
    const int seat = reinterpret_cast<CCaravanWork*>(player->m_scriptHandle)->m_joybusCaravanId;
    CGPartyObj* mog = PortPartyObj(mogSeat);
    if (mog == 0 || mog->m_scriptHandle == 0) {
        return;
    }
    if (mog->m_lastStateId != 0) {
        return;   // the original's: Mog busy (casting, carrying, putting down); the tap waits a frame
    }
    if (port_mog_take_tap(seat)) {
        CGObject* chalice = Game.m_chaliceObject;
        if (player->m_partyData.carryObject != chalice || port_mog_plant("accept_carrier")) {
            // the original's tap: "take it" when Mog carries nothing, "give it" when he does
            CGPartyObj::m_ghostWork.flagBits.flag80 = (mog->m_partyData.carryObject != 0);
            g_leader = seat;
            port_status_count("mog_cmd", CGPartyObj::m_ghostWork.flagBits.flag80 ? "give" : "take", 1);
            cmd_log(seat, CGPartyObj::m_ghostWork.flagBits.flag80 ? "give" : "take");
        } else {
            port_status_count("mog_cmd", "refused_carrier", 1);
            cmd_log(seat, "refused_carrier");
        }
    }
    if (port_mog_hurry(seat)) {
        if (CGPartyObj::m_ghostWork.moodTimer == 0) {
            CGPartyObj::m_ghostWork.moodTimer = 2;
        }
        if (g_leader != seat) {
            g_leader = seat;
            cmd_log(seat, "hurry");
        }
    }
}

// ------------------------------------------------------------------------------------------------ observer
namespace {
struct Obs {
    long long frames;          // battle-stage frames with Mog's party object bound
    long long ghost;           // ... on which Mog's AI ran (his m_ghostWork state changed or held)
    long long hp_changed;      // frames Mog's HP differs from its value at his first frame on the map
    long long targeted;        // frames a live monster's target is Mog's seat
    long long dist_over;       // frames Mog is more than 300 units from his leader (outside the grace)
    float dist_max;            // the largest such distance (outside the grace)
    int hp0;
    int map;
    int last_leader;
    int grace;                 // frames left of the grace after a map or leader change
    int carrier;               // -2 nobody, -1 a non-party object, seat
    int state;                 // Mog's m_lastStateId
    long long casts;           // Mog's entries into state 2 (a spell)
    int mon_seen[64];
    int seen_map[64];
    int logged;
};
Obs g_obs = {0, 0, 0, 0, 0, 0.0f, -1, -1, -1, 0, -2, -1, 0, {0}, {0}, 0};
long long g_first_row = -1, g_last_row = -1;   // the first and last frame with Mog bound
constexpr int kGrace = 120;   // MG3's K: frames after a map or leader change (the trail's reset)

void push_line(const char* key, const char* fmt, long long a, long long b, long long c, long long d)
{
    if (g_obs.logged++ >= 2000) {
        return;
    }
    char line[96];
    snprintf(line, sizeof line, fmt, a, b, c, d);
    port_status_push(key, line);
}
}  // namespace

static void mog_flush(void);

namespace {
// His fur: the paint mode's starts and ends (mog_paint_log "row on|off seat pad"), the frames A
// painted with each tool (mog_paint_tool {0 red, 1 blue, 2 green, 3 wash, 4 trim: frames}) and the fur's state
// whenever it changes outside the paint mode and at each start and end of it (mog_fur_state "row tag r g b
// alpha level0 level1 level2 radar": the scores CalcMogScore makes from the texture, his spell thresholds and
// the radar kind single player takes from them; tag 0 a change, 1 a paint start, 2 a paint end). Reads only.
void fur_state(long long row, int tag)
{
    static int s_n;
    if (s_n++ >= 400) {
        return;
    }
    const CChara::MogFurState& f = Chara.m_sharedState.m_mogFur;
    char b[128];
    snprintf(b, sizeof b, "%lld %d %d %d %d %d %d %d %d %d", row, tag, f.m_score[0], f.m_score[1], f.m_score[2],
             f.m_alphaScore, f.m_radarLevel[0], f.m_radarLevel[1], f.m_radarLevel[2],
             static_cast<int>(Game.m_gameWork.m_mogScoreRadarType));
    port_status_push("mog_fur_state", b);
}

void observe_fur(long long row)
{
    static int s_mode = -1;
    static int s_key[5] = {-1, -1, -1, -1, -1};
    const int mode = CFlat.m_gameFlagBits.m_flagBit1 != 0;
    const CChara::MogFurState& f = Chara.m_sharedState.m_mogFur;
    const int key[5] = {f.m_score[0], f.m_score[1], f.m_score[2], f.m_alphaScore, f.m_radarLevel[0]};
    int seat = -1;
    for (int i = 0; i < mog_seats() && mode; ++i) {
        CGPartyObj* p = PortPartyObj(i);
        if (p != 0 && (p->m_partyData.commandMode & 8) != 0) {
            seat = i;
            break;
        }
    }
    if (mode != s_mode) {
        if (s_mode >= 0 || mode) {
            char b[96];
            snprintf(b, sizeof b, "%lld %s %d %d", row, mode ? "on" : "off", seat, port_mog_fur_port());
            port_status_push("mog_paint_log", b);
            fur_state(row, mode ? 1 : 2);
        }
        s_mode = mode;
    } else if (!mode && memcmp(key, s_key, sizeof key) != 0 &&
               (Game.m_gameWork.IsMogStage() || Game.m_gameWork.IsBattleStage())) {
        fur_state(row, 0);
    }
    memcpy(s_key, key, sizeof key);
    if (Game.m_gameWork.IsMogStage() && (row & 31) == 0) {
        // the camera's target (x, z: a talk with him and the paint mode look at him; the field camera the party)
        // and the players shown (bit i: seat i's display flags have update and draw, bits 1 and 2: the script's
        // setUpdate; the paint mode hides the players in front of him)
        static int s_cam;
        if (s_cam++ < 300) {
            int vis = 0;
            for (int i = 0; i < mog_seats(); ++i) {
                CGPartyObj* p = PortPartyObj(i);
                if (p != 0 && (p->m_displayFlags & 3) == 3) {
                    vis |= 1 << i;
                }
            }
            char b[64];
            snprintf(b, sizeof b, "%lld %d %d %d", row, static_cast<int>(CameraPcs.m_target.x * 10.0f),
                     static_cast<int>(CameraPcs.m_target.z * 10.0f), vis);
            port_status_push("mog_cam_log", b);
        }
    }
    if (mode && seat >= 0 && (Pad.GetButton(port_mog_fur_port()) & 0x100) != 0) {
        char t[4];
        snprintf(t, sizeof t, "%d", f.m_commandIndex);
        port_status_count("mog_paint_tool", t, 1);
    }
}
}  // namespace

void PortMogCombi(int command, int count, CGPartyObj** casters)
{
    static long long s_n;
    if (!port_mog_observing() || s_n >= 400) {
        return;
    }
    const int seat = port_mog_seat();
    long long seats = 0, mog = 0;
    for (int i = 0; i < count; ++i) {
        CGPartyObj* p = casters[i];
        if (p == 0 || p->m_scriptHandle == 0) {
            continue;
        }
        const int s = reinterpret_cast<CCaravanWork*>(p->m_scriptHandle)->m_joybusCaravanId;
        seats |= 1LL << (s & 15);
        if (seat >= 0 && s == seat) {
            mog = 1;
        }
    }
    s_n++;
    char line[96];
    snprintf(line, sizeof line, "%lld %d %lld %lld", port_trace_row(), command, seats, mog);
    port_status_push("mog_combi_log", line);
    if (mog) {
        port_status_count("mog_combi", "with_mog", 1);
    }
}

extern "C" void port_mog_observe(void)
{
    if (!port_mog_observing()) {
        return;
    }
    static bool s_flush;
    if (!s_flush) {
        s_flush = true;
        port_mog_set_flush(mog_flush);
    }
    const long long row = port_trace_row();
    const int seat = port_mog_seat();
    CGPartyObj* mog = seat >= 0 ? PortPartyObj(seat) : 0;
    const int map = static_cast<int>(Game.m_currentMapId) * 100 + static_cast<int>(Game.m_currentMapVariantId);
    if (map != g_obs.map) {
        g_obs.map = map;
        g_obs.hp0 = -1;
        g_obs.grace = kGrace;
        memset(g_obs.mon_seen, 0, sizeof g_obs.mon_seen);
        push_line("mog_map_log", "%lld %lld %lld %lld", row, map, seat, Game.m_gameWork.GetNumPlayer());
    }
    // each monster's max HP once per map (MG2: the players' value; an off run's reference too)
    for (int i = 0; i < 64; ++i) {
        CMonWork& m = Game.m_monWorkArr[i];
        if (m.m_maxHp == 0 || g_obs.mon_seen[i]) {
            continue;
        }
        g_obs.mon_seen[i] = 1;
        push_line("mog_monster_log", "%lld %lld %lld %lld", row, i, m.m_baseDataIndex, m.m_maxHp);
    }
    observe_fur(row);
    if (mog == 0 || mog->m_scriptHandle == 0 || !Game.m_gameWork.IsBattleStage()) {
        return;
    }
    CCaravanWork* w = reinterpret_cast<CCaravanWork*>(mog->m_scriptHandle);
    g_obs.frames++;
    if (w == &Game.m_caravanWorkArr[8]) {
        port_status_count("mog_work", "8", 1);
    }
    if (g_obs.hp0 < 0) {
        g_obs.hp0 = w->m_hp;
        push_line("mog_bound_log", "%lld %lld %lld %lld", row, seat, w->m_hp, w->m_maxHp);
        // his spell thresholds (the save's fur, InitMogFurTex): a counter at its level makes a spell ready
        push_line("mog_fur_log", "%lld %lld %lld %lld", row, Chara.m_sharedState.m_mogFur.m_radarLevel[0],
                  Chara.m_sharedState.m_mogFur.m_radarLevel[1], Chara.m_sharedState.m_mogFur.m_radarLevel[2]);
    } else if (w->m_hp != g_obs.hp0) {
        g_obs.hp_changed++;
    }
    // the monsters: none targets Mog; each one's max HP once per map (MG2: the 2-player value)
    for (int i = 0; i < 64; ++i) {
        CMonWork& m = Game.m_monWorkArr[i];
        if (m.m_maxHp == 0 || m.m_hp == 0 || !m.m_ownerObj) {
            continue;
        }
        CGMonObj* o = reinterpret_cast<CGMonObj*>(m.m_ownerObj);
        if (o->m_targetPartyIndex == seat) {
            g_obs.targeted++;
            break;
        }
    }
    // the leader and the distance (MG3)
    const int leader = port_mog_leader_seat();
    if (leader != g_obs.last_leader) {
        g_obs.last_leader = leader;
        g_obs.grace = kGrace;
        push_line("mog_leader_log", "%lld %lld %lld %lld", row, leader, seat, 0);
    }
    CGPartyObj* lead = PortPartyObj(leader);
    if (lead != 0) {
        const float dx = mog->m_worldPosition.x - lead->m_worldPosition.x;
        const float dz = mog->m_worldPosition.z - lead->m_worldPosition.z;
        const float d = sqrtf(dx * dx + dz * dz);
        if (g_obs.grace > 0) {
            g_obs.grace--;
        } else {
            if (d > g_obs.dist_max) {
                g_obs.dist_max = d;
            }
            if (d > 300.0f) {
                g_obs.dist_over++;
            }
        }
        if ((row & 63) == 0) {
            // the last field: Mog's state x 1000 + user control x 100 + his AI's move bit x 10 + the prg bit
            push_line("mog_dist_log", "%lld %lld %lld %lld", row, leader, static_cast<long long>(d * 10.0f),
                      mog->m_lastStateId * 1000 + (mog->m_weaponNodeFlagAll.m_bits1.m_shield != 0) * 100 +
                          (mog->m_unk63CBits.m_bit80 != 0) * 10 + (mog->m_weaponNodeFlagBits.m_prg != 0));
        }
    }
    // the chalice's carrier (MG4)
    int carrier = -2;
    CGObject* chalice = Game.m_chaliceObject;
    if (chalice != 0) {
        for (int i = 0; i < mog_seats(); ++i) {
            CGPartyObj* p = PortPartyObj(i);
            if (p != 0 && p->m_partyData.carryObject == chalice) {
                carrier = i;
            }
        }
    }
    if (carrier != g_obs.carrier) {
        g_obs.carrier = carrier;
        push_line("mog_carry_log", "%lld %lld %lld %lld", row, carrier, seat, CGPartyObj::m_ghostWork.flagBits.flag80);
    }
    // his spells (MG: casts) and his AI's state
    if (mog->m_lastStateId != g_obs.state) {
        if (mog->m_lastStateId == 2) {
            g_obs.casts++;
            push_line("mog_cast_log", "%lld %lld %lld %lld", row, CGPartyObj::m_ghostWork.slotSel,
                      CGPartyObj::m_ghostWork.counters[0], leader);
        }
        g_obs.state = mog->m_lastStateId;
    }
    // the fusion's timeline (MG8): for Mog (0) and his leader (1) the rows their ring is ready (comboState
    // rises: event 1), they release (comboFrame 1: event 2) and their ring is near a partner's (the partner
    // flag rises: event 3); the last field the state (2 a spell, 6 a focus attack)
    {
        static int s_prev[2][3];
        CGPartyObj* who[2] = {mog, lead};
        for (int k = 0; k < 2; ++k) {
            CGPartyObj* p = who[k];
            if (p == 0) {
                continue;
            }
            const int cur[3] = {p->m_comboState != 0, p->m_comboFrame == 1, p->m_partyData.flags.flag40 != 0};
            for (int e = 0; e < 3; ++e) {
                if (cur[e] && !s_prev[k][e] && (p->m_lastStateId == 2 || p->m_lastStateId == 6)) {
                    push_line("mog_spell_log", "%lld %lld %lld %lld", row, k, e + 1, p->m_lastStateId);
                }
                s_prev[k][e] = cur[e];
            }
        }
    }
    if (g_first_row < 0) {
        // the fused spells with a focus attack (the combo table's sets ending in item 0x1F8): "command item
        // min max ..." per set, once (MG8's timing: how long after Mog's release the leader's may come)
        for (unsigned int c = 0; c < Game.m_combiCount; ++c) {
            CCombi2& cb = Game.m_combiTable[c];
            const int n = cb.GetNumSet();
            if (n < 2 || cb.m_sets[n - 1].m_item != 0x1F8) {
                continue;
            }
            char b[160];
            int o = snprintf(b, sizeof b, "%d", static_cast<int>(cb.m_command));
            for (int s = 0; s < n && o < 140; ++s) {
                o += snprintf(b + o, sizeof b - o, " %d %d %d", cb.m_sets[s].m_item, cb.m_sets[s].m_minFrames,
                              cb.m_sets[s].m_maxFrames);
            }
            port_status_push("mog_combi_focus", b);
        }
    }
    if (g_first_row < 0) {
        g_first_row = row;
    }
    g_last_row = row;
}

// At exit (mog.cpp's finish, through port_mog_set_flush): the totals.
static void mog_flush(void)
{
    port_status_set_int("mog_frames", g_obs.frames);
    port_status_set_int("mog_first_row", g_first_row);
    port_status_set_int("mog_last_row", g_last_row);
    port_status_set_int("mog_hp_changed", g_obs.hp_changed);
    port_status_set_int("mog_targeted_frames", g_obs.targeted);
    port_status_set_int("mog_dist_over", g_obs.dist_over);
    port_status_set_int("mog_dist_max10", static_cast<long long>(g_obs.dist_max * 10.0f));
    port_status_set_int("mog_casts", g_obs.casts);
    port_status_set_int("mog_counters", CGPartyObj::m_ghostWork.counters[0]);
    port_status_set_int("mog_seat_at_exit", port_mog_seat());
}
