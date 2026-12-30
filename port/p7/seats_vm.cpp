// port/p7/seats_vm.cpp: players 5-8's elements of the CFlat scripts' per-player arrays
// (port/p7/players.h).
//
// Measured (tools/p7/players_audit.py over the 132 scripts): every access to the scripts' arrays of
// 4 (party, pad, paddown, padrepeat, padmode, distance_pc, carry_*, client, *_class, ...: 37 names in
// every script's shared library) is indexed at the array's first slot (64,472 accesses; none direct
// past element 0, none through a pointer, no address taken), and the one per-player system value the
// scripts index is wmBackupParams (sys -0x47 + i: CGame::CGameWork::m_wmBackupParams[4]). So the
// interpreter (CFlatRuntime::objectFrame, TARGET_PC) sees base and element apart, and an element of
// 4-7 comes here instead of running past the array (into the next variable; for sys -0x47 + 4.. into
// m_frameCounter and on), only while max_players is 8. With 4 the game's code runs unchanged.
//
// Globals: an array is a run of exactly 4 VAL records with the same name (CVal::m_value, the VSTR
// index), found from the defs at the access. Each base slot has 4 side words, kept in this image's
// static data: the VM passes addresses as 32-bit words (`addr` pushes one), and the image sits below
// 4 GB (/BASE:0x84000000) as MEM1 does, while the heap does not. The side words follow the globals'
// own rules: a slot whose def has flag 0x20 keeps its value across a script change (CFlatRuntime::
// Create clears the others), and they are not in the card's script save (CGame::SaveScript keeps the
// GameCube layout; a loaded save starts players 5-8 empty).
//
// wmBackupParams: sysref -0x47 indexed by 4-7 is given the reserved system value kSysSeat0 - (i - 4)
// (below every value CFlatRuntime2::onSystemVal handles: the item table's rows end at -0xE800), whose
// setsys lands in port_cflat_set_seat_sys; a load of it reads the side word.
#include <cstdint>
#include <cstring>

#include "players.h"

class CGPartyObj;     // the game's (game/include/ffcc/partyobj.h); only pointers are kept here
class CCaravanWork;   // the game's (gobjwork.h)

namespace {

struct Def {   // CFlatRuntime::CVal (host order: the loader reads it with CChunkFile's typed reads)
    int8_t type;
    int8_t flags;
    int16_t name;
};
static_assert(sizeof(Def) == 4, "CFlatRuntime::CVal");

constexpr int kSlots = 0xC00;   // CFlatRuntime::Init: m_permanentVarValues = new unsigned int[0xC00]
constexpr int kSide = ffcc::players::kMaxSeats - ffcc::players::kGcSeats;
uint32_t g_side[kSlots][kSide];   // global slot -> players 5-8's words
bool g_used[kSlots];
int32_t g_wm_backup[kSide] = {-1, -1, -1, -1};   // m_wmBackupParams, players 5-8 (-1: no player)

bool is_array4_base(const Def* defs, int count, int index) {
    if (index < 0 || index + 3 >= count) return false;
    const int16_t n = defs[index].name;
    if (index > 0 && defs[index - 1].name == n) return false;
    for (int k = 1; k < 4; ++k)
        if (defs[index + k].name != n) return false;
    return index + 4 >= count || defs[index + 4].name != n;
}

}  // namespace

