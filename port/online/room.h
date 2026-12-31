// port/online/room.h: the launcher's waiting room for a join code. The host opens
// its game's UDP port, asks its router to forward it, measures what it can about being reachable, and
// makes a code of its addresses; a guest tries every address in the code at once, takes the seat the
// host hands out and waits for the start. No server: the launchers talk on the game's own UDP port,
// then each starts its game with the same --netplay flags the command line takes (port/p6/netcli.h).
// From X-Men 2's platform/native/room.{h,cpp} (the author's other port, MIT), extended with the
// reachability report (a router's yes to UPnP is not reachability) and a reply code
// for punching through the host's NAT when its port can't be forwarded.
//
// Reaching the host: recomp-net's RNetHostPort (recomp_net/host_relay.h, already linked) asks the
// router to forward the port (UPnP IGD, then NAT-PMP; the mapping stays for the game), else asks a
// STUN server for the public mapping. When the router forwarded, the room asks STUN itself as well
// (one Binding request from the game's port, resent at most twice 0.5 s apart without an answer), so
// the page can compare the two outside addresses: a router whose outside address is private or
// shared (10/8, 172.16/12, 192.168/16, 100.64/10), or one the STUN server doesn't see, stands
// behind another NAT, and its forward can't be reached from the internet. Nothing proves reachability
// short of a packet from outside, and there is no echo server: the first guest's JOIN is the test, and
// the page says so ("nothing has arrived from outside yet" / "a guest's packet arrived from X").
//
// The wire (text, one datagram each; nonce = the guest's random id, the same for all its packets):
//   guest -> host   FFCCROOM1 JOIN <nonce> <version> <visitor|-> <face|-> <count> <ping|-> <name|->   every 250 ms to every address until seated,
//                                                        then every 500 ms to the host. visitor: the guest brings its
//                                                        own character, "<serial>.<random>" (hex: its save's identity)
//                                                        or "staying" (a character already in the host's village).
//                                                        face: that character's portrait (portrait.h), for the page
//                                                        count: this JOIN's number, which SEAT gives back: the guest times
//                                                        the way there and back by it; ping: that time so far, in ms;
//                                                        name: the character's, spaces as "_"
//                   FFCCROOM1 LEAVE <nonce>
//   host -> guest   FFCCROOM1 SEAT <nonce> <seat> <players> <here> <faces> <visiting> <count> <pings> <village> <names>   faces: the portraits of the players in, by seat;
//                                                        visiting: 0 or 1 for each, 1 for a character of the player's own;
//                                                        pings: each player's to the host in ms, "-,34,51";
//                                                        village: the name of the host's, spaces as "_" ("-" none);
//                                                        names: the players' characters' ("-" none), "Hans,-,Soap_Ma"
//                   FFCCROOM1 FULL <nonce> | VER <nonce> <host's version> | BYE <nonce>
//                   FFCCROOM1 GO <nonce> <seat> <seats> <session> <mode> <delay> [<saves> <village> [<options>]]
//                                                        the start (saves: off|village|visit; village: an id or -;
//                                                        options: the host's gameplay options, name=value,... or -)
//                                                        saves "off" goes out as "visit" when a guest brings a
//                                                        character: every game then takes the visit's card exchange
//                   FFCCROOM1 NOVISIT <nonce> <reason>   the visitor can't come: village | none | full | same
//                   FFCCROOM1 PUNCH <host nonce>         to a reply code's addresses, every 250 ms for
//                                                        60 s: the host's NAT then lets the guest in
// A guest that hears a PUNCH adds its source to the addresses it sends JOIN to. Seats go in arrival
// order (1, 2, 3), closing up when one leaves; a guest unheard for 5 s has left. The host repeats GO
// for 0.8 s, then closes its socket; its game binds the same port. A guest's game binds the port its
// room used (so the NAT mapping its JOINs made carries on) and dials the address the host answered from.
//
// The version both must share: a release's netplay version, "net-<N>" from its manifest.json (releases that
// play the same game share it: a new launcher look keeps the number); a test package's "ffcc-<commit>" (the commit it was built from);
// else (a development build) "exe-<FNV-1a 64 of ffcc.exe's bytes>".
//
// Env (tests): FFCC_ROOM_BIND=127.0.0.1 binds every room socket there and asks no router and no STUN
// server (the code's public address is RNET_HOST_RELAY_ENDPOINT's, when set); FFCC_ROOM_VERSION
// stands in for another build's version; FFCC_ROOM_STUN=HOST:PORT another STUN server ("" or 0:
// none); FFCC_ROOM_NO_LOCAL=1 leaves this PC's own addresses out of a code (the punch test).
#pragma once
#include <stdint.h>

#include <string>
#include <vector>

#include "joincode.h"

struct RoomHost;
struct RoomJoin;

struct RoomGuest {
    uint32_t nonce;
    int seat;            // 1.. (in arrival order)
    JoinAddr addr;       // where its JOIN came from (its NAT's mapping)
    JoinAddrKind via;    // the kind of that address
    bool visits = false; // brings a character of its own
    int face = -1;       // its portrait (portrait.h)
    int ping = -1;       // to the host and back, in ms; -1 not measured yet
    std::string name;    // of the character it brings ("" while it has picked none)
};

// What reached the room's socket: the first datagram from each address
struct RoomArrival {
    JoinAddr from;
    JoinAddrKind kind;
    double at_s;         // seconds after the room opened
    std::string what;    // "JOIN" | "LEAVE" | "STUN answer" | "not the room's protocol" | ...
};

