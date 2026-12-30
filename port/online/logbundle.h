// port/online/logbundle.h: the zip that "Report a problem" on the launcher's Play page saves: one
// file with a run's logs, for a player to put in a report.
//
// What goes in (from the user dir): logs/launcher.log, logs/launcher-ui.log, the newest `keep` game logs
// (logs/ffcc-<time>.log: an online session's NET lines are there: its stats every 5 s, its recorded rows, its stalls
// and desyncs, port/p6/net.cpp) and crash reports (logs/crash-<time>.json), a playtest build's newest recording of a
// run's inputs (logs/play-<time>.rec, port/debug/play_record.h), settings.ini (the options chosen), and
// MANIFEST.txt (what is inside, the build, what was taken out). Nothing else: no save, card, online.ini (it holds the
// last join code) or anything outside the user dir.
// What is taken out of every text before it goes in (redact()): every path's folders, whatever they are (the file keeps
// its name: "<folder>/game.iso"; the user dir, the package and the home folder as "<user>", "<package>", "<home>"; either
// slash, any case, and as a JSON string escapes them), this PC's user and computer names as words ("<name>", "<pc>"),
// every IPv4 and IPv6 address but loopback and 0.0.0.0 (as "ip1", "ip2", ... the same address the same token in one
// bundle; its port kept), hardware addresses ("hw3"), join and reply codes (FFC-... / FFR-... as "FFC-<code>") and the
// RetroAchievements account (its token, its name, and the names rcheevos logged: "<account>"). In doubt too much goes.
// Relative names ("dvd/gba/x.mcd") stay. The path rule is the Genesis ports'.
// The zip: stored (no compression: any unzipper, Windows' own included, opens it), <dir>/ffcc-logs-<time>.zip, where
// dir is the package's folder (beside the program), or the user dir when that can't be written.
#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace ffcc::logbundle {

struct Redactions {
    std::vector<std::pair<std::string, std::string>> paths;   // (a path, its token), longest first when applied
    std::vector<std::pair<std::string, std::string>> words;   // (a name, its token), whole words only
    std::map<std::string, std::string> ips;                   // the addresses met so far and their tokens
    int count = 0;                                            // replacements made
    bool off = false;                                         // nothing taken out (the check's control)
};

// The text with everything above replaced.
std::string redact(const std::string& text, Redactions& r);

struct Result {
    bool ok = false;
    std::string path;                 // the zip
    std::string error;
    std::vector<std::string> files;   // the names inside
    long long bytes = 0;              // the zip's size
    int redacted = 0;                 // replacements made
};

// The bundle of the user dir's logs (keep: the newest game logs and crash reports), written into out_dirs' first
// writable folder as ffcc-logs-<stamp>.zip. version: the build (room_version()).
Result make(const std::string& user_dir, const std::vector<std::string>& out_dirs, const std::string& stamp,
            const std::string& version, Redactions& r, int keep = 3);

// The stored zip of (name, bytes) entries, written to `path` (true on success).
bool write_zip(const std::string& path, const std::vector<std::pair<std::string, std::string>>& entries);

}  // namespace ffcc::logbundle
