// port/p6/netcli.h: the online flags of a real session (X-Men 2's `--netplay` command line),
// turned into the FFCC_NET_* switches port/p6/net.cpp reads (net.h) plus what a real
// session needs that the test harness (tools/p6/net_tests.py) sets for its runs.
//
//   --netplay lan|hub        online (lan: 2 players, each the other's peer; hub: 3-8 players, seat 0
//                            relays every seat's traffic; a host who takes spectators gives hub at 2 too)
//   --seat N                 this player's seat, 0 = the host (player 1), then 1 .. M-1
//   --seats M                the number of players, 2-8 (every seat gives the same M). 5-8: max_players=8 is set (FFCC_MAX_PLAYERS=8; another value is
//                            refused), players 5-8 on GBA ports 5-8; every player needs the S2 scripts mod
//                            (a players8 folder in the mods folder: warned when missing; the seal refuses
//                            players whose mods differ)
//   --spectate               (held for a later release: refused unless FFCC_SPECTATORS=1, a tester's switch)
//                            no seat: follow the session of M players (--seats M, 2-7) from the
//                            host's relay (--netplay hub, --peer the host): recomp-net's observer, the players'
//                            confirmed rows only (no prediction, no episode, no input); the host's card as a
//                            guest's; it never saves; the session over (the players left) ends it cleanly
//   --spectators N the host's: the match's first tick waits until N spectators reached it (a
//                            spectator follows from tick 0; one that comes after it is refused, said on the host)
//   --bind HOST:PORT         the local UDP address (default 0.0.0.0:7000 for the host, 0.0.0.0:7001 for
//                            the others)
//   --peer HOST:PORT         the host's address (every seat but the host; lan's host may name the other)
//   --input-delay D          frames of input delay (default 2 with rollback, 4 with --lockstep)
//   --lockstep               a test tool, not on the player's surface (rollback is the only
//                            mode players see): delay-sync (recomp-net's lockstep: no
//                            rollback, no snapshot); every seat must give it, or none
//   --netplay-log PATH       the session's detailed log (else in the game's own log)
//   --session ID             the session id every seat must share (1..2^32-1; default 1): the launcher's
//                            room gives one at random (port/online/room.h), so packets of another session
//                            are refused (and logged, net.h)
//
// What it sets (each only when not already set, so a harness can override any of them):
//   FFCC_NET=1, FFCC_NET_SEAT, _SEATS, _BIND, _PEER, _TRANSPORT (lan|hub), _MODE (rollback|delay), _DELAY,
//   _KEYS=live (this PC's first controller and its keyboard drive this seat's GBA), _LOG,
//   _TIMELINE_EVERY=60 (a digest line a second, enough to name a fork afterwards), _RECORD_ROWS=1 (the session's
//   inputs, every confirmed tick's rows when they change) and _STATS_MS (net.cpp's 5 s);
//   FFCC_NET_ALLOW_REMOTE=1 when an address is not loopback (the user's own choice to go online; on
//   loopback the guard stays, as in the unattended tests);
//   FFCC_GBA_NATIVE=all (every peer runs every player's GBA natively, the minigame's program too; the
//   emulated one has no snapshot, Y5), FFCC_GBA_PORTS=1..M (a GBA on each player's port), FFCC_GX_PROCESSING=inline (no
//   Aurora thread reads MEM1 while a restore writes it), FFCC_RB_RANGES=<exe dir>/ffcc.ranges when the
//   package ships it (the section table's statics);
//   the card (the user's one save for single player and online): this PC's
//   single-player save <user>/USA/Card A/01-GCCE-FFCC.gci handed over as FFCC_CARD (port/runtime builds the
//   session's raw card from it, savefile::card_from_gci: card.py's build, the same bytes on every machine; a
//   blank card when there is no save yet); every seat plays from a copy in <user>/online/session
//   (FFCC_CARD_DIR), the host's image replaces every guest's copy before the game mounts it, and the
//   host's confirmed saves go back into its .gci (FFCC_NET_CARD_HOME = the .gci, the host only; the
//   confirmed card's file as a .gci, a dated backup <name>.<time>-online.bak beside it first, port/p6/saves.cpp);
//   a guest's save is only read. FFCC_NET_ONLINE_DIR=<user>/online.
//   The migration: a host with no single-player save whose online card <user>/MemoryCardA.USA.raw (the
//   card of earlier versions) holds a USA save adopts it first (copied to the .gci; the card stays as it was).
//   --online-card (advanced, off by default; the launcher's Online page, Advanced): the separate online card
//   <user>/MemoryCardA.USA.raw as before (a blank formatted one made when there is none; the host's confirmed
//   saves written back to it; the single-player save untouched).
//
// The online saves (port/p6/saves.h; every seat gives the same --saves):
//   --saves off|village|visit   off (default): the host's save (or --online-card's card), as above
//   --village ID|new            village: the shared village <user>/online/villages/ID (the host: an id or
//                               new; a guest: the host's id, or nothing to take whatever the host plays)
//   --village-resolve           village, the host: a fork goes on with the host's copy (others kept)
//   --visit-save PATH           visit, a guest: the save the character comes from (default the
//                               single-player <user>/USA/Card A/01-GCCE-FFCC.gci; a raw card too)
//   --visit-file N              visit, a guest: save 0-3 of it (default the newest)
//   --visit-member M            visit, a guest: the member 0-7 who visits (default 0)
//   --visit-into N              visit, the host: its save 0-3 the guests join (default the newest)
//   --visit-none                visit, a guest: brings no character (plays one of the host's caravan)
//   --visit-stay                visit, a guest: the character stays in the host's village after the session
//                               (a long visit: marked away at home; every later visit session
//                               continues it; the first one without --visit-stay brings it home at its end;
//                               `ffcc --saves-recover --visit-home` brings it home without a session)
#pragma once

#include <string>

namespace ffcc::netcli {

// Reads the flags; with --netplay, sets the environment as above and prints a "[netplay]" line.
// Returns "" (no --netplay, or set up) or why the flags can't make a session.
std::string apply(int argc, char** argv, const std::string& user_dir, const std::string& exe_dir);

// Release 1 holds spectators: --spectate and --spectators are refused unless FFCC_SPECTATORS=1
// (a tester's switch; tools/p6/net_tests.py and play.py --spectate set it). The code stays.
bool spectators_enabled();

}  // namespace ffcc::netcli
