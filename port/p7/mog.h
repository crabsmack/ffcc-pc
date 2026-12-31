// port/p7/mog.h: Mog
// in
// multiplayer.
//
// In single player Mog is party member 2: a CGPartyObj in party seat 1 (work 8, character 915), told
// apart everywhere by "single mode, a battle stage, a party object, seat != 0". With the option
// `mog_multiplayer` on, a multiplayer stage gets him too, in **the Mog seat**: the first seat after
// the players (2-3 players: seat 2-3, the GameCube's own arrays; 4 players: none).
// The scripts put him there (the script mod built by tools/p7/mog_s2.py, loaded only with the
// option: INIT_PARTY sets the seat's wmBackupParams to work 8 and its party entry to 915; the party
// class's start takes the partner branch for that seat; party_cnt leaves him out), and the C++ treats
// the seat's party object as single player treats seat 1 (port_is_mog in mog_game.h).
//
// With the option off nothing changes: no mod is loaded (tools pass none), the Mog seat is -1, the
// predicate is the original expression, and no input bit is ever set. Single player stays as it is with
// the option on too (the predicate keeps "seat != 0 in single mode").
//
// The input (the defaults): each seat's netplay row has two bits for him, bit 14
// "Mog: take or give the chalice" (one tap) and bit 15 "Mog: hurry" (held). Every source of a seat's
// GBA keys may carry them in bits 14-15 of its 16-bit key word: the host pad offline (gba_pads.cpp: the
// pad's X, single player's Mog button, pad_bits() below), each peer's own pad online (port/p6/net.cpp's row), a replayed key event
// (FFCCGBK1's u16) and the test driver's `gbakeys`. They reach the game through port_gba_set_keys
// (port/sdk/gba.cpp), which hands them to port_mog_keys and keeps them away from the GBA core. A tap is
// latched on its rising edge until the next game frame takes it; hurry is the bit's state.
//
// Status (with the option on): mog_multiplayer "on", mog_seat_log, mog_inputs {tap, hurry}, the
// observer's lines (mog_game.cpp).
#pragma once

#ifdef __cplusplus
#include <cstdint>
extern "C" {
#endif

// 1 with mog_multiplayer=on (after ffcc::mog::init).
int port_mog_option(void);
// The observer runs (mog_game.cpp): the option on, or FFCC_MOG_OBSERVE=1 (an off run's reference: the
// monsters' max HP, the map log).
int port_mog_observing(void);
// 1 with mog_spell_counters=all (Mog's spell counters rise on every player's hits; default: the leader's).
int port_mog_counters_all(void);
// 1 with mog_path=remembered (PortMogPath, mog_game.h).
int port_mog_path_option(void);
// port_gba_set_keys: seat `chan`'s key word as applied (bits 14-15: the Mog bits). Ignored with the
// option off.
void port_mog_keys(int chan, unsigned short keys);
// The game (once per game frame, mog_game.cpp): seat's tap taken (1 once per tap), its hurry state.
int port_mog_take_tap(int seat);
int port_mog_hurry(int seat);
// The frame boundary (port_frame_hook): taps not taken by the frame that followed them are dropped.
void port_mog_frame_end(void);
// The planted controls (FFCC_MOG_PLANT): "accept_carrier" (a tap from the chalice's carrier is
// accepted, MG4's), "count" (the scripts count Mog as a player: their monster set, MG2's), "seat1" (the
// predicate names seat 1 in multiplayer, MG0's). 0 none.
int port_mog_plant(const char* name);
// mog_game.cpp's totals, written into the status at exit (ffcc::mog::finish).
void port_mog_set_flush(void (*fn)(void));
// The status for mog_game.cpp (game flags: no host headers there).
void port_mog_status_set(const char* key, long long v);
void port_mog_status_count(const char* key, const char* name, long long d);
void port_mog_status_push(const char* key, const char* item);

#ifdef __cplusplus
}

struct PADStatus;

namespace ffcc::mog {

constexpr uint16_t kTapBit = 0x4000;     // row bit 14: "Mog: take or give the chalice" (one tap)
constexpr uint16_t kHurryBit = 0x8000;   // row bit 15: "Mog: hurry" (held)
constexpr uint16_t kBits = kTapBit | kHurryBit;
constexpr int kHoldFrames = 10;          // the original's tap/hold split (partyobj.cpp onFrameStat)
constexpr int kTapFrames = 30;           // a tap waits this many game frames for its player's free state

void init();     // after options::init
bool on();
// The host pad's Mog button for controller port `port` (0-3) as row bits (live sources: gba_pads'
// sample_rows): the pad's X; released within kHoldFrames samples = a tap (bit 14 for
// one sample), held kHoldFrames or more = hurry (bit 15 while held). 0 with the option off.
uint16_t pad_bits(int port, const PADStatus& pad);
void finish();   // at exit: status

}  // namespace ffcc::mog
#endif
