// port/online/listing.h: a game that was shown in the open list (gamelist.h) stays there while it is played, for the others
// to see: its name, how many play, their characters' portraits and since when. Nobody can join it. The host's launcher
// leaves what the post says in <user>/online/listing.txt and starts the game with --listed; the game posts it from a
// thread of its own under a new key, again every 90 s, and withdraws it when it ends (a crash: gone after 4 minutes).
#pragma once
#include <string>
#include <vector>

#include "gamelist.h"

namespace ffcc::listing {

bool leave_note(const std::string& user, const gamelist::Post& p, const std::vector<std::string>& relays);   // the launcher's
void start(const std::string& user);   // the game's, once its session is set up: nothing without FFCC_NET_LISTED
void frame();                          // every presented frame; looks at the players once a second
void stop();                           // the game ends; gamelist::flush then waits for it

}  // namespace ffcc::listing