extern "C" {

// The interpreter's indexed global access with an element of 4-7 (max_players 8 only): the side
// word of an array of 4's element, else the address the game computes.
uint32_t* port_cflat_seat_global(const void* defs, int count, uint32_t* vars, int index, int elem) {
    if (is_array4_base(static_cast<const Def*>(defs), count, index) && index < kSlots) {
        ffcc::players::touch("cflat_global");
        g_used[index] = true;
        return &g_side[index][elem - ffcc::players::kGcSeats];
    }
    return vars + (index + elem);
}

// A script load (CFlatRuntime::Create, where the game clears its non-persistent globals): the side
// words of a slot that is not a persistent (flag 0x20) array of 4 in the new script are cleared.
void port_cflat_seats_loaded(const void* defs, int count) {
    const Def* d = static_cast<const Def*>(defs);
    for (int i = 0; i < kSlots; ++i) {
        if (!g_used[i] || (i < count && is_array4_base(d, count, i) && (d[i].flags & 0x20))) continue;
        std::memset(g_side[i], 0, sizeof g_side[i]);
        g_used[i] = false;
    }
}

// CFlatRuntime::ClearParmanent: the persistent (flag 0x20) slots' side words cleared too.
void port_cflat_seats_clear_persistent(const void* defs, int count) {
    const Def* d = static_cast<const Def*>(defs);
    for (int i = 0; i < kSlots && i < count; ++i) {
        if (g_used[i] && (d[i].flags & 0x20)) std::memset(g_side[i], 0, sizeof g_side[i]);
    }
}

// A load that clears every global (CFlatRuntime::Create with keeping off), and CGame::LoadScript (a
// save's persistent globals loaded: players 5-8 are not in it): start empty.
void port_cflat_seats_reset(void) {
    std::memset(g_side, 0, sizeof g_side);
    std::memset(g_used, 0, sizeof g_used);
}

// m_wmBackupParams[4..7]: the caravan member players 5-8 play (-1 none). Reset with the game's own
// (CGame::CGameWork::Init's memset to 0xFF).
int port_players_plant_alias(void);   // players.cpp: FFCC_P7_PLANT=alias_p5
static int32_t* g_alias_seat0;        // m_wmBackupParams[0] (seats_link.cpp's observer registers it)
void port_wm_backup_alias_target(int* seat0) {
    g_alias_seat0 = reinterpret_cast<int32_t*>(seat0);
}
int32_t* port_wm_backup_seat(int seat) {
    ffcc::players::touch("wm_backup");
    if (seat == ffcc::players::kGcSeats && g_alias_seat0 && port_players_plant_alias()) {
        return g_alias_seat0;   // the control: a side-table index bug (seat 4 -> element 0)
    }
    return &g_wm_backup[seat - ffcc::players::kGcSeats];
}
void port_wm_backup_seats_reset(void) {
    for (auto& w : g_wm_backup) w = -1;
}
// CGameWork::GetNumPlayer's players 5-8 (game.h): those with a caravan member; 0 at max_players 4.
int port_wm_backup_extra_players(void) {
    if (ffcc::players::max() <= ffcc::players::kGcSeats) return 0;
    int n = 0;
    for (int32_t w : g_wm_backup) n += w >= 0;
    return n;
}

// The title's character select (wm_menu.cpp, TARGET_PC, only while the second JoyBus exists):
// WmWorldState's two copies of the party, m_originalBackupParams[4] (which 0) and m_backupParams[4]
// (which 1), players 5-8. The menu fills them from wmBackupParams when its world is made (loadData).
namespace {
int16_t g_wm_menu_party[2][kSide] = {{-1, -1, -1, -1}, {-1, -1, -1, -1}};
}
short* port_wm_menu_party_seat(int which, int seat) {
    static_assert(sizeof(short) == sizeof(int16_t), "WmWorldState's party words");
    ffcc::players::touch("wm_menu_party");
    return reinterpret_cast<short*>(&g_wm_menu_party[which & 1][seat - ffcc::players::kGcSeats]);
}

// Layer C1: CGame::m_partyObjArr[4] and m_scriptFoodBase[4], players 5-8 (game.h PortPartyObj,
// PortFoodBase; cleared with the game's own in CGame::clearWorkScript).
namespace {
CGPartyObj* g_party[kSide];
CCaravanWork* g_food[kSide];
}
CGPartyObj** port_party_seat(int seat) {
    ffcc::players::touch("party_obj");
    return &g_party[seat - ffcc::players::kGcSeats];
}
CCaravanWork** port_food_seat(int seat) {
    ffcc::players::touch("food_base");
    return &g_food[seat - ffcc::players::kGcSeats];
}
int* port_wm_backup_int(int seat) {
    static_assert(sizeof(int) == sizeof(int32_t), "wmBackupParams words");
    return reinterpret_cast<int*>(port_wm_backup_seat(seat));
}
void port_party_seats_clear(void) {
    for (int i = 0; i < kSide; ++i) {
        g_party[i] = nullptr;
        g_food[i] = nullptr;
    }
}

}  // extern "C"
