// port/p7/seats_chara.cpp: players 5-8's elements of CGCharaObj's per-player arrays
// (m_partyDistance/Delta/Angle/Rank[4], charaobj.h; port/p7/players.h;
// layer C1).
//
// Every character object (party, monsters, NPCs) measures its distance, delta and angle to each
// player and ranks the players by distance (CGCharaObj::onFramePreCalc, every frame); monsters pick
// their targets from those ranks. The object's layout stays the GameCube's (the arrays sit at 0x5D0..
// 0x62F, STATIC_ASSERTs), so with max_players 8 players 5-8's elements live here: one 96-byte record
// per object, keyed by its address, made on first use and dropped by the object's onCreate (a
// reused address starts empty) and onDestroy. With 4 nothing here runs (the accessors index the
// object's own arrays).
//
// The table is static data (the snapshot restores this file's statics with the rest: D5d), sized
// for far more live character objects than a stage holds; open addressing, linear probing, deletion
// by backward shift (no tombstones), so its content depends only on the objects' history.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "players.h"

struct PortCharaSeats;   // the game's view (charaobj.h): float[4], Vec[4], float[4], int[4]

namespace {

struct Rec {
    float distance[4];
    float delta[4][3];
    float angle[4];
    int32_t rank[4];
};
static_assert(sizeof(Rec) == 96, "charaobj.h PortCharaSeats");

constexpr int kCap = 4096;   // a power of two
uintptr_t g_key[kCap];       // the object's address; 0: empty
Rec g_rec[kCap];
int g_live;
uintptr_t g_last_key;         // the last lookup (the accessors ask for one object many times a frame)
int g_last_slot = -1;

uintptr_t key_of(const void* obj) {
    return reinterpret_cast<uintptr_t>(obj);
}

int home(uintptr_t k) {
    return static_cast<int>((static_cast<uint64_t>(k) >> 4) * 0x9E3779B97F4A7C15ull >> 52) & (kCap - 1);
}

int find(uintptr_t k) {
    for (int i = home(k), n = 0; n < kCap; i = (i + 1) & (kCap - 1), ++n) {
        if (g_key[i] == k) return i;
        if (g_key[i] == 0) return -1;
    }
    return -1;
}

}  // namespace

extern "C" {

PortCharaSeats* port_chara_seats(const void* obj) {
    const uintptr_t k = key_of(obj);
    if (g_last_slot >= 0 && g_last_key == k) return reinterpret_cast<PortCharaSeats*>(&g_rec[g_last_slot]);
    ffcc::players::touch("chara_seats");
    int s = find(k);
    if (s < 0) {
        if (g_live >= kCap * 3 / 4) {
            std::fprintf(stderr, "seats_chara: more than %d live character objects\n", kCap * 3 / 4);
            std::abort();
        }
        s = home(k);
        while (g_key[s] != 0) s = (s + 1) & (kCap - 1);
        g_key[s] = k;
        std::memset(&g_rec[s], 0, sizeof g_rec[s]);
        ++g_live;
    }
    g_last_key = k;
    g_last_slot = s;
    return reinterpret_cast<PortCharaSeats*>(&g_rec[s]);
}

void port_chara_seats_release(const void* obj) {
    if (ffcc::players::max() <= ffcc::players::kGcSeats) return;
    const uintptr_t k = key_of(obj);
    int i = find(k);
    if (i < 0) return;
    g_last_slot = -1;
    --g_live;
    // backward-shift deletion: move later members of the probe run into the hole
    for (int j = (i + 1) & (kCap - 1);; j = (j + 1) & (kCap - 1)) {
        if (g_key[j] == 0) break;
        const int h = home(g_key[j]);
        // j's home is cyclically in (i, j]: it stays
        if (i <= j ? (i < h && h <= j) : (i < h || h <= j)) continue;
        g_key[i] = g_key[j];
        g_rec[i] = g_rec[j];
        i = j;
    }
    g_key[i] = 0;
}

}  // extern "C"
