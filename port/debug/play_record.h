// port/debug/play_record.h: a playtest build's recording of a played run's inputs.
//
// FFCC_PLAY_RECORD=PATH: every input of the run goes to PATH as the game takes it, so what a player saw can be played
// again (tools/port/run.py --recording PATH) and become a test. The front door sets it, to logs/play-<time>.rec beside
// the run's log, only in a package made with `package.py --playtest` (its manifest.json says "playtest": true); any
// other package, and a run that is itself a replay, records nothing. An online session doesn't either: its log holds
// every seat's confirmed rows (port/p6/net.cpp, "NET rows"). FFCC_PLAY_RECORD=0 turns it off.
//
// Lines of text, each row's written before the game runs it, so a crash or a kill keeps every input up to it. The header:
//   ffcc-pc play recording 1
//   build VERSION
//   env NAME=VALUE    the FFCC_ switches the run had: the options (each is one), the GBA ports, ...
//   path NAME         a switch that names a file or a folder: only that it was set
//   card KIND SIZE SHA1   the save at the start (gci | raw), or `card none`: never the save itself
//   begin
// then, in the order they happened (numbers decimal):
//   S ROW FIELD CRC   about once a second (every 60 fields): the CRC-32 of the players' inputs as the game has them
//                     (`input`) in each row since the last S, this one too, then of this row's trace row (trace.h),
//                     its reported and producer columns as zeros (the GBAs' memories are in it: too slow for every row
//                     on a slow PC, cheap once a second)
//   P ROW PORT HEX    a controller port's pad changed: the first 11 bytes of its FFCCPAD1 record (runtime/replay.h); a
//                     port not named yet has no controller
//   C ROW PORT SLOT   a direct command requested (runtime/cmd_request.h)
//   G TICK CHAN KEYS  a GBA's keys set (port_gba_set_keys: its key bits, and Mog's 14-15)
//   E ROW REASON      the run ended by itself
// Nothing personal: no path, name or address.
#pragma once

#include <string>

struct PADStatus;

namespace ffcc::trace {
struct Row;
}

namespace ffcc::playrec {

// Before the game starts. card: the header's card line without its keyword.
void start(const std::string& card);
// At a row's hook: whether this row's digest is due (the row source then fills the whole row, else its inputs), and the row.
bool due();
void row(long long row, const trace::Row& r);
// The pads the game takes in this row (as the direct commands' bindings left them) and its requests (-1: none).
void inputs(long long row, const PADStatus* pads, const int* requests);
void finish(const char* reason);

}  // namespace ffcc::playrec
