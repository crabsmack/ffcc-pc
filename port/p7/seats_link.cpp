// port/p7/seats_link.cpp: players 5-8's link (
// port/p7/players.h). Compiled with the game's flags and headers (tools/port/build.py
// GAME_FLAG_PORT) and linked only into ffcc.exe (SKELETON_SKIP).
//
// JoyBus (joybus.h) and GbaQueue (gbaque.h) are whole per-channel machines for channels 0-3: the
// link's 4 threads, stacks, buffers and queues inside one object each. Players 5-8 get a second
// instance of each, whose channels 0-3 are the SDK's channels 4-7 (seat = channel + 4). They exist
// only with max_players 8 and a GBA port 5-8 configured (FFCC_GBA_PORTS), so max_players 8 with 4
// players runs exactly as 4. They sit in this image's static data (below 4 GB, as MEM1: the
// game keeps pointers in 32-bit words), built in place the way the game builds its own globals
// (port_joybus_build in joybus.cpp: the constructor's body; GbaQueue::Init), and the second JoyBus
// borrows the first's boot image instead of a second LoadBin (no allocation in CGbaPcs's stage).
//
// The SDK's GBA calls and SIProbe come from the link threads with the instance's channel 0-3;
// port/sdk/gba.cpp maps them to 4-7 when the calling thread is one of the second instance's
// (port_link_chan_base).
#include "ffcc/game.h"
#include "ffcc/gbaque.h"
#include "ffcc/joybus.h"
#include "ffcc/mesmenu.h"
#include "ffcc/p_menu.h"
#include "ffcc/p_chara.h"
#include "ffcc/linkage.h"
#include "ffcc/p_camera.h"
#include "ffcc/pad.h"
#include "ffcc/partyobj.h"
#include "ffcc/cflat_runtime2.h"
#include "ffcc/ringmenu.h"

#include <dolphin/mtx.h>
#include <math.h>
#include <string.h>

extern "C" int port_max_players(void);
extern "C" int port_gba_upper_ports(void);   // port/sdk/gba.cpp: a GBA port 5-8 configured (max_players 8)
extern "C" int port_mog_option(void);        // port/p7/mog.cpp: mog_multiplayer on (4 players + Mog: seat 4)
extern "C" int port_mog_seat(void);          // port/p7/mog_game.cpp: the Mog seat, -1 without one
extern "C" JoyBus* port_joybus_build(void* raw);   // joybus.cpp (TARGET_PC): the constructor's body
extern "C" void port_gba_set_link_chan_base(int (*fn)(void));   // port/sdk/gba.cpp
extern "C" int port_link_chan_base(void);
extern "C" void port_players_touch(const char* table);   // port/p7/players.cpp
extern "C" int port_players_probe_due(void);              // players.cpp: FFCC_P7_PROBE
extern "C" void port_players_probe_rec(char kind, const float* v, int n);

namespace {

// 8-byte aligned raw storage (no host <new> under the game's flags: MSL comes first)
double g_jb_raw[(sizeof(JoyBus) + 7) / 8];
double g_gq_raw[(sizeof(GbaQueue) + 7) / 8];
JoyBus* g_jb2;
GbaQueue* g_gq2;
// players 5-8's battle rings and pad inputs (port_ring_menu_seat, port_pad_input_at below)
struct SideRing : CRingMenu {
    static void* operator new(decltype(sizeof(0)), void* p) { return p; }
};
double g_ring_raw[4][(sizeof(SideRing) + 7) / 8];
CRingMenu* g_rings[4];
CPad::PadInput g_pad_side[4];
// players 5-8's corner blocks and personal message windows: battle message menus 12-15
// (port_mes_menu_seat below)
struct SideMes : CMesMenu {
    static void* operator new(decltype(sizeof(0)), void* p) { return p; }
};
double g_mes_raw[4][(sizeof(SideMes) + 7) / 8];
CMesMenu* g_mes[4];

// Seats 4-7 are linked at max_players 8 with a GBA port 5-8 configured, or with mog_multiplayer on (4
// players + Mog puts Mog in seat 4, a seat with no GBA; its channel, SDK
// channel 4, answers no device and its link thread idles as on any port without a GBA)
bool seats_wanted()
{
    return port_max_players() > 4 && (port_gba_upper_ports() || port_mog_option());
}

}  // namespace

