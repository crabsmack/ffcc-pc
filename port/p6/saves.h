// port/p6/saves.h: an online session's saves.
// Everything here runs outside the
// simulation: before tick 0 (on the card every peer boots from, which R8 ships and the boot digest
// compares) and after a save is confirmed (on the player's own files). With FFCC_NET_SAVES off, R8 plays
// as before except that the session plays from a copy.
//
// R13, the session card. The run's card is a copy in FFCC_CARD_DIR (netcli: <user>/online/session), never
// the player's own file; FFCC_NET_CARD_HOME (netcli: the player's save, below; --online-card: the online card) is
// written only by its owner, from the session's confirmed saves: the host's in "off" and "visit", nobody's
// in "village" (the village file instead). A guest's own card is never written by a session.
// the user's one save for single player and online: netcli's default card and home are the
// player's single-player save, <user>/USA/Card A/01-GCCE-FFCC.gci (FFCC_NET_CARD_HOME the host's only): the
// session's raw card is built from it (port/runtime, savefile::card_from_gci), and a home that names a .gci gets
// the confirmed card's file as a .gci (write_home), after a copy of the .gci as it was is kept beside it before the
// session can write it (<name>.<local time>-online.bak, one per session that finds the save changed since the newest
// such copy, the newest 10 kept; no backup, no session). --online-card: the raw online card above, as before.
//
// R14, the shared village (FFCC_NET_SAVES=village, FFCC_NET_VILLAGE=ID|new|auto). A village is
// <online>/villages/<ID>.raw (a card image) + <ID>.json (its lineage: the port's 64-bit id, generation,
// head and parent hashes, every head it had). Before the card ships each guest sends the lineage of its
// copies and, when it names the village, its copy; the newest copy wins (an older one is adopted by
// whoever held it). A guest that holds the newest copy but didn't send it (it named no village) is asked
// for it before the card ships (an envelope with no card and "fetch=<seat>", answered with a second
// MEMCARD upload over the same connection); the copy plays only if it hashes to its lineage's head. Two
// copies that advanced apart (a fork) are refused before tick 0 and both kept (the host also keeps the
// other copy as <ID>.fork-<head>.raw when it came along), unless the host gives FFCC_NET_VILLAGE_RESOLVE=1
// (its line wins; a guest whose copy loses keeps it as such a backup). Every member writes each confirmed
// save to its own copy (the bytes are equal on every peer: the confirmed digests cover the card).
//
// R15, the visit (FFCC_NET_SAVES=visit). A guest's member (FFCC_NET_VISIT_SAVE: a .gci or a raw card,
// default the single-player <user>/USA/Card A/01-GCCE-FFCC.gci; _FILE: save 0-3 or newest; _MEMBER: 0-7)
// goes into the host's village save (FFCC_NET_VISIT_INTO: 0-3 or newest) as the game's own guest: the
// guest uploads its encoded save (0xA000 B), the host applies the game's checks and its copy
// (savefile::visit_out) and ships the card; each guest recomputes its own record and refuses before tick 0
// if the host's differs. At each confirmed save the guest journals its record (<online>/visit-journal.bin);
// when the visit ends (or at the next launch after a crash, recover()) it carries home what the visit gained
// (savefile::visit_return: artifacts, gil, items, equipment, letters, its event flags/words, food likes),
// written by its own PC from its own confirmed saves, once (the visit's done marker). The host's own card
// keeps no guest that leaves: its confirmed saves are written home with those removed (the game's return
// half) and the merge undone where the game never saved over it.
//
// Long visits: FFCC_NET_VISIT_STAY=1 on the guest (--visit-stay) keeps the character in the host's
// village after the session. At the first confirmed save its home record is marked away the game's way
// (savefile::mark_away: what the home game then shows is the game's own: the away marker, never in a
// party); the host's own card keeps it where the game saved it; the journal stays open. Every later visit
// session of that player continues it (the hello names the character and the village; the host finds it in
// its card, no merge, no save sent); a session without --visit-stay is its last, and the return (artifacts
// ... from v0, as it first left, to the last confirmed record) applies once at its end. The host's game
// deleting the character ends it (the guest comes home with its last confirmed gains); reviving it at home
// gives it up, as on the console (nothing comes home); `ffcc --saves-recover --visit-home` brings it home
// without a session.
//
// Each guest chooses for itself: FFCC_NET_VISIT_NONE=1 on a guest (--visit-none) brings no character. It plays one of
// the host's caravan from the same card, sends no save, keeps no journal and none of its files are read or written.
//
// Test switches: FFCC_NET_VISIT_PLANT=alter (the host alters one byte of a guest's record after the copy:
// that guest must refuse), FFCC_NET_VILLAGE_PLANT=badfetch (a guest's fetched copy has one byte flipped:
// the host must refuse it), FFCC_NET_SAVES_DIE (saves.cpp's die_if), FFCC_NET_SAVES_SELFTEST (see selftest()).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ffcc::saves {

// The character of this PC that stays in another player's village (a long visit between sessions), for the launcher:
// on = false when there is none
struct Staying {
    bool on = false;
    std::string name;
};
Staying staying(const std::string& online_dir);

// at net::init: "" or why the session can't start (a bad switch, a visit return still pending)
std::string init(int seat, int seats, uint32_t session_id, bool card_mounted);
bool on();   // village or visit
const char* mode_name();

// guest: the hello for the host (MEMCARD), built once
std::vector<uint8_t> guest_upload();
// host: one guest's hello; ready = every guest's arrived (always true with the modes off)
void host_upload(int seat, const uint8_t* p, size_t n);
bool host_ready();
// host: the card every peer boots from (img: in, the mounted image; out, the one to ship), the envelope's
// text in `meta`; returns a refusal ("" = play). With *fetch >= 0 (the shared village) nothing is
// decided yet: `meta` is a request for seat *fetch's copy (ship it in an envelope with no card, wait for that
// seat's answer through host_upload, then decide again)
std::string host_decide(std::vector<uint8_t>& img, std::string& meta, int* fetch = nullptr);
// guest: an envelope's text that asks for a copy, and this seat's answer to it (empty: not asked)
bool fetch_request(const std::string& meta);
std::vector<uint8_t> guest_fetch(const std::string& meta);
// the host's envelope: "FFCCSES1", the text, the packed card (empty with a refusal)
std::vector<uint8_t> envelope(const std::string& meta, const std::vector<uint8_t>& packed);
// guest: p/n the shipped blob; with an envelope, the text goes to `meta` and p/n become its packed card
bool open_envelope(const uint8_t*& p, size_t& n, std::string& meta);
// guest: the envelope (or its absence) against this seat's mode, and the host's refusal ("" = fine)
std::string guest_check(bool has_envelope, const std::string& meta);
// guest: the unpacked card (village: kept as this member's copy; visit: the record verified, the journal
// begun); "" = fine
std::string guest_settle(const std::string& meta, const std::vector<uint8_t>& img);

// every peer, each confirmed save (the card image as that save left it), in tick order
void on_confirmed(const std::vector<uint8_t>& img, uint32_t tick);
// at the session's end: a visitor's return
void finish();

// any launch (main.cpp, before the game): a visit return left pending by a crash; a line for the log
// ("" = nothing pending)
std::string recover(const std::string& online_dir);

// `ffcc.exe --saves-selftest CARD [OUT]`: the unit tests on decoded saves (the port's copy vs the game's
// Odekake, every category of the return, the overflow and letter caps, the journal's idempotence, the
// refusals); JSON to OUT (or stdout); 0 when all pass
int selftest(const char* card, const char* out);

}  // namespace ffcc::saves
