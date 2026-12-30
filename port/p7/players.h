// port/p7/players.h: up to 8 players: the per-player
// tables doubled, the camera and the chalice
// circle scaled. Off by default, with
// everything at 4 unchanged; it works online.
//
// The option is the registry row `max_players` (port/options.cpp: values 4|8, off 4, class controls,
// so the session seal carries it with the controls class). With 4 nothing about the run changes.
//
// The design: every 4-player structure keeps the GameCube layout (CGame, GbaQue,
// JoyBus, CGCharaObj live in MEM1 at the layout gate's offsets), so players 5-8 live in side tables in
// port memory, reached through seat(): seats 0-3 are the GameCube array's own elements, seats 4-7 a
// side table of the same element type. Game code reaches them only inside TARGET_PC guards (the
// upstream decomp is never edited in place). A side-table element touched while max() is 4 is a bug
// (the "side tables unused" half of D5a): counted in status players_side_touch_at_4 and reported.
//
// Status (every run): players_max (4|8); with 8, players_side_touch {table: 1} for each side table
// reached at least once (once per table: the counting stays off the hot paths).
#pragma once

#include <cstddef>

namespace ffcc::players {

constexpr int kGcSeats = 4;    // the GameCube's 4 ports and every [4] array of its layout
constexpr int kMaxSeats = 8;   // the target

// Reads the option (after ffcc::options::init); reports players_max.
void init();
// 4, or 8 with max_players=8.
int max();

// A side table: players 5-8's elements of one GameCube [4] array (zeroed at start, as BSS).
template <class T>
struct Side {
    T v[kMaxSeats - kGcSeats]{};
};

// Counts one access to a side-table element (seat >= 4) under the table's name.
void touch(const char* table);

// Seat i's element: the GameCube array's for 0-3, the side table's for 4-7.
template <class T, std::size_t N>
inline T& seat(T (&gc)[N], Side<T>& side, int i, const char* table) {
    static_assert(N == kGcSeats, "a per-player array of the GameCube layout");
    if (i < kGcSeats) return gc[i];
    touch(table);
    return side.v[i - kGcSeats];
}

}  // namespace ffcc::players

// For game code (TARGET_PC guards): the run's player maximum, 4 or 8.
extern "C" int port_max_players(void);
