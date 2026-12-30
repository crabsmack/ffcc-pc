// port/runtime/cmd_request.h: direct command buttons: the buttons and keys a player gives "Command 1" to
// "Command 8" on the launcher's Controls page (pad_defaults.h action(); none by default), and with the
// option `direct_commands` (port/options.h, controls class, off unless a run names it) the fixed ones below.
//
// What it does: a bound input asks for command-list slot k of a player; the game applies the
// request in CGPartyObj::command() (game/src/partyobj.cpp, TARGET_PC) under the game's own guards
// for scrolling (no command active, HP not 0, commandMode & 1, the player's GBA not in menu mode,
// not the Moogle's ring) as CCaravanWork::SetIdxCmdList(k), only for a slot the ring could select
// (k below the slot count, not inside a fused group in single player, Attack/Defend or a slot
// holding an item: GetNextCmdListIdx's rule). The A press that runs the command stays the game's:
// the binding also holds A while it is held, so a context command (pick up, talk) still wins and
// a held Attack charges, a held Defend lasts, a held spell shows its cursor. A request the game
// does not apply in that frame (a command active, an invalid slot) is dropped.
//
// The option's bindings (live and on a replayed raw pad): the C-stick's four directions past kStickThreshold
// (the dominant axis): up = slot 0 (Attack), right = slot 1 (Defend), down = slot 2, left = slot 3;
// keys 1-8 (player 1, live only) = slots 0-7. A request is made on the frame a binding becomes
// held (an edge); while held the pad's A is pressed and its C-stick reads centred. On a GBA port
// (multiplayer) the host controller's C-stick makes that player's request the same way here, and
// ffcc::gbapads holds the GBA's A key (binding()); the request lands on the GameCube's per-player
// index whatever the GBA (emulated or native) sends.
//
// The request is per-frame input (inputs alone travel); with the option on:
//   FFCC_CMD_RECORD=PATH   write every request made (FFCCCMD1, below) at exit
//   FFCC_PAD_RECORD=PATH   write every frame's pads as the bindings left them (FFCCPAD1, run.py's
//                          pad replay format: what PADRead returned, before the SDK's clamp) at exit
//   FFCC_CMD_REPLAY=PATH   the requests come from this file (FFCCCMD1) and no binding is applied
//                          (the pads are replayed as recorded, A already in them)
// FFCCCMD1, little-endian: char magic[8] "FFCCCMD1", u32 version 1, u32 events, then per event
// u32 row, u8 port (0-3), u8 slot (0-7), u16 0. Row = the trace row of the game frame (the row
// written at that frame's CPad::Frame; the pad replay's record index).
//   FFCC_CMD_LOG=PATH      a CSV: R,row,port,slot (a request made), A,row,port,slot (applied by the
//                          game), D,row,port,slot (dropped), and the game side's command-list lines
//                          (game_hud.cpp: L,row,port,num,index,slot items, extra)
//   FFCC_CMD_PLANT=wrong_slot   the C1 control: every applied request selects slot k+1 (wrapping
//                          over the slot count) instead of k
// Status: cmd_requests, cmd_applied, cmd_dropped, cmd_replay_events, cmd_plant.
#pragma once

#include <cstdint>

struct PADStatus;

// a session's requests are sealed inputs (port/p6/sim.h SimInputs.cmd): with sealed mode on (the
// session sets it), port_cmd_seal at every field boundary says which slot's button that player holds (-1 none);
// the field one goes down in makes the request of the next game frame, and the bindings and FFCC_CMD_REPLAY make none.
extern "C" void port_cmd_set_sealed_mode(int on);
extern "C" void port_cmd_seal(int port, int slot);
// The option gba_menu_close=map: when a player closes their GBA's menu, its screen goes back to the map (the original
// stays on the section last looked at). The GameCube sends the GBA its own "show this screen" message for it, so every
// machine must know each player's choice: online it travels in the seat's row, as the value kMapBack in the held command's
// place when no command is held (the last one seen stands while one is). port 0-7. Asked by CGPartyObj::menu().
extern "C" int port_gba_map_back(int port);

namespace ffcc::cmdreq {

constexpr int kMapBack = 8;           // port_cmd_seal's slot for "no command held, gba_menu_close=map"
constexpr int kStickThreshold = 64;   // of the C-stick's 127 (as gba_pads' control stick)

// Reads the option and the env (after options::init, before the game starts).
void init();
// At exit: the record files and the status counters.
void finish();
// The slot player `port`'s bindings select now (-1: none): the Controls page's, then the option's on
// the raw host pad (port 0 includes keys 1-8 when live).
int binding(const PADStatus& pad, int port);

// The game side's per-row observer (game_hud.cpp: the command-list log), called from
// port_cmd_input with the row and the log file (null when FFCC_CMD_LOG is unset).
using Observer = void (*)(long long row, void* log);
void set_observer(Observer observer);
// One line (no newline) into FFCC_CMD_LOG (the observer's output; nothing when it is unset).
void log_text(const char* line);

}  // namespace ffcc::cmdreq

extern "C" {
// CPad::Frame (game/src/pad.cpp, TARGET_PC), after the pads are read (replay or PADRead), before
// the SDK's clamp: this frame's requests; the bindings applied to the raw pads (A held, C-stick
// centred) unless the requests are replayed; the records.
void port_cmd_input(PADStatus* status);
// CGPartyObj::command(): this frame's request for controller port `port` (0-3), -1 if none.
int port_cmd_request(int port);
// CGPartyObj::command(): the slot the request may select (the planted control changes it).
int port_cmd_slot(int port, int slot, int num_slots);
// CGPartyObj::command(): the request was applied (SetIdxCmdList(slot)).
void port_cmd_applied(int port, int slot);
// CGPartyObj::command(): the game's ring could not select that slot (dropped).
void port_cmd_rejected(int port, int slot);
}
