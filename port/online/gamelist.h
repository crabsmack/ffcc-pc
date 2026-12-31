// port/online/gamelist.h: the open list of games. A host's launcher can show its waiting room in it; the others see the
// games and join with one press. No server of ours: the posts go through public Nostr relays (relays.h), message boards
// that keep a signed post and pass on messages; the game itself then runs between the players as with a pasted code.
//
// The posts (NIP-01 events; every key is made for one opening and forgotten):
//   the game   kind 13772 (replaceable: a relay keeps one per key, so one per room), tags ["t","ffcc-pc-game"] and
//              ["expiration", now + 240] (NIP-40), content {"v":1,"name","version","players","seats","since","saves",
//              "options","release" (the version's name, to show),
//              "faces" (the players' portraits, portrait.h: the host's first)[,"lock":1: it wants a password]}:
//              no address, nothing about the PC. Posted again every 90 s and, at most every 5 s, on a change; when the
//              room starts, fills up or closes, replaced by one with "open":0
//              A game being played is listed the same way with the tag "ffcc-pc-playing" (listing.h): to see, not to join
//   the swap   kind 23772 (ephemeral: passed on, not kept), tag ["p", the other key], content encrypted for that key
//              (NIP-44): guest {"ask":version[,"pass":the password]}, host {"code":"FFC-..."} or
//              {"no":"full"|"version"|"password"}, then the guest's
//              {"reply":"FFR-..."}, which the host's room sends toward (room.h's punch)
// A host answers every guest with the same version: whoever joins from the list learns the host's address, as from a
// pasted code. The relays see both sides' addresses, as any web server does.
//
// What a relay sends is anyone's text: sizes and counts are bounded, an event's id and signature are checked, names lose
// everything but plain letters, and junk is dropped without a word.
//
// Everything runs on a thread of its own; no call here waits on the network.
#pragma once
#include <memory>
#include <string>
#include <vector>

namespace ffcc::gamelist {

// The relays in use: FFCC_RELAYS (the tests), else chosen (online.ini's), else relays.h. At most 5; bad addresses left out.
std::vector<std::string> relays(const std::string& chosen);

std::string clean_name(const std::string& s);   // letters a player can type, 26 at most; "" when nothing is left

struct Links {   // the connections, for the page
    int total = 0, open = 0, waiting = 0;   // waiting: still connecting
    std::string why;                        // the last failure
};

struct Post {
    std::string name, version;
    std::string release;          // the version's name, to show
    std::string saves = "own";    // own | village
    std::string options = "-";    // the host's gameplay options, "name=value,..."
    int players = 1, seats = 2;   // in the room, and wanted
    bool open = false;            // shown to others
    bool playing = false;         // the game is on: listed, never joined
    std::vector<int> faces;       // the players' portraits, the host's first
    std::string pass;             // the password a guest must send ("" none); the post only says that there is one
    std::string code;             // the room's join code: only for a guest who asks, encrypted
};
struct HostStatus {
    Links links;
    int posted = 0;     // relays that took the last post
    int asked = 0, answered = 0;
    int wrong = 0;      // asked with a wrong password
};
class Host {
public:
    virtual ~Host() = default;
    virtual void set(const Post& p) = 0;                      // every frame: posts what changed
    virtual HostStatus status() = 0;
    virtual std::vector<std::string> take_replies() = 0;      // the guests' reply codes since the last call
    virtual void close() = 0;                                 // withdraws the post; returns at once
};
std::shared_ptr<Host> host_open(const std::vector<std::string>& relays);

struct Game {
    std::string id;       // its key
    std::string name, version, release, saves, options;
    int players = 0, seats = 0;
    bool playing = false, locked = false;
    std::vector<int> faces;
    long long since = 0;  // unix time the room opened, or the game began
};
struct JoinStep {
    enum { NONE, ASKING, CODE, FAILED } state = NONE;
    std::string id, code, why;
    bool password = false;   // FAILED: for want of the right password
};
class List {
public:
    virtual ~List() = default;
    virtual std::vector<Game> games() = 0;       // the ones to join first, then those being played, then other versions'
    virtual Links links() = 0;
    virtual bool loading() = 0;                  // no relay has sent its whole list yet
    virtual void ask(const std::string& id, const std::string& pass) = 0; // that host's join code; step() has the answer
    virtual void cancel() = 0;
    virtual JoinStep step() = 0;
    virtual void reply(const std::string& code) = 0;   // this player's reply code, to the host asked
    virtual void close() = 0;
};
std::shared_ptr<List> list_open(const std::vector<std::string>& relays, const std::string& version);

void flush(int ms);   // at the end of the program: waits up to ms for posts being withdrawn

// `ffcc.exe --gamelist-selftest`: the crypto's published vectors, the parser on junk; one JSON line, exit 0 when ok
int selftest();

}  // namespace ffcc::gamelist
