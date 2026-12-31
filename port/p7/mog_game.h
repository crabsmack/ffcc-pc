// port/p7/mog_game.h: Mog in multiplayer, the game side (port/p7/mog.h; port/p7/mog_game.cpp). Included
// by game units inside TARGET_PC guards, after the game's own headers.
//
// PortIsMog(obj) is every single-player Mog check of the
// C++: in single mode exactly the original expression `m_menuStageMode != 0 && IsBattleStage()
// && obj->IsKindOf(0x6D) && obj's m_joybusCaravanId != 0`; in multiplayer with a Mog seat (the option on,
// port_mog_seat() >= 0) `IsBattleStage() && obj->IsKindOf(0x6D) && m_joybusCaravanId == the Mog seat`;
// else false without touching obj (the original's short circuit).
#pragma once

class CGObject;
class CGPartyObj;

extern "C" {
// The Mog seat now: -1 unless mog_multiplayer is on and the stage is multiplayer; else the first seat
// after the players (seats 0-3 whose wmBackupParams is a caravan member 0-7), -1 with 4 players
// (4 + Mog needs the seat tables, variant b, not built).
int port_mog_seat(void);
// The scripts' system value -0x20012 (cflat_r2system.cpp): port_mog_seat().
int port_mog_script_seat(void);
// GetNumPlayer (game.h): 1 when the Mog seat holds a party member (wmBackupParams >= 0), else 0.
int port_mog_counted(void);
// The scripts' system value -0x20013 (cflat_r2system.cpp): port_mog_counted() (0 under MG2's control).
int port_mog_script_counted(void);
// The leader's seat Mog follows: the player who last commanded him (if still bound), else 0.
int port_mog_leader_seat(void);
// The per-frame observer (port_frame_hook, after the seats'): status mog_* (mog_game.cpp).
void port_mog_observe(void);
// Mog's fur painted at a moogle house in multiplayer (chara_fur.cpp MogFurFrame,
// mesmenu.cpp's cursor): the pad the painting reads, 0 (the original's) unless mog_multiplayer is on in a
// multiplayer stage and a player's party object is in the paint mode (commandMode bit 8, the script's
// classControl(0, 8)): then that player's pad port. port_mog_fur_dpad: 1 when that pad has no stick (a
// GBA: the D-pad moves the cursor, pushed past the picture's edge it turns him), else 0.
int port_mog_fur_port(void);
int port_mog_fur_dpad(void);
}

bool PortIsMog(CGObject* obj);
// In multiplayer with a Mog seat: obj is that seat's party object (PortIsMog minus the single-mode half).
bool PortIsMogMulti(CGObject* obj);
// The leader Mog follows (Game.m_partyObjArr[0] unless the Mog seat says otherwise).
CGPartyObj* PortMogLeader();
// onFrameStat state 0 of a player (not Mog) in multiplayer with a Mog seat: the seat's Mog bits (a tap:
// take or give the chalice, unless this player carries it; hurry) as the original's X does for player 1.
void PortMogCommand(CGPartyObj* player);
// a player's report: Mog remembers five corners and 300 units of the way to the player (gpmCol, gpmCalcDist);
// past that he heads straight at them through walls, which on a catwalk's loop is the wrong way round. The original
// does the same (measured in Dolphin). With mog_path=remembered, in single player, he then walks the player's own
// steps until he has caught up. Called each frame after gpmCalcDist: may replace the direction and the distance.
void PortMogPath(CGPartyObj* mog, Vec* dir, float* dist);
// onDamaged / onAttacked: Mog's spell counters rise for this party member's hit (single mode: the
// original's; multiplayer with a Mog seat: the leader's hits, or everyone's with mog_spell_counters=all).
bool PortMogCountsHit(CGPartyObj* member);
// A monster's target choice: monsters never target Mog (the original's check, by PortIsMog).
bool PortIsMogForMonsters(CGObject* obj);
// The seat is Mog's (multiplayer with a Mog seat): the left-outs (radar deal, results, rings, HUD strips).
bool PortMogSeatIs(int seat);
// CGCharaObj::combi2 decided a fused spell (the observer, status mog_combi_log "row command seats mog":
// the combo's command, its casters' seats as a bit mask, 1 when Mog is one of them). A log only.
void PortMogCombi(int command, int count, CGPartyObj** casters);
