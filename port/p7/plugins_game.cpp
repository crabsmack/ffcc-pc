// port/p7/plugins_game.cpp: the mod API's game-state reads and writes (port/p7/plugins.h
// set_player_source), compiled with the game's flags and headers (tools/port/build.py GAME_FLAG_PORT)
// and linked only into ffcc.exe (SKELETON_SKIP). A party member is Game.m_scriptFoodBase[i] (its
// CCaravanWork: what the trace's party rows read, port/runtime/game_rows.cpp).
#include "ffcc/game.h"
#include "ffcc/gobjwork.h"

// No host C++ library headers here (the game's flags put MSL's first): plugins.h's declaration
// repeated (int32_t is int on this ABI)
namespace ffcc::plugins {
using PlayerFn = int (*)(int player, unsigned what, int* get, const int* set);
void set_player_source(PlayerFn fn);
}  // namespace ffcc::plugins

namespace {

constexpr int kAbsent = -4;   // FFCC_MOD_E_ABSENT (port/mods/ffcc_mod.h)

int player(int i, unsigned what, int* get, const int* set) {
    CCaravanWork* w = Game.m_scriptFoodBase[i];
    if (!w) return kAbsent;
    switch (what) {
    case 0:   // FFCC_PLAYER_HP
        if (get) *get = w->m_hp;
        if (set) w->m_hp = static_cast<unsigned short>(*set);
        return 0;
    case 1:   // FFCC_PLAYER_MAXHP
        if (get) *get = w->m_maxHp;
        if (set) w->m_maxHp = static_cast<unsigned short>(*set);
        return 0;
    case 2:   // FFCC_PLAYER_GIL
        if (get) *get = w->m_gil;
        if (set) w->m_gil = *set;
        return 0;
    default:
        return kAbsent;
    }
}

struct Register {
    Register() { ffcc::plugins::set_player_source(&player); }
} s_register;

}  // namespace
