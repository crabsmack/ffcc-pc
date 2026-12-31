// port/online/updater.h: the launcher's update, up to the swap. On a thread of its own, after the player's
// press: asks GitHub for the newest release, downloads its package for this system into memory, checks its size and SHA-256
// against GitHub's and every file against the new manifest.json, completes the files with blanked parts from the player's
// disc (refill.txt), and writes them into <package>/ffcc-update/new. The files are then swapped by the front door (port/launcher/swap.h),
// which starts this window with the plan "update" as its answer.
//
// ffcc-update holds only what the update put there. The folder is locked (ffcc-update/lock) while anything works in it.
// FFCC_UPDATE_URL (the tests'): the release's JSON from there, and downloads from that server alone.
#pragma once
#include <memory>
#include <string>

namespace ffcc::updater {

struct Status {
    enum State { WORKING, READY, FAILED, CANCELLED } state = WORKING;
    int percent = 0;
    std::string version;   // the release found
    std::string why;       // FAILED: a sentence for the player
    std::string detail;    // ... and for the log
    bool page = false;     // ... and only the download page helps
};

struct Job;
// mine: the release running ("1.6"); after: a cancelled one, which this waits for
std::shared_ptr<Job> start(const std::string& mine, const std::shared_ptr<Job>& after = nullptr);
Status status(const std::shared_ptr<Job>& job);
void cancel(const std::shared_ptr<Job>& job);
bool finished(const std::shared_ptr<Job>& job, int wait_ms);   // its thread has ended (and let go of the folder, unless READY)

// The window is on the screen: when the front door has just swapped the files, it keeps them from now on. False: it couldn't
// be told, so again in a moment.
bool came_up();

bool release_number(const std::string& name);                       // "1.2"; a build of ours has a commit's name instead
bool release_newer(const std::string& a, const std::string& b);     // 1.10 is newer than 1.9

}  // namespace ffcc::updater