struct RoomHostStatus {
    enum { OPENING, OPEN, STARTING, STARTED, FAILED } state;
    std::string stage;        // OPENING: what runs ("upnp", "nat-pmp", "stun", ...)
    std::string how;          // the router's answer: "upnp" | "nat-pmp" | "stun" (no router forwarded) | "env" | ""
    std::string router_ep;    // the forwarded endpoint the router gave ("a.b.c.d:port") or ""
    std::string router_detail;   // recomp-net's sentence
    std::string stun_server;  // "host:port" asked, "" when none
    std::string stun_ep;      // the public endpoint STUN saw, "" when it didn't answer / wasn't asked
    std::string stun_state;   // "not asked" | "asking" | "answered" | "no answer"
    bool behind = false;      // another NAT in front of the router
    std::string behind_why;
    std::string code;         // the join code (OPEN on)
    std::vector<JoinAddr> addrs;   // what the code holds
    std::vector<RoomGuest> guests;
    std::vector<RoomArrival> arrivals;
    int other_version = 0;    // guests of another version turned away
    int refused = 0;          // datagrams refused (another version, full, not the protocol)
    int outside_joins = 0;    // JOINs from internet addresses (the reachability proof)
    std::vector<JoinAddr> punching;   // reply-code addresses being punched toward
    int seats = 0;            // STARTING/STARTED: the seats the game starts with
    uint32_t session = 0;     // the session id every seat gets
    int face = -1;            // the host's own portrait
    std::string name;         // ... and that character's name ("" in a new village)
    std::string saves = "off";   // what GO says (RoomStart's, or "visit" when a guest brings a character)
    std::string why;          // FAILED: a sentence
    double opened_s = 0;
};

struct RoomStart {            // what the game starts with (the host's choice, sent in GO)
    std::string mode = "rollback";   // rollback | lockstep
    int delay = -1;                  // -1: the game's default (2 rollback, 4 lockstep)
    // port/p6/saves.h: the online saves, sent as two more GO words (a launcher without them
    // reads "off"): off | village | visit, and the shared village's id ("-" for none)
    std::string saves = "off";
    std::string village = "-";
    // the host's gameplay options (the controls class, "name=value,..." in registry order,
    // no spaces; "-" none), a tenth GO word: every guest's game starts with them (a launcher without it: its own)
    std::string options = "-";
    // What the host's save says about visitors, so a visit the games would refuse is refused in the room already:
    // the identity of the save they would join ("<serial>.<random>", "" when there is none) and its free places
    std::string village_name;   // of the save played in, for the guests' page
    std::string village_save;
    int free_places = 0;
    // The character of that save the host is likeliest to play (its last party's first): portrait and name
    int face = -1;
    std::string name;
};

// port: the game's UDP port; try_router 0 asks no router (STUN only). local: this PC's own addresses
// to put in the code (the launcher's list: its network's and a VPN's).
RoomHost* room_host_open(uint16_t port, int players, bool try_router, const std::vector<uint32_t>& local, const RoomStart& start);
void      room_host_pump(RoomHost* h);
void      room_host_status(const RoomHost* h, RoomHostStatus* out);
void      room_host_start(RoomHost* h);   // now, with whoever is in (at least one)
void      room_host_punch(RoomHost* h, const std::vector<JoinAddr>& to);   // a guest's reply code
void      room_host_close(RoomHost** h);  // tells the guests, closes the port

struct RoomJoinStatus {
    enum { SEARCHING, SEATED, GO, FAILED } state;
    JoinAddr host;        // SEATED/GO: the address that answered
    int seat = 0, players = 0, here = 0, seats = 0;   // seats: GO's
    uint32_t session = 0;
    std::string mode;     // GO's
    int delay = -1;
    std::string saves = "off", village = "-";   // GO's
    std::string options = "-";                  // GO's: the host's gameplay options
    uint16_t local_port = 0;   // the room's own port: the game binds it
    std::vector<int> faces;    // SEATED: the players in, by seat
    std::vector<std::string> names;   // ... their characters' names ("" for one that has picked none yet)
    std::string village_name;  // the host's village ("" not told)
    std::vector<int> pings;    // ... their pings to the host in ms (-1: the host, or not measured yet)
    std::string visiting;      // ... '1' for each who brings a character of its own
    std::string reply_code;    // the guest's own addresses ("FFR-..."): for the host's punch
    std::string stun_ep;       // this PC's public endpoint as STUN saw it
    double searching_s = 0;    // seconds looked for the host
    bool punched = false;      // a PUNCH from the host arrived
    std::string why;      // FAILED
};

// visitor: JOIN's word when this player brings a character ("" = plays in the host's save); face: that character's portrait
RoomJoin* room_join_open(const std::vector<JoinAddr>& addrs, const std::vector<uint32_t>& local, const std::string& visitor = "", int face = -1, const std::string& name = "");
void      room_join_pump(RoomJoin* j);
void      room_join_status(const RoomJoin* j, RoomJoinStatus* out);
void      room_join_close(RoomJoin** j);   // LEAVE (unless it went), closes

// `ffcc.exe --router-check [PORT]`: ask the router to forward PORT (7000) as a host would, and one STUN
// server for this PC's public mapping, print what each answered as one JSON line, remove the forward
// again. Exit 0 when the router forwards to the internet and nothing says another NAT is in front.
int room_router_check(int port);

std::string room_version();   // the version every launcher in a room must share (see above)
std::string room_release();   // the version as players see it: the release's name ("1.0", its manifest.json), else the commit's 8 digits
std::string room_build();     // for the logs and reports: the release and its commit
std::string room_package_commit();   // the package's commit (its manifest.json), 12 digits; "" for a development build
