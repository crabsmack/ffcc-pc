// port/online/launcher_ui.h: the launcher's window (with an Online
// page like X-Men 2's). `ffcc.exe --launcher --plan FILE` shows it before the
// game: Dear ImGui (Aurora's pinned copy, MIT) on its own SDL3 window and SDL renderer, no Aurora, no
// disc read, closed before the game starts. The package's front door (port/launcher/launcher.cpp) runs
// it on a double-click (no game flags), reads the plan it wrote and starts the game with those flags,
// so the game itself never knows a launcher ran (X-Men 2's shape).
//
// Pages: Play (start the game alone) and Online: Host a game (up to 4 players, rollback: the only mode offered; the
// input delay, the UDP port, "ask my router"; HOST opens the room, port/online/room.h, and shows
// the code, what was measured about reaching this PC, the players in, a field for a player's reply
// code) or Join a game (first whose save: the host's, or a character of the player's own visits the host's village,
// its name from the player's save; then paste the code; the seat and the player count come from the host). The game
// starts a second after every seat is taken, or at the host's START NOW. With relays set (port/online/relays.h, or
// online.ini's relays=; none: nothing of this shows) the lobbies (port/online/gamelist.h): a host's "Show this
// game as a lobby" (on by default, kept) with a name and a password for it, and on the Join side "Show lobbies": each game's
// characters (port/online/portrait.h, from the player's own disc), those being played and those of another version grey, a
// version's name a link to its download page. Options:
// every row of the registry (port/options.h registry()), generated, grouped by heading, each with its
// values, its default (play's, tools/port/play.py's rule) and its one line; values needing a scripts mod
// the game can't find are offered disabled; the mods folder and the texture pack folder. Online the
// host's gameplay (controls-class) options go to every guest through the room's GO. GBA screens:
// the options that say how a GBA's screen shows over the game (gba_maps, gba_online, gba_screens, gba_stats, gba_bonus, gba_bonus_font, gba_map_place, overlay_scale, menu_view) with
// a preview of one screen; its art is the launcher's own, not the game's. Controls: each player's
// controller, buttons and keys (port/online/controls_page.h, its test commands and the report's "controls" there). The Play page names
// the logs folder in use (FFCC_USER_DIR_KIND, set by the front doors, says when it is the fallback)
// with buttons that open it. The Play page starts with "Your game": the disc the front door checked (FFCC_DISC),
// Verified, and Change... (as X-Men 2's). Then "Your save": single player's save
// (<user>/USA/Card A/01-GCCE-FFCC.gci) and "Import a save..." (SDL3's file picker; a typed path when no picker opens):
// a .gci, or a raw card image whose USA save is extracted (port/online/saveimport.h; a JP/EU or another game's file,
// a damaged one refused with the reason); a save already there is replaced only after the window asks (Replace /
// Keep mine), and kept beside it as 01-GCCE-FFCC.gci.<local time>.bak.
//
// "Update to 1.7": updater.h makes the newer release ready beside the package, the front door swaps the files
// (port/launcher/swap.h) and starts the new version. Without a front door, or in RecompLauncher, the button is as before it.
//
// The plan file: line 1 "start", "quit", "update" (the files are ready) or "disc" (the Play page's Change...: the front door
// shows its disc window again, then this window), then the game's flags, one per line (none: alone): the online
// flags, `--option NAME=VALUE` for every option not off, `--mods DIR` for a mods folder the player chose.
// Settings: <FFCC_USER_DIR>/online.ini (the last mode, players, port, code, ...); <FFCC_USER_DIR>/settings.ini
// `option.NAME=VALUE` (each choice that differs from the default) and `mods=DIR`, its other lines kept.
//
// Other entry points of ffcc.exe handled here (main.cpp calls launcher_entry first):
//   --joincode-selftest      the join codes' round trips and typo refusal (JSON on stdout)
//   --gamelist-selftest      the open list's signatures and encryption against the published vectors, junk refused (JSON)
//   --router-check [PORT]    one UPnP / NAT-PMP ask and one STUN query (room_router_check)
//
// Testing (no person): FFCC_LAUNCHER_TEST=FILE runs one command per frame (SDL_VIDEODRIVER=dummy works):
//   tab play|options|gba|controls|online|achievements, mode host|join, field players|netmode|delay|port|router|code|saves|online_card|
//   bring|visitor|visit_file|visit_stay|list_show|list_name VALUE
//   (saves off|village; bring 0|1 with visitor 1-8, visit_file newest|1-4 and visit_stay 0|1: the Join side's choice; online_card shared|separate: the Online page's Advanced checkbox),
//   option NAME VALUE|default, options-reset, mods DIR, scroll Y (the page's scroll, unscaled pixels),
//   code-from FILE [SECONDS] (waits for the file, then pastes its first line as the code), code-to FILE (the
//   host's code), reply-to FILE (a guest's reply code), reply-from FILE [SECONDS] (the host punches toward the
//   reply code in FILE), press play|host|join|start|cancel|quit|disc|update|update-cancel|update-now|list|report (list: "Show open games" / Refresh; report: the Play page's "Report a problem":
//   the zip of port/online/logbundle.h, its folder and a new GitHub issue; scripted, nothing is opened; the report's
//   "bundle": {"made", "ok", "path", "error", "bytes", "redacted", "files", "page" (the issue's address)};
//   FFCC_LOGBUNDLE_DIR the folder, FFCC_LOGBUNDLE_NOREDACT=1 the control),
//   import PATH (the rest of the line: the file as the picker would give it), confirm replace|keep (the import's
//   question: Replace / Keep mine), use-online-card (the Play page's "Use the online card's save..."),
//   FFCC_UPDATE_URL the release's JSON on a server of the test's (updater.h); a download page is only named in the report,
//   once FILE CMD... (CMD only the first time: FILE is made then; a window opened again by the front door),
//   list-join N (the Join button of the list's N-th game; a grey one has none),
//   wait open|guestsN|seated|go|error|news|updatedN|update-held|preview|searching|punched|listed|loaded|gamesN|joinable|file:PATH [SECONDS] (listed: a relay
//   took the host's post; news: a newer release is shown; updatedN: its update is N % ready; update-held: ready, a lobby is open; preview: the GBA page has its picture or won't; loaded, gamesN, joinable: the list came, holds N games, holds one of this version; holds the script; file:PATH until
//   PATH exists, e.g. another launcher's report; default 60 s, then the run ends "test_timeout"), shot FILE.bmp.
//   SECONDS 0 (wait, code-from, reply-from): no bound, the test harness's watch bounds the run.
// FFCC_LAUNCHER_JSON=FILE: at exit, {"result", "plan", "error", "local": [{"ip", "what"}] (this PC's addresses as
// the Online page has them), "host": {...}, "join": {...}, "frames", "shown": [the Options page's options as it
// last drew them], "options": {name: {"value", "default", "chosen", "mod_found", "heading"}}, "settings", "logs",
// "user_dir_kind", "host_options" (a guest's: the host's gameplay options from GO), "shared_shown" (a host's: the settings its
// page listed for every player), "save": {"state" (""|done|same|
// ask|kept|refused|failed), "why", "message", "source", "kind" (gci|raw), "path" (the save's), "backup", "mine",
// "current" (the save in use: 0 none, 1 a USA save, -1 unusable), "legacy" (the online card of earlier versions:
// 0 none, 1 another save, 2 the same), "legacy_line"}, "join_as": {"bring", "visitor", "stay", "staying",
// "why", "characters": [{"place", "name", "why"}]}, "list": {"relays", "show", "name", "posted", "asked", "answered", "why",
// "joined", "games": [{"name", "version", "players", "seats", "saves", "options", "open_for", "joinable"}]}, "online_card" (shared|separate),
// "news": {"on", "latest", "shown"}, "update": {"state" (""|working|ready|failed|cancelled), "percent", "version", "why", "detail",
// "page" (the download page opened instead)}, "release" (this version),
// "gba_preview": {"real" (the GBA page last showed the game's own picture, not its drawing), "why" (not: what was wrong), "rect": [x, y, w, h]}.
// FFCC_LAUNCHER_PHONE: the phone's layout on a PC (port/phone.h).
// FFCC_LAUNCHER_PLANT=import_flip (one byte of an imported save changed) and import_nobackup (a replaced save not
// kept): the planted controls of tools/p8/launcher_tests.py's saves part.
#pragma once

// argv holds one of the flags above: run it and return the process's exit code; else -1.
int launcher_entry(int argc, char** argv);