extern "C" {

// CGbaPcs::create's stage: the second JoyBus's CreateInit allocates its two files (12,480 + 20,480
// bytes, the first's measured sizes) and 4 letter buffers of 10,240 there; 96 KB with the heap's
// block headers to spare. 0 unless the second will be made (the stage stays the game's).
unsigned int port_link_seats_stage_extra(void)
{
    return seats_wanted() ? 0x18000 : 0;
}

// CGbaPcs::create (p_gba.cpp, TARGET_PC), after the first JoyBus's ThreadInit.
void port_link_seats_create(void)
{
    if (g_jb2 || !seats_wanted()) {
        return;
    }
    memset(g_pad_side, 0, sizeof g_pad_side);   // a new session's players 5-8 start released
    for (int i = 0; i < 4; ++i) {
        if (g_rings[i]) {
            g_rings[i]->Create();   // the game's rings are made anew per battle menu too
        }
        if (g_mes[i]) {
            g_mes[i]->Create();     // and the message menus
        }
    }
    memset(g_gq_raw, 0, sizeof g_gq_raw);
    g_gq2 = reinterpret_cast<GbaQueue*>(g_gq_raw);
    g_gq2->Init();
    memset(g_jb_raw, 0, sizeof g_jb_raw);
    g_jb2 = port_joybus_build(g_jb_raw);
    g_jb2->m_gbaBootImage = Joybus.m_gbaBootImage;   // CreateInit allocates the rest (letters, files)
    g_jb2->CreateInit();
    g_jb2->m_gbaBootImageSize = Joybus.m_gbaBootImageSize;
    g_jb2->m_binLoaded = Joybus.m_binLoaded;
    g_jb2->m_diskId = Joybus.m_diskId;
    port_gba_set_link_chan_base(&port_link_chan_base);
    g_jb2->ThreadInit();
    port_players_touch("second_joybus");   // status players_side_touch
}

int port_link_seats_exist(void) { return g_jb2 != 0; }
// The S2 scripts' seat count (cflat_r2system.cpp's system value -0x20010): 8 while players 5-8 can
// exist (the second JoyBus is made only at max_players 8 with a GBA port 5-8), else 4.
int port_cflat_seat_count(void)
{
    if (g_jb2 == 0) {
        return 4;
    }
    port_players_touch("seat_count_8");
    return 8;
}

// CGbaPcs's other hooks (p_gba.cpp, TARGET_PC): what the game does to the first instance there.
void port_link_seats_calc(void)
{
    if (g_jb2 && g_jb2->IsThreadRunning()) {
        g_gq2->ExecutQueue();
        g_gq2->LoadAll();
    }
}
void port_link_seats_map_changing(int stageNo1, int stageNo2)
{
    if (g_jb2 && g_jb2->IsThreadRunning()) {
        g_gq2->SetStageNo(stageNo1, stageNo2);
    }
}
void port_link_seats_script_changing(void)
{
    if (g_gq2) {
        g_gq2->ClrScrInitEnd();
    }
}
void port_link_seats_first_zone(void)
{
    if (g_gq2) {
        g_gq2->ClrRadarTypeFlg();
    }
}
// CGbaPcs::destroy, before the stage holding the second JoyBus's buffers goes: gone with it.
void port_link_seats_destroy(void)
{
    if (g_jb2) {
        g_jb2->m_gbaBootImage = 0;   // the first's: its own Destroy frees it
        g_jb2->Destroy();
        g_jb2 = 0;
        g_gq2 = 0;
    }
}
// CSystem's pause (system.cpp, TARGET_PC): mode 1 paused; 0 resumed (the shop mode cleared first).
void port_link_seats_pause(int mode)
{
    if (!g_gq2) {
        return;
    }
    if (mode == 0) {
        g_gq2->ClrShopMode();
    }
    g_gq2->SetPauseMode(mode);
}
// The GBA minigame (p_minigame.cpp, TARGET_PC): the link's threads stop with the first's and restart
// with it (the second keeps borrowing the first's boot image, reloaded by its RestartThread).
void port_link_seats_exit(void)
{
    if (g_jb2) {
        g_jb2->ExitThread();
    }
}
int port_link_seats_running(void) { return g_jb2 && g_jb2->IsThreadRunning(); }
void port_link_seats_restart(void)
{
    if (!g_jb2) {
        return;
    }
    g_jb2->m_threadInitFlag = 0;
    g_jb2->m_gbaBootImage = Joybus.m_gbaBootImage;
    g_jb2->CreateInit();
    g_jb2->m_gbaBootImageSize = Joybus.m_gbaBootImageSize;
    g_jb2->m_binLoaded = Joybus.m_binLoaded;
    g_jb2->ThreadInit();
}

// The instance for seat 0-7 (the first for 0-3, and for 4-7 while no second exists).
// Players 5-8's battle rings (MenuPcs.GetRingMenu(seat), p_menu.h TARGET_PC): the game's
// m_battleRingMenus[4] holds players 1-4's, made in the menu stage by CMenuPcs::createBattle. Seats 4-7
// get side rings in this image's statics, made on first use while the second JoyBus exists (players
// 5-8 are bound only then: cflat_r2class.cpp's class function -0x7F), so nothing is made or allocated
// otherwise. They hold the battle commands the game sets (SetBattleCommand); CMenuPcs's loops draw and
// calc the game's 4 only, so players 5-8 have no TV ring (their commands are on their GBAs; the HUD's
// 8-player layout is the).
CRingMenu* port_ring_menu_seat(int seat)
{
    if (seat < 4 || seat >= 8 || !g_jb2) {
        return 0;
    }
    CRingMenu*& r = g_rings[seat - 4];
    if (!r) {
        r = new (static_cast<void*>(g_ring_raw[seat - 4])) SideRing;
        r->SetIndex(seat);
        r->Create();
        port_players_touch("ring_menu");
    }
    return r;
}

// Players 5-8's corner blocks and personal messages: the game's battle message
// menus are m_battleMesMenus[12] (0-3 the players' corner blocks: portrait, name, hearts and their own
// message window; 4-11 other messages), made in CMenuPcs::createBattle. The S2 scripts ask for id + 8
// (12-15) for players 5-8 (tools/p7/players_s2.py); these side menus answer them while the second JoyBus
// exists (p_menu.h GetMesMenu), made on first use in this image's statics (no menu-stage allocation),
// calc'd, drawn and told of script changes by CMenuPcs's battle loops after the game's 12 (p_menu.cpp's
// patch), and dropped with the battle menu (port_mes_menus_release). CMesMenu takes 12-15 as players
// 5-8's blocks (mesmenu.cpp PortMesSeat, TARGET_PC): under players 1-4's (over them at the bottom).
CMesMenu* port_mes_menu_seat(int index)
{
    if (index < 12 || index >= 16 || !g_jb2) {
        return 0;
    }
    CMesMenu*& m = g_mes[index - 12];
    if (!m) {
        m = new (static_cast<void*>(g_mes_raw[index - 12])) SideMes;
        m->SetIndex(index);
        m->Create();
        port_players_touch("mes_menu");
    }
    return m;
}
CMesMenu* port_mes_menu_peek(int index)
{
    return index >= 12 && index < 16 && g_jb2 ? g_mes[index - 12] : 0;
}
void port_mes_menus_release(void)
{
    for (int i = 0; i < 4; ++i) {
        if (g_mes[i]) {
            g_mes[i]->Destroy();
            g_mes[i] = 0;
        }
    }
}

// Players 5-8's pad inputs (pad.h CPad::PortPadIn, TARGET_PC): CPad::Frame runs its per-port loop over
// ports 4-7 too while the second JoyBus exists (their GBAs' keys as GBA-only ports), into these side
// records; the merged input (the game's m_padInputs[4]) is index 8 then (PortPadMerged).
void* port_pad_input_at(void* inputs, unsigned int index)
{
    CPad::PadInput* in = static_cast<CPad::PadInput*>(inputs);
    if (g_jb2) {
        if (index == 8) {
            return &in[4];
        }
        if (index >= 4 && index < 8) {
            port_players_touch("pad_input");
            return &g_pad_side[index - 4];
        }
    }
    return &in[index];
}

// A seat 4-7 reaching the link with no second instance at max_players 8 is counted (status
// players_side_touch link_seat_unlinked: the game's own out-of-range index then runs, as at 4).
static void unlinked_seat(int seat)
{
    if (seat >= 4 && seat < 8 && port_max_players() > 4) {
        port_players_touch("link_seat_unlinked");
    }
}
JoyBus* port_joybus_seat(int seat)
{
    if (seat >= 4 && g_jb2) {
        return g_jb2;
    }
    unlinked_seat(seat);
    return &Joybus;
}
GbaQueue* port_gbaque_seat_q(int seat)
{
    if (seat >= 4 && g_gq2) {
        return g_gq2;
    }
    unlinked_seat(seat);
    return &GbaQue;
}

// Each instance's partner (joybus.cpp's GbaQue, gbaque.cpp's Joybus, TARGET_PC).
GbaQueue* port_gbaque_partner(const JoyBus* jb) { return jb == g_jb2 && g_jb2 ? g_gq2 : &GbaQue; }
JoyBus* port_joybus_partner(const GbaQueue* gq) { return gq == g_gq2 && g_gq2 ? g_jb2 : &Joybus; }

// The JoyBus owning a thread parameter (JoyBus::_ThreadMain).
JoyBus* port_joybus_of_param(const void* param)
{
    if (g_jb2 && param >= static_cast<const void*>(&g_jb2->m_threadParams[0]) &&
        param < static_cast<const void*>(&g_jb2->m_threadParams[4])) {
        return g_jb2;
    }
    return &Joybus;
}

// A GbaQueue's channel as a seat: channel + 4 in the second instance.
int port_gbaque_seat(const GbaQueue* gq, int channel) { return gq == g_gq2 && g_gq2 ? channel + 4 : channel; }
// A JoyBus's channel as a seat (joybus.cpp's party reads): channel + 4 in the second instance.
int port_joybus_chan_seat(const JoyBus* jb, int channel) { return jb == g_jb2 && g_jb2 ? channel + 4 : channel; }

// port/sdk/gba.cpp: 4 when the calling thread is one of the second JoyBus's, else 0.
int port_link_chan_base(void)
{
    if (!g_jb2) {
        return 0;
    }
    OSThread* t = OSGetCurrentThread();
    return t >= &g_jb2->m_threads[0] && t < &g_jb2->m_threads[4] ? 4 : 0;
}

// The seats' observer (tools/p7/players_tests.py --sessions; port/main.cpp calls it once a
// frame, max_players 8 only): seats 0-7's caravan member (wmBackupParams), party object bound, and
// their character's HP, max HP, gil and inventory count, reported on every change
// (port_players_seat_obs, status list players_seat_log); and the seat invariants checked every frame:
// a bound seat's character is the caravan's member it names (&m_caravanWorkArr[wmBackupParams]),
// and no two seats share a party object or a character (status players_seat_violations
// {kind: frames}). The control, FFCC_P7_PLANT=alias_p5 (seats_vm.cpp port_wm_backup_seat): seat 4's
// wmBackupParams word is seat 0's, a side-table index bug, so player 5 plays player 1's character.
// The test bot (FFCC_P7_BOT=FILE, players.cpp parses it; off when unset, never in play): from its start
// row on, every bound seat's GBA keys are computed each frame from the game's state by a list of steps
// (tools/p7/players_sessions.py's routes past the dungeon's first fight), so a 5-8 player route holds
// whatever N is and the session stays deterministic (the keys depend only on the state). Steps:
//   go X Z R [P]    the chalice's carrier to (X, Z) (within R); the others on a leash ahead of the chalice
//                   (at most 0.45 r, each 16 units out on its own bearing); a monster within 55 of the
//                   chalice: the others fight it and the carrier waits (P = 1: pass through, no fight); a
//                   living follower past 0.7 r walks straight back and the carrier waits for it (600 frames
//                   a step at most)
//   untilmap X Z [0 P]  as go, until the map or its variant changes
//   drop / pickup   the carrier puts the chalice down (B) / the lead seat fetches it (B)
//   fight D         the others attack the monsters within D of the chalice, all on one: a caster (type
//                   0x0a) first while `tactic 1`, else the nearest to the chalice; kept inside the circle
//                   (the carrier walks the chalice toward a target past 0.45 r, or with the chalice on the
//                   ground the lead seat lifts it again; the attackers close in no farther than 0.8 r and
//                   one past 0.85 r walks back to the chalice first)
//   key M LX LZ AX AZ  the bearer (seat 1, else the first living seat not carrying the chalice) fetches the
//                   key monster M dropped (a carriable object within 35 of its last position, else circling
//                   it with B; on the key's spot it steps off 12 frames and comes back facing it), carries it
//                   to (AX, AZ), faces the lock (LX, LZ), B: done when the key rests within 8 of the lock
//   tactic C        C = 1 (the default): fights take a caster first; 0: the nearest monster first
// The lead seat: the first bound seat whose character lives (seat 0 while it does): a fallen one can't lift.
//   rest            everyone around the chalice until every living seat's HP is full (passed at once when
//                   a monster lives within 100 units; ended, outcome 2, when seats lost HP 3 times in it)
//   spread F H [B T]  every seat to the chalice + F x the circle's radius (with B: F x B x sqrt(N/4)), seat
//                   i at i x 360/N degrees, within T frames (150), then held H frames
//   boss            the chalice down, every seat attacks the live monster of the largest max HP: done when
//                   its HP is 0 (outcome 1) or the map changes first (outcome 3)
//   wait T          no keys
// A monster chased 400 frames without its HP changing is given up on (max HP under 150; noted -1, 100 + i); the
// chase survives gaps under 120 frames (a chalice knocked down stops the fight for a few frames).
// FFCC_P7_BOT_DIAG=N: the bot's view every N rows in status players_bot_diag (authoring a route).
// A seat that held a direction 30 frames and moved under 4 units turns 90 degrees for 24 frames.
// Each step has a frame limit (its last field); a step that reaches it is noted and passed.
extern "C" int port_bot_step(int i, int* kind, float* a);   // players.cpp: 0 when none
extern "C" long long port_bot_start(void);                  // -1 when no bot
extern "C" void port_bot_note(int step, int kind, int outcome);
extern "C" int port_bot_diag_period(void);           // players.cpp: FFCC_P7_BOT_DIAG, 0 off
extern "C" void port_bot_diag(const char* line);
extern "C" long long port_players_row(void);
extern "C" void port_gba_set_keys(int chan, unsigned short keys, long long tick);
extern "C" int port_npc_last_mes(int window);   // port/p7/npc_game.cpp: the last message a window was asked to show
enum { kBotGo = 1, kBotUntilMap, kBotDrop, kBotPickup, kBotFight, kBotKey, kBotSpread, kBotBoss, kBotWait, kBotRest, kBotTactic,
       kBotWalk, kBotTalk, kBotPress, kBotMes };
static int s_talkMes;   // `mes M`: the message a `talk` step's talk must show (0: any)
enum { kKR = 0x10, kKL = 0x20, kKU = 0x40, kKD = 0x80, kKA = 0x1, kKB = 0x2 };
static unsigned short bot_dir(float dx, float dz, float dead)
{
    if (dx * dx + dz * dz < dead * dead) {
        return 0;
    }
    // River Belle Path's fixed camera: the pad's up is -z, right +x (measured, the corpus's notes)
    const float a = atan2f(-dz, dx);
    int oct = static_cast<int>(floorf((a + 3.14159265f / 8.0f) / (3.14159265f / 4.0f))) & 7;
    static const unsigned short k[8] = {kKR, kKR | kKU, kKU, kKU | kKL, kKL, kKL | kKD, kKD, kKD | kKR};
    return k[oct];
}
// What a seat played by FFCC_NET_KEYS=follow sees (port/p6/net.cpp follow_row(); reads only, the seat's own machine):
// v = {bound, my x, z, the first other bound seat's x, z, the camera's yaw, a live monster near me: 1/0, its x, z,
// map, variant}. Returns the pad's direction toward (tx, tz) with want set, the camera's turn taken off
// (CGObject::moveUpdate: world = the stick turned by GetRotate())
extern "C" void port_follow_view(int seat, float* v)
{
    CGPartyObj* me = PortPartyObj(seat);
    CGPartyObj* lead = 0;
    for (int i = 0; i < 4 && !lead; ++i) {
        lead = i != seat ? PortPartyObj(i) : 0;
    }
    v[0] = me && lead ? 1.0f : 0.0f;
    v[6] = 0.0f;
    v[9] = static_cast<float>(Game.m_currentMapId);
    v[10] = static_cast<float>(Game.m_currentMapVariantId);
    if (!me || !lead) {
        return;
    }
    v[1] = me->m_worldPosition.x, v[2] = me->m_worldPosition.z;
    v[3] = lead->m_worldPosition.x, v[4] = lead->m_worldPosition.z;
    v[5] = CameraPcs.GetRotate();
    float best = 60.0f;
    for (int m = 0; m < 64; ++m) {
        const CMonWork& w = Game.m_monWorkArr[m];
        if (w.m_maxHp == 0 || w.m_hp == 0 || !w.m_ownerObj) {
            continue;
        }
        const Vec& p = static_cast<CGObject*>(w.m_ownerObj)->m_worldPosition;
        const float d = sqrtf((p.x - v[1]) * (p.x - v[1]) + (p.z - v[2]) * (p.z - v[2]));
        const float dl = sqrtf((p.x - v[3]) * (p.x - v[3]) + (p.z - v[4]) * (p.z - v[4]));
        if (d < best && dl < 60.0f) {
            best = d;
            v[6] = 1.0f, v[7] = p.x, v[8] = p.z;
        }
    }
}
extern "C" unsigned short port_follow_dir(float dx, float dz, float yaw)
{
    // the game's stick is x = left - right, z = up - down; bot_dir's is x = right, z = down
    const float s = sinf(yaw), c = cosf(yaw);
    return bot_dir(-(dx * c + dz * s), dx * s - dz * c, 0.0f);
}
static float bot_dist(const Vec& p, float x, float z)
{
    return sqrtf((p.x - x) * (p.x - x) + (p.z - z) * (p.z - z));
}
// keys' direction turned by `steps` eighths (counterclockwise on the pad), the buttons kept
static unsigned short bot_rot(unsigned short keys, int steps)
{
    static const unsigned short k[8] = {kKR, kKR | kKU, kKU, kKU | kKL, kKL, kKL | kKD, kKD, kKD | kKR};
    const unsigned short d = keys & (kKR | kKL | kKU | kKD);
    for (int o = 0; o < 8; ++o) {
        if (k[o] == d) {
            return static_cast<unsigned short>((keys & ~d) | k[(o + steps + 16) & 7]);
        }
    }
    return keys;
}
// monsters: last positions, the row their HP last changed, how long seats have chased them; one chased
// 400 frames without its HP changing is ignored from then on (behind a wall or a cliff)
static float s_mx[64], s_mz[64];
static int s_mhp[64];
static long long s_mhpRow[64], s_tgtSince[64];
static long long s_tgtLast[64] = {-1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000,
                                  -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000,
                                  -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000,
                                  -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000,
                                  -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000,
                                  -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000,
                                  -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000,
                                  -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000, -1000000};
static bool s_tgt[64], s_ignore[64];
static bool bot_live(int m)
{
    const CMonWork& w = Game.m_monWorkArr[m];
    return w.m_maxHp != 0 && w.m_hp != 0 && w.m_ownerObj && !s_ignore[m];
}
static int bot_near(float cx, float cz, float d);
// the first bound seat whose character lives, other than `skip`, else -1 (a fallen character can't lift the
// chalice or a key: measured, 7 players lost their chalice when seat 0, its fetcher, fell)
static int bot_first_alive(CGPartyObj** objs, int skip)
{
    for (int i = 0; i < 8; ++i) {
        CCaravanWork* f = PortFoodBase(i);
        if (objs[i] && i != skip && f && f->m_hp != 0) {
            return i;
        }
    }
    return -1;
}
static bool s_casterFirst = true;   // step `tactic C`: fights take a caster (type 0x0a) first while C is 1
static int s_lead;   // the chalice's fetcher this frame: bot_first_alive(objs, -1), seat 0 while it lives
// every seat but `carrier` attacks: `boss` >= 0 that monster, else (below) one within d of
// (cx, cz); a 10-frame cycle per seat (offset by seat): close in, else face it (1 frame) and A (2 frames)
static bool bot_fight(CGPartyObj** objs, unsigned short* keys, int carrier, float cx, float cz, float d, int boss,
                      long long row)
{
    bool any = false;
    // every attacker on one monster: the boss, else a caster within d (River Belle Path's type 0x0a: its
    // blasts take 5 of a 10-12 HP character's points, the corpus's notes; measured, it outlives the rest),
    // else the live one nearest the chalice within d
    int focus = boss;
    if (focus < 0 && s_casterFirst) {
        float fdist = d;
        for (int m = 0; m < 64; ++m) {
            const float dm = sqrtf((s_mx[m] - cx) * (s_mx[m] - cx) + (s_mz[m] - cz) * (s_mz[m] - cz));
            if (bot_live(m) && Game.m_monWorkArr[m].m_baseDataIndex == 0x0a && dm <= fdist) {
                focus = m, fdist = dm;
            }
        }
    }
    if (focus < 0) {
        focus = bot_near(cx, cz, d);
    }
    // outside a boss fight the fight stays inside the chalice's circle: the carrier walks the chalice toward
    // a target past 0.45 r, and the attackers close in no farther than 0.8 r from the chalice (the miasma)
    const float r = Game.unkFloat_0xca10 < 999.0f ? Game.unkFloat_0xca10 : 60.0f;
    float fx = focus >= 0 ? s_mx[focus] : cx, fz = focus >= 0 ? s_mz[focus] : cz;
    int fetcher = -1;   // the chalice on the ground (a hit makes its carrier drop it) and the target past 0.45 r
    if (boss < 0 && focus >= 0) {
        const float fd = sqrtf((fx - cx) * (fx - cx) + (fz - cz) * (fz - cz));
        if (carrier >= 0 && objs[carrier] && fd > 0.45f * r) {
            const Vec& q = objs[carrier]->m_worldPosition;
            keys[carrier] = bot_dir(fx - q.x, fz - q.z, 1.0f);
        } else if (carrier < 0 && s_lead >= 0 && fd > 0.45f * r && Game.m_chaliceObject) {
            // the lead seat picks it up again (B within 10, as `pickup`), then carries it toward the target
            fetcher = s_lead;
            const Vec& q = objs[fetcher]->m_worldPosition;
            keys[fetcher] = bot_dir(cx - q.x, cz - q.z, 2.0f);
            if (bot_dist(q, cx, cz) < 10.0f && (row & 15) < 2) {
                keys[fetcher] = kKB;
            }
        }
        if (fd > 0.8f * r) {
            fx = cx + (fx - cx) * 0.8f * r / fd;
            fz = cz + (fz - cz) * 0.8f * r / fd;
        }
    }
    for (int i = 0; i < 8; ++i) {
        if (!objs[i] || i == carrier || i == fetcher) {
            continue;
        }
        const Vec& p = objs[i]->m_worldPosition;
        if (boss < 0 && focus >= 0 && bot_dist(p, cx, cz) > 0.85f * r) {
            // past 0.85 r (a monster chased toward the miasma): back to the chalice first
            any = true;
            s_tgt[focus] = true;
            keys[i] = bot_dir(cx - p.x, cz - p.z, 1.0f);
            continue;
        }
        const int best = focus;
        const float bd = best >= 0 ? bot_dist(p, s_mx[best], s_mz[best]) : 1e9f;
        if (best < 0) {
            continue;
        }
        any = true;
        s_tgt[best] = true;
        const float dx = s_mx[best] - p.x, dz = s_mz[best] - p.z;
        const int ph = static_cast<int>((row + i * 3) % 10);
        if (bd > (boss >= 0 ? 30.0f : 18.0f)) {
            keys[i] = bot_dir(fx - p.x, fz - p.z, 1.0f);
        } else if (ph == 0) {
            keys[i] = bot_dir(dx, dz, 0.0f);
        } else if (ph == 1 || ph == 2) {
            keys[i] = kKA;
        }
    }
    return any;
}
// the nearest live monster to (cx, cz) within d, else -1
static int bot_near(float cx, float cz, float d)
{
    int best = -1;
    float bd = d;
    for (int m = 0; m < 64; ++m) {
        if (!bot_live(m)) {
            continue;
        }
        const float dm = sqrtf((s_mx[m] - cx) * (s_mx[m] - cx) + (s_mz[m] - cz) * (s_mz[m] - cz));
        if (dm <= bd) {
            best = m, bd = dm;
        }
    }
    return best;
}
static void port_seats_bot(CGPartyObj** objs, int bound)
{
    static long long s_start = -2;
    if (s_start == -2) {
        s_start = port_bot_start();
    }
    if (s_start < 0) {
        return;
    }
    const long long row = port_players_row();
    for (int i = 0; i < 64; ++i) {
        CMonWork& m = Game.m_monWorkArr[i];
        if (m.m_maxHp != 0 && m.m_hp != 0 && m.m_ownerObj) {
            s_mx[i] = static_cast<CGObject*>(m.m_ownerObj)->m_worldPosition.x;
            s_mz[i] = static_cast<CGObject*>(m.m_ownerObj)->m_worldPosition.z;
        }
        if (m.m_hp != s_mhp[i]) {
            s_mhp[i] = m.m_hp;
            s_mhpRow[i] = row;
        }
        // the chase counts from the first targeted frame and survives gaps under 120 frames (
        // each time a hit knocked the chalice out of its carrier's hands the `go` step stopped fighting for a few
        // frames, and the old reset on any untargeted frame let a caster (type 0x0a, 72 HP) hovering 25-47 units
        // from the chalice blast a 3-player party for 2,500 rows with its HP unchanged at 20 for 1,000)
        if (s_tgt[i]) {
            s_tgtLast[i] = row;
        }
        if (row - s_tgtLast[i] >= 120) {
            s_tgtSince[i] = row;
        } else if (row - s_tgtSince[i] > 400 && row - s_mhpRow[i] > 400 && !s_ignore[i] && m.m_maxHp < 150) {
            s_ignore[i] = true;
            port_bot_note(-1, 100 + i, 2);   // a monster given up on
        }
        s_tgt[i] = false;
    }
    if (row < s_start || bound == 0) {
        return;
    }
    static int s_step = 0, s_kind = -1, s_map = -1, s_var = -1, s_phase = 0;
    static long long s_at = 0, s_sub = 0;
    static float s_a[6];
    static CGObject* s_keyObj;
    static long long s_keyBack;
    static int s_keyNear;   // frames the key's bearer pressed B beside it
    static int s_waited;   // frames the carrier waited for stragglers in this step
    static int s_boss = -1;
    static unsigned short s_sent[8];
    static bool s_have[8];
    if (s_kind < 0) {
        if (!port_bot_step(s_step, &s_kind, s_a)) {
            s_kind = 0;   // done: every key released below, nothing more
        }
        s_at = row;
        s_sub = row;
        s_phase = 0;
        s_keyObj = 0;
        s_keyBack = 0;
        s_keyNear = 0;
        s_waited = 0;
        s_map = static_cast<int>(Game.m_currentMapId);
        s_var = static_cast<int>(Game.m_currentMapVariantId);
    }
    unsigned short keys[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    CGObject* chal = Game.m_chaliceObject;
    int carrier = -1;
    for (int i = 0; i < 8; ++i) {
        if (objs[i] && chal && objs[i]->m_partyData.carryObject == chal) {
            carrier = i;
        }
    }
    s_lead = bot_first_alive(objs, -1);
    const float r = Game.unkFloat_0xca10 < 999.0f ? Game.unkFloat_0xca10 : 60.0f;
    const float cx = chal ? chal->m_worldPosition.x : 0.0f, cz = chal ? chal->m_worldPosition.z : 0.0f;
    const long long t = row - s_at;
    bool done = false;
    int outcome = 1;
    // the others' place on a leash: ahead of the chalice toward (tx, tz) by at most 0.45 r, each seat offset
    // 16 units on its own bearing so they don't stand on one spot
    float tx = s_a[0], tz = s_a[1];
    const int k = s_kind;
    if ((k == kBotGo || k == kBotUntilMap) && carrier >= 0 && s_a[3] == 0.0f && bot_near(cx, cz, 55.0f) >= 0) {
        // a monster at the chalice: the others fight it, the carrier waits
        bot_fight(objs, keys, carrier, cx, cz, 55.0f, -1, row);
    } else if (k == kBotGo || k == kBotUntilMap) {
        if (carrier < 0) {
            if (s_lead >= 0) {
                const Vec& p = objs[s_lead]->m_worldPosition;
                keys[s_lead] = bot_dir(cx - p.x, cz - p.z, 2.0f);
                if (bot_dist(p, cx, cz) < 10.0f && (row & 15) < 2) {
                    keys[s_lead] = kKB;
                }
            }
        } else {
            const Vec& p = objs[carrier]->m_worldPosition;
            keys[carrier] = bot_dir(tx - p.x, tz - p.z, 1.5f);
            if (k == kBotGo && bot_dist(p, tx, tz) <= s_a[2]) {
                done = true;
            }
        }
        if (k == kBotUntilMap && (static_cast<int>(Game.m_currentMapId) != s_map ||
                                  static_cast<int>(Game.m_currentMapVariantId) != s_var)) {
            done = true;
        }
        float lx = tx - cx, lz = tz - cz;
        const float ll = sqrtf(lx * lx + lz * lz);
        if (ll > 0.45f * r) {
            lx *= 0.45f * r / ll;
            lz *= 0.45f * r / ll;
        }
        bool straggler = false;
        for (int i = 0; i < 8; ++i) {
            if (!objs[i] || i == carrier || (carrier < 0 && i == s_lead)) {
                continue;
            }
            const float ang = 6.2831853f * static_cast<float>(i) / static_cast<float>(bound);
            const float px = cx + lx + 16.0f * cosf(ang), pz = cz + lz + 16.0f * sinf(ang);
            const Vec& p = objs[i]->m_worldPosition;
            keys[i] = bot_dir(px - p.x, pz - p.z, 5.0f);
            CCaravanWork* f = PortFoodBase(i);
            if (f && f->m_hp != 0 && bot_dist(p, cx, cz) > 0.7f * r) {
                // left behind (a wall, the crowd): straight to the chalice, and the carrier waits for it (measured:
                // a follower left outside the circle lost 7 HP to the miasma in 300 frames of the run north)
                keys[i] = bot_dir(cx - p.x, cz - p.z, 1.0f);
                straggler = true;
            }
        }
        if (straggler && carrier >= 0 && s_waited < 600) {
            keys[carrier] = 0;
            ++s_waited;
        }
    } else if (k == kBotRest) {
        // everyone on a ring of 16 around the chalice until every living seat's HP is full (the game's
        // regeneration: one point per 900 frames below the maximum), fighting what comes near
        if (carrier >= 0 && bot_near(cx, cz, 55.0f) >= 0) {
            bot_fight(objs, keys, carrier, cx, cz, 55.0f, -1, row);
        } else {
            for (int i = 0; i < 8; ++i) {
                if (!objs[i] || i == carrier) {
                    continue;
                }
                const float ang = 6.2831853f * static_cast<float>(i) / static_cast<float>(bound);
                const Vec& q = objs[i]->m_worldPosition;
                keys[i] = bot_dir(cx + 16.0f * cosf(ang) - q.x, cz + 16.0f * sinf(ang) - q.z, 4.0f);
            }
        }
        bool full = true;
        for (int i = 0; i < 8; ++i) {
            CCaravanWork* f = PortFoodBase(i);
            if (objs[i] && f && f->m_hp != 0 && f->m_hp < f->m_maxHp) {
                full = false;
            }
        }
        // no rest beside a monster (measured: one 12-39 units from the chalice, its HP at 15 for 7,000 frames
        // beside the resting party, wore a 5-player party down to nothing): only where
        // nothing lives within 100 units, else the step passes
        done = full || (t == 0 && bot_near(cx, cz, 100.0f) >= 0);
        // nor a rest under fire: a seat whose HP falls 3 times in the step is hit by what the
        // bot doesn't fight (a caster beyond 55 units, or one given up on), so resting loses HP instead of
        // regaining it (measured: 4 players lost 7 HP in a 4,000-frame rest before the Giant Crab and fell to
        // it): the step ends there (outcome 2)
        static int s_restHp[8], s_restHits;
        if (t == 0) {
            s_restHits = 0;
        }
        for (int i = 0; i < 8; ++i) {
            CCaravanWork* f = objs[i] ? PortFoodBase(i) : 0;
            const int hp = f ? static_cast<int>(f->m_hp) : 0;
            if (t > 0 && hp < s_restHp[i]) {
                ++s_restHits;
            }
            s_restHp[i] = hp;
        }
        if (!done && s_restHits >= 3) {
            done = true;
            outcome = 2;
        }
    } else if (k == kBotDrop) {
        if (carrier >= 0) {
            keys[carrier] = (t & 31) < 2 ? kKB : 0;
        } else if (t > 10) {
            done = true;
        }
    } else if (k == kBotPickup) {
        if (carrier >= 0) {
            done = true;
        } else if (s_lead >= 0) {
            const Vec& p = objs[s_lead]->m_worldPosition;
            keys[s_lead] = bot_dir(cx - p.x, cz - p.z, 2.0f);
            if (bot_dist(p, cx, cz) < 10.0f) {
                keys[s_lead] = (t & 15) < 2 ? kKB : 0;
            }
        }
    } else if (k == kBotFight || k == kBotBoss) {
        if (k == kBotBoss) {
            // the boss: the live monster of the largest max HP when the step starts; done when its HP is 0
            // on this map (outcome 1), or when the map changes first (outcome 3: the party fell)
            if (s_phase == 0) {
                s_boss = -1;
                for (int m = 0; m < 64; ++m) {
                    if (bot_live(m) && (s_boss < 0 || Game.m_monWorkArr[m].m_maxHp > Game.m_monWorkArr[s_boss].m_maxHp)) {
                        s_boss = m;
                    }
                }
                s_phase = s_boss >= 0 ? 1 : 0;
            }
            if (carrier >= 0) {
                keys[carrier] = (t & 31) < 2 ? kKB : 0;   // the chalice down first
            }
            if (static_cast<int>(Game.m_currentMapId) != s_map || static_cast<int>(Game.m_currentMapVariantId) != s_var) {
                done = true;
                outcome = 3;
            } else if (s_phase == 1 && Game.m_monWorkArr[s_boss].m_hp == 0) {
                done = true;
            } else if (s_phase == 1) {
                bot_fight(objs, keys, carrier, cx, cz, 0.0f, s_boss, row);
            }
        } else if (!bot_fight(objs, keys, carrier, cx, cz, s_a[0], -1, row)) {
            done = true;
        }
    } else if (k == kBotKey) {
        // phase 0: the bearer (seat 1) to the key monster's last position, B every 16 frames (circling it 6 units)
        // until it carries something that is not the chalice; 1: to the lock's approach point; 2: face the
        // lock and B; then done when the key rests within 8 of the lock, else back to 0 (the key's own place)
        const int m = static_cast<int>(s_a[0]);
        // the bearer: seat 1, or the first living seat other than the carrier when seat 1 has fallen
        CCaravanWork* f1 = PortFoodBase(1);
        const int kbi = objs[1] && f1 && f1->m_hp != 0 && carrier != 1 ? 1
                                                                 : bot_first_alive(objs, carrier >= 0 ? carrier : s_lead);
        CGPartyObj* kb = kbi >= 0 ? objs[kbi] : 0;
        if (kb) {
            const Vec& p = kb->m_worldPosition;
            CGObject* carried = kb->m_partyData.carryObject;
            if (carried && carried != chal) {
                s_keyObj = carried;
            }
            if (s_phase == 0) {
                // the key: a carriable object (kind 5, not the chalice, carried by no one) nearest the key
                // monster's last position, within 35 units (the lock and its pedestal stand ~50 away: measured, b8)
                CGObject* key = s_keyObj;
                if (!key) {
                    float bd = 35.0f;
                    for (CGObject* o = CFlat.FindGObjFirst(); o != 0; o = CFlat.FindGObjNext(o)) {
                        if (o == chal || !o->IsKindOf(5) || o->m_worldParamA == 0x23) {
                            continue;
                        }
                        bool held = false;
                        for (int i = 0; i < 8; ++i) {
                            held = held || (objs[i] && objs[i]->m_partyData.carryObject == o);
                        }
                        const float d = bot_dist(o->m_worldPosition, s_mx[m], s_mz[m]);
                        if (!held && d < bd) {
                            key = o, bd = d;
                        }
                    }
                }
                float kx = key ? key->m_worldPosition.x : s_mx[m];
                float kz = key ? key->m_worldPosition.z : s_mz[m];
                if (!key) {   // not dropped yet (the corpse first): circle the monster's place
                    const float ang = 0.05f * static_cast<float>(t);
                    kx += 6.0f * cosf(ang);
                    kz += 6.0f * sinf(ang);
                }
                const float kd = sqrtf((kx - p.x) * (kx - p.x) + (kz - p.z) * (kz - p.z));
                keys[kbi] = bot_dir(kx - p.x, kz - p.z, 2.0f);
                if (key && row < s_keyBack) {
                    // B lifts what is in front: a bearer that pressed B 48 frames beside the key without lifting
                    // it steps off for 12 frames and comes back facing it (measured: one standing on the key's
                    // spot pressed B for 2,500 frames)
                    keys[kbi] = bot_dir(p.x - kx, p.z - kz, 0.0f);
                } else if (key && kd < 6.0f) {
                    keys[kbi] = (t & 7) < 2 ? kKB : 0;
                    if (++s_keyNear > 48) {
                        s_keyNear = 0;
                        s_keyBack = row + 12;
                    }
                } else if ((t & 15) < 2 && (!key || kd < 12.0f)) {
                    keys[kbi] = kKB;
                }
                if (Game.m_monWorkArr[m].m_hp != 0 && Game.m_monWorkArr[m].m_maxHp != 0) {
                    bot_fight(objs, keys, carrier, cx, cz, 0.0f, m, row);   // the key monster still up
                }
                if (carried && carried != chal) {
                    s_phase = 1;
                    port_bot_note(-2, 201, 1);
                }
            } else if (s_phase == 1) {
                keys[kbi] = bot_dir(s_a[3] - p.x, s_a[4] - p.z, 1.5f);
                if (!carried) {
                    s_phase = 0;
                    port_bot_note(-2, 200, 1);
                } else if (bot_dist(p, s_a[3], s_a[4]) < 3.0f) {
                    s_phase = 2;
                    port_bot_note(-2, 202, 1);
                    s_sub = row;
                }
            } else {
                const long long u = row - s_sub;
                keys[kbi] = u < 4 ? bot_dir(s_a[1] - p.x, s_a[2] - p.z, 0.0f) : (u < 6 ? kKB : 0);
                if (u > 40) {
                    if (s_keyObj && bot_dist(s_keyObj->m_worldPosition, s_a[1], s_a[2]) < 8.0f) {
                        done = true;
                    } else {
                        s_phase = 0;
                        port_bot_note(-2, 203, 1);
                    }
                }
            }
            // the carrier follows the key's bearer (within 0.4 r), the others on the leash around the chalice
            if (carrier >= 0 && carrier != kbi) {
                const Vec& q = objs[carrier]->m_worldPosition;
                if (bot_dist(q, p.x, p.z) > 0.4f * r) {
                    keys[carrier] = bot_dir(p.x - q.x, p.z - q.z, 1.0f);
                }
            }
            for (int i = 0; i < 8; ++i) {
                if (!objs[i] || i == carrier || i == kbi || (carrier < 0 && i == s_lead)) {
                    continue;
                }
                const float ang = 6.2831853f * static_cast<float>(i) / static_cast<float>(bound);
                const Vec& q = objs[i]->m_worldPosition;
                keys[i] = bot_dir(cx + 20.0f * cosf(ang) - q.x, cz + 20.0f * sinf(ang) - q.z, 5.0f);
            }
        }
    } else if (k == kBotSpread) {
        // the distance: F x the circle's radius in effect, or with a base B (the game's 4-player radius)
        // F x B x sqrt(N / 4): the area per player the option promises, whatever circle is in effect
        const float dist = s_a[2] > 0.0f ? s_a[0] * s_a[2] * sqrtf(static_cast<float>(bound > 4 ? bound : 4) / 4.0f)
                                         : s_a[0] * r;
        bool all = true;
        for (int i = 0; i < 8; ++i) {
            if (!objs[i]) {
                continue;
            }
            const float ang = 6.2831853f * static_cast<float>(i) / static_cast<float>(bound);
            const float px = cx + dist * cosf(ang), pz = cz + dist * sinf(ang);
            const Vec& p = objs[i]->m_worldPosition;
            keys[i] = bot_dir(px - p.x, pz - p.z, 3.0f);
            all = all && bot_dist(p, px, pz) < 6.0f;
        }
        if (s_phase == 1) {
            for (int i = 0; i < 8; ++i) {
                keys[i] = 0;   // held where they stand
            }
        }
        if ((all || t >= (s_a[3] > 0.0f ? static_cast<long long>(s_a[3]) : 150)) && s_phase == 0) {
            s_phase = 1;
            s_sub = row;
        }
        if (s_phase == 1 && row - s_sub >= static_cast<long long>(s_a[1])) {
            done = true;
        }
    } else if (k == kBotTactic) {
        s_casterFirst = s_a[0] != 0.0f;
        done = true;
    } else if (k == kBotWait) {
        done = t >= static_cast<long long>(s_a[0]);
    } else if (k == kBotWalk) {
        // every seat to its own place on a ring of 12 around (X, Z) (a town's way between buildings: no chalice)
        bool all = true;
        for (int i = 0; i < 8; ++i) {
            if (!objs[i]) {
                continue;
            }
            const float ang = 6.2831853f * static_cast<float>(i) / static_cast<float>(bound);
            const float px = tx + 12.0f * cosf(ang), pz = tz + 12.0f * sinf(ang);
            const Vec& p = objs[i]->m_worldPosition;
            keys[i] = bot_dir(px - p.x, pz - p.z, 2.0f);
            all = all && bot_dist(p, px, pz) <= s_a[2];
        }
        done = all;
    } else if (k == kBotTalk) {
        // talk X Z D A0 A1 (npc_tests.py): each seat to its place at distance D from the NPC at (X, Z), on
        // the bearing A0 + (A1 - A0) x seat / 7 degrees (0 = +z, the front of an NPC at rot 0; 90 = +x): the 8-player
        // places at every player count (spread over N, a 7-player arc's last place met another NPC's talk, measured);
        // there it turns to the NPC (2 frames toward it, 10 still) and presses A (4 frames). One ring (with two, an outer
        // seat behind an inner one started no talk in 3 tries: seat 6 of 8, measured). Seats set out 40 frames apart (the first places, bearing A0, are
        // reached before later seats stand in the way). A seat that hasn't reached its place 300 frames after it set out
        // but stands within D + 12 of the NPC presses from there. The talk is checked: the seat's message window
        // (menu s, 4-7: s + 8) in use within 40 frames of the A, showing the message a `mes M` step named (any when
        // none: a place by the smith's counter talked to his wife instead, measured); a wrong talk is closed (A every
        // 20 frames) first. Else the seat tries again 3 units closer and 10 degrees aside (-, then +), 4 tries.
        // Done when every seat talks or is out of tries; noted per seat in players_bot_log as kind 100 + seat (talking,
        // the outcome its tries), 200 + seat (out of tries)
        static int s_tp[8], s_try[8];
        static long long s_tr[8], s_set[8];
        if (t == 0) {
            for (int i = 0; i < 8; ++i) {
                s_tp[i] = 0, s_try[i] = 0, s_set[i] = 40LL * i;
            }
        }
        bool all = true;
        for (int i = 0; i < 8; ++i) {
            if (!objs[i]) {
                continue;
            }
            static const float kAside[4] = {0.0f, -10.0f, 10.0f, -20.0f};
            const float b = (s_a[3] + (s_a[4] - s_a[3]) * static_cast<float>(i) / 7.0f + kAside[s_try[i] & 3]) * 0.017453293f;
            const float d = s_a[2] - 3.0f * static_cast<float>(s_try[i]);
            const float px = tx + d * sinf(b), pz = tz + d * cosf(b);
            const Vec& p = objs[i]->m_worldPosition;
            if (s_tp[i] == 0) {
                keys[i] = t >= s_set[i] ? bot_dir(px - p.x, pz - p.z, 1.0f) : 0;
                const bool near = t >= s_set[i] + 300 && bot_dist(p, tx, tz) < s_a[2] + 12.0f;
                if (bot_dist(p, px, pz) < 2.5f || near) {
                    s_tp[i] = 1;
                    s_tr[i] = row;
                }
            }
            if (s_tp[i] == 1) {
                const long long f = row - s_tr[i];
                keys[i] = f < 2 ? bot_dir(tx - p.x, tz - p.z, 0.0f) : (f >= 12 && f < 16 ? kKA : 0);
                if (f >= 16) {
                    s_tp[i] = 3;
                }
            }
            const int win = i < 4 ? i : i + 8;
            CMesMenu* mm = MenuPcs.GetMesMenu(win);
            bool retry = false;
            if (s_tp[i] == 3) {
                if (mm && mm->IsUse() && (s_talkMes == 0 || port_npc_last_mes(win) == s_talkMes)) {
                    s_tp[i] = 2;
                    port_bot_note(s_step, 100 + i, s_try[i] + 1);   // talking, after this many tries
                } else if (mm && mm->IsUse()) {
                    s_tp[i] = 4;   // another NPC's talk: close it, then try again
                    s_tr[i] = row;
                } else if (row - s_tr[i] >= 56) {
                    retry = true;
                }
            }
            if (s_tp[i] == 4) {
                const long long f = row - s_tr[i];
                keys[i] = f % 20 < 4 ? kKA : 0;
                retry = !(mm && mm->IsUse()) && f % 20 >= 4;
            }
            if (retry) {
                if (++s_try[i] >= 4) {
                    s_tp[i] = 2;
                    port_bot_note(s_step, 200 + i, 0);   // out of tries
                } else {
                    s_tp[i] = 0;
                    s_set[i] = t;
                }
            }
            all = all && s_tp[i] == 2;
        }
        done = all;
    } else if (k == kBotMes) {
        s_talkMes = static_cast<int>(s_a[0]);   // mes M: the next talk steps check their message window shows M
        done = true;
    } else if (k == kBotPress) {
        // press K G O [M]: every seat (of mask M, 0 = all) presses GBA key bits K for 4 frames, seat by seat G frames
        // apart (O = 0 seat 0 first, 1 the last seat first)
        bool all = true;
        int rank = 0;
        const int mask = static_cast<int>(s_a[3]);
        for (int j = 0; j < 8; ++j) {
            const int i = s_a[2] != 0.0f ? 7 - j : j;
            if (!objs[i] || (mask != 0 && !(mask >> i & 1))) {
                continue;
            }
            const long long at = static_cast<long long>(s_a[1]) * rank++;
            if (t >= at && t < at + 4) {
                keys[i] = static_cast<unsigned short>(s_a[0]);
            }
            all = all && t >= at + 4;
        }
        done = all;
    }
    if (k > 0 && !done && t >= static_cast<long long>(s_a[5])) {
        done = true;
        outcome = 0;   // the frame limit
    }
    // stuck: a seat that held a direction for 30 frames and moved under 4 units turns 90 degrees for
    // 24 frames (the side alternating), so a wall or another player is walked around
    static float s_px[8], s_pz[8];
    static long long s_pt[8], s_detourEnd[8];
    static int s_held[8], s_side[8];
    for (int i = 0; i < 8; ++i) {
        if (!objs[i]) {
            continue;
        }
        const Vec& p = objs[i]->m_worldPosition;
        const bool moving = (keys[i] & (kKR | kKL | kKU | kKD)) != 0 && !(keys[i] & (kKA | kKB));
        if (!moving) {
            s_held[i] = 0;
            s_pt[i] = row, s_px[i] = p.x, s_pz[i] = p.z;
            continue;
        }
        ++s_held[i];
        if (row - s_pt[i] >= 30) {
            const float moved = bot_dist(p, s_px[i], s_pz[i]);
            if (s_held[i] >= 28 && moved < 4.0f && row >= s_detourEnd[i]) {
                s_detourEnd[i] = row + 24;
                s_side[i] = s_side[i] == 2 ? -2 : 2;
            }
            s_held[i] = 0;
            s_pt[i] = row, s_px[i] = p.x, s_pz[i] = p.z;
        }
        if (row < s_detourEnd[i]) {
            keys[i] = bot_rot(keys[i], s_side[i]);
        }
    }
    if (const int dp = port_bot_diag_period(); dp > 0 && row % dp == 0) {
        // the bot's view for authoring (FFCC_P7_BOT_DIAG=N): the step, the carrier, the chalice, every
        // seat's HP, and each live monster within 150 of the chalice (index:type:hp:maxhp:distance, a
        // monster given up on marked x)
        char line[1024];
        int n = snprintf(line, sizeof line, "%lld %d %d %d %.0f %.0f r%.0f", row, s_step, k, carrier, cx, cz, r);
        for (int i = 0; i < 8 && n < 900; ++i) {
            CCaravanWork* f = objs[i] ? PortFoodBase(i) : 0;
            n += snprintf(line + n, sizeof line - n, " %d", f ? static_cast<int>(f->m_hp) : -1);
        }
        n += snprintf(line + n, sizeof line - n, " |");
        for (int m = 0; m < 64 && n < 980; ++m) {
            const CMonWork& w = Game.m_monWorkArr[m];
            if (w.m_maxHp == 0 || w.m_hp == 0 || !w.m_ownerObj) {
                continue;
            }
            const float dm = sqrtf((s_mx[m] - cx) * (s_mx[m] - cx) + (s_mz[m] - cz) * (s_mz[m] - cz));
            if (dm <= 150.0f) {
                n += snprintf(line + n, sizeof line - n, " %d:%d:%d:%d:%.0f%s", m, static_cast<int>(w.m_baseDataIndex),
                                   static_cast<int>(w.m_hp), static_cast<int>(w.m_maxHp), dm, s_ignore[m] ? "x" : "");
            }
        }
        port_bot_diag(line);
    }
    for (int i = 0; i < 8; ++i) {
        if (!objs[i] || (s_have[i] && s_sent[i] == keys[i])) {
            continue;
        }
        s_have[i] = true;
        s_sent[i] = keys[i];
        port_gba_set_keys(i, keys[i], -1);
    }
    if (done) {
        port_bot_note(s_step, k, outcome);
        ++s_step;
        s_kind = -1;
    }
}

extern "C" void port_players_seat_obs(int seat, const int* v, int n);
extern "C" void port_players_seat_violation(const char* kind);
extern "C" void port_players_ctrl_obs(int seat, int mode);
extern "C" void port_players_stage_free(int stage, int unused);
extern "C" void port_players_camera_frame(int bound, int outside);
static int g_field_camera;   // port_party_camera_scale was read since the observer's last frame
extern "C" void port_players_circle_frame(int bound, int outside, float radius);
extern "C" void port_wm_backup_alias_target(int* seat0);
void port_seats_observe(void)
{
    if (port_max_players() <= 4) {
        return;
    }
    static int s_last[8][7];
    static bool s_have[8];
    static bool s_alias;
    if (!s_alias) {
        s_alias = true;
        port_wm_backup_alias_target(&Game.m_gameWork.m_wmBackupParams[0]);
    }
    // every character load stage's least free bytes (the texture stage's size: status
    // players_chara_tex_stage: all six, for 8 distinct characters)
    for (int k = 0; k < CCharaPcs::LOAD_STAGE_COUNT; ++k) {
        if (CMemory::CStage* st = CharaPcs.m_loadStages[k]) {
            port_players_stage_free(k, st->GetHeapUnuse());
        }
    }
    // MEM1's headroom for stages, the largest gap CMemory::CreateStage could still use (mode 0's
    // active list, as it walks it): what an enlarged stage takes comes out of this
    {
        CMemory::CStage* head = &Memory.Mode(0).m_activeList;
        unsigned long largest = 0;
        CMemory::CStage* list = head;
        do {
            CMemory::CStage* next = list->m_next;
            if (next->m_heapTop > list->m_heapBottom && next->m_heapTop - list->m_heapBottom > largest) {
                largest = next->m_heapTop - list->m_heapBottom;
            }
            list = next;
        } while (list != head);
        port_players_stage_free(6, static_cast<int>(largest));
    }
    CGPartyObj* objs[8];
    CCaravanWork* foods[8];
    for (int i = 0; i < 8; ++i) {
        const int wm = PortWmBackup(i);
        objs[i] = PortPartyObj(i);
        foods[i] = PortFoodBase(i);
        CCaravanWork* f = foods[i];
        int v[7];
        v[0] = wm;
        v[1] = objs[i] != 0;
        v[2] = f ? static_cast<int>(f->m_hp) : -1;
        v[3] = f ? static_cast<int>(f->m_maxHp) : -1;
        v[4] = f ? f->m_gil : -1;
        v[5] = f ? static_cast<int>(f->m_inventoryItemCount) : -1;
        v[6] = f ? static_cast<int>(f - Game.m_caravanWorkArr) : -1;
        if (!s_have[i] || memcmp(v, s_last[i], sizeof v) != 0) {
            s_have[i] = true;
            memcpy(s_last[i], v, sizeof v);
            port_players_seat_obs(i, v, 7);
        }
        if (f && objs[i] && (wm < 0 || wm > 8 || f != &Game.m_caravanWorkArr[wm])) {
            port_players_seat_violation("character_not_member");
        }
        // a bound seat's GBA link mode (1 = in a shop's or smith's menu) on change; bound seats only (a
        // seat 4-7 is bound only while its JoyBus exists), so no unlinked seat is touched
        static int s_ctrl[8] = {-9, -9, -9, -9, -9, -9, -9, -9};
        const int cm = objs[i] ? static_cast<int>(PortJoybus(i).GetCtrlMode(PortJoybusChan(i))) : -1;
        if (cm != s_ctrl[i]) {
            s_ctrl[i] = cm;
            port_players_ctrl_obs(i, cm);
        }
    }
    for (int i = 0; i < 8; ++i) {
        for (int j = i + 1; j < 8; ++j) {
            if (objs[i] && objs[i] == objs[j]) {
                port_players_seat_violation("shared_party_obj");
            }
            if (foods[i] && foods[i] == foods[j] && objs[i] && objs[j]) {
                port_players_seat_violation("shared_character");
            }
        }
    }
    // FFCC_P7_PROBE (authoring routes, players_sessions.py): the map, the chalice, every bound seat's
    // position and HP and every monster's, every N rows, to a file (players.cpp); nothing when unset
    if (port_players_probe_due()) {
        float g[6];
        g[0] = static_cast<float>(Game.m_currentMapId);
        g[1] = static_cast<float>(Game.m_currentMapVariantId);
        g[2] = Game.m_chaliceObject ? Game.m_chaliceObject->m_worldPosition.x : 0.0f;
        g[3] = Game.m_chaliceObject ? Game.m_chaliceObject->m_worldPosition.z : 0.0f;
        g[4] = Game.unkFloat_0xca10;
        g[5] = 0.0f;
        for (int i = 0; i < 8; ++i) {
            g[5] += objs[i] != 0 ? 1.0f : 0.0f;
        }
        port_players_probe_rec('G', g, 6);
        for (int i = 0; i < 8; ++i) {
            if (!objs[i] || !foods[i]) {
                continue;
            }
            float p[5];
            p[0] = static_cast<float>(i);
            p[1] = objs[i]->m_worldPosition.x;
            p[2] = objs[i]->m_worldPosition.z;
            p[3] = static_cast<float>(foods[i]->m_hp);
            p[4] = static_cast<float>(foods[i]->m_maxHp);
            port_players_probe_rec('P', p, 5);
        }
        for (int i = 0; i < 64; ++i) {
            CMonWork& m = Game.m_monWorkArr[i];
            if (m.m_maxHp == 0 || m.m_hp == 0 || !m.m_ownerObj) {
                continue;
            }
            CGObject* o = static_cast<CGObject*>(m.m_ownerObj);
            float p[6];
            p[0] = static_cast<float>(i);
            p[1] = static_cast<float>(m.m_baseDataIndex);
            p[2] = static_cast<float>(m.m_hp);
            p[3] = static_cast<float>(m.m_maxHp);
            p[4] = o->m_worldPosition.x;
            p[5] = o->m_worldPosition.z;
            port_players_probe_rec('M', p, 6);
        }
    }
    {
        // the bot plays the players only: Mog's seat (-1 with mog_multiplayer off) has no GBA keys;
        // he follows his leader by his own AI
        CGPartyObj* bobjs[8];
        const int mogSeat = port_mog_seat();
        int nb = 0;
        for (int i = 0; i < 8; ++i) {
            bobjs[i] = i == mogSeat ? 0 : objs[i];
            nb += bobjs[i] != 0;
        }
        port_seats_bot(bobjs, nb);
    }
    // with 5-8 players, each one inside the camera's view (its position through CameraPcs's view and
    // projection matrices of the frame before: outside when behind the eye or past the picture's edge)
    // and inside the chalice circle (its distance to the chalice against the radius in effect, while a
    // chalice and a circle exist: the game's 1000 means none)
    // (the camera only on frames the field camera placed it in the two frames before: the S2
    // maincamera_ctrl read its scale since the last observation and the one before (the view matrix seen
    // here lags the script's call by a frame: measured, one frame with all 8 outside where the opening's
    // camera hands over, inferred to be that lag); events and the opening place their own)
    static int s_prevField;
    const int fieldCamera = g_field_camera && s_prevField;
    s_prevField = g_field_camera;
    g_field_camera = 0;
    int bound = 0;
    for (int i = 0; i < 8; ++i) {
        bound += objs[i] != 0;
    }
    if (bound <= 4) {
        return;
    }
    Mtx view;
    Mtx44 proj;
    CameraPcs.GetViewMatrix(view);
    CameraPcs.GetProjectionMatrix(proj);
    int outView = 0;
    int outCircle = 0;
    const bool circle = Game.m_chaliceObject != 0 && Game.unkFloat_0xca10 < 999.0f;
    for (int i = 0; i < 8; ++i) {
        if (!objs[i]) {
            continue;
        }
        Vec v;
        PSMTXMultVec(view, &objs[i]->m_worldPosition, &v);
        const float w = -v.z;
        if (w <= 0.0f) {
            ++outView;
        } else {
            const float x = (proj[0][0] * v.x + proj[0][2] * v.z) / w;
            const float y = (proj[1][1] * v.y + proj[1][2] * v.z) / w;
            if (x < -1.0f || x > 1.0f || y < -1.0f || y > 1.0f) {
                ++outView;
            }
        }
        if (circle && objs[i]->m_targetDist > Game.unkFloat_0xca10) {
            ++outCircle;
        }
    }
    if (fieldCamera) {
        port_players_camera_frame(bound, outView);
    }
    if (circle) {
        port_players_circle_frame(bound, outCircle, Game.unkFloat_0xca10);
    }
}

// party_circle=scaled: with N > 4 party objects bound, the chalice circle's radius
// (pppMiasma.cpp: Game.unkFloat_0xca10 and its drawn sphere) and the field camera's eye distance (the S2
// scripts' maincamera_ctrl through the system value -0x20011) grow by sqrt(N / 4), the area per player
// of the game's 4-player circle; 1 otherwise. FFCC_P7_PLANT=circle_unscaled leaves the circle at 1.
extern "C" int port_party_circle_mode(void);
static float party_scale(void)
{
    if (port_party_circle_mode() == 0) {
        return 1.0f;
    }
    int n = 0;
    for (int i = 0; i < 8; ++i) {
        n += PortPartyObj(i) != 0;
    }
    return n > 4 ? sqrtf(static_cast<float>(n) / 4.0f) : 1.0f;
}
float port_party_circle_scale(void)
{
    return port_party_circle_mode() == 2 ? 1.0f : party_scale();
}
float port_party_camera_scale(void)
{
    g_field_camera = 1;   // the S2 field camera (maincamera_ctrl's setCamPos) ran this frame
    return party_scale();
}

}  // extern "C"
