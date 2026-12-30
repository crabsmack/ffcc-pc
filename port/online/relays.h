// port/online/relays.h: the public Nostr relays the open list of games uses (gamelist.h), one address a line, "wss://host".
// They are contacted only when a player shows a game or opens the list. A player's own choice replaces this one: "relays=" in
// <user>/online.ini, addresses separated by commas.
// Two or three are enough: a game is posted to every relay, and one that is down is skipped.
#pragma once

inline constexpr const char* kRelays[] = {
    "wss://relay.damus.io",
    "wss://relay.primal.net",
    "wss://nos.lol",
    nullptr,   // the end
};
