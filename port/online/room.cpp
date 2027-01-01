// port/online/room.cpp: the launcher's waiting room for a join code (see room.h). From X-Men 2's
// platform/native/room.cpp (the author's other port, MIT), extended with the reachability report, the
// reply code's punch and the build version from the package's manifest.
#define _CRT_SECURE_NO_WARNINGS
#include "room.h"

#include "portrait.h"
namespace portrait = ffcc::portrait;

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <chrono>
#include <random>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
typedef SOCKET sock_t;
#define SOCK_BAD INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../compat/linux/android_app.h"
typedef int sock_t;
#define SOCK_BAD (-1)
#endif

extern "C" {
#include "recomp_net/host_relay.h"
}

namespace {

#define MAGIC "FFCCROOM1 "
constexpr const char* kStunDefault = "stun.l.google.com:19302";   // recomp-net's default too

double now_s() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

const char* env(const char* n) {
    const char* v = getenv(n);
    return v && *v ? v : nullptr;
}

void say(const char* fmt, const std::string& a = "", const std::string& b = "") {
    fprintf(stderr, "[room] ");
    fprintf(stderr, fmt, a.c_str(), b.c_str());
    fprintf(stderr, "\n");
    fflush(stderr);
}

void sock_close(sock_t* s) {
    if (*s == SOCK_BAD) return;
#ifdef _WIN32
    closesocket(*s);
#else
    close(*s);
#endif
    *s = SOCK_BAD;
}

// FFCC_ROOM_BIND=127.0.0.1 (the tests): the room's sockets on that address only, and no router or STUN
// server asked
uint32_t bind_ip() {
    const char* b = env("FFCC_ROOM_BIND");
    std::vector<JoinAddr> v;
    std::string why;
    return b && joincode_decode(b, 1, &v, &why) ? v[0].ip : INADDR_ANY;
}

void net_up() {
#ifdef _WIN32
    static bool up = false;
    if (!up) {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
        up = true;
    }
#endif
}

// a non-blocking UDP socket on port (0: any); *bound gets the port it has
sock_t sock_open(uint16_t port, uint16_t* bound = nullptr) {
    net_up();
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == SOCK_BAD) return s;
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(bind_ip());
    if (bind(s, (sockaddr*)&a, sizeof a) != 0) {
        sock_close(&s);
        return s;
    }
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    BOOL no = FALSE;   // a "port unreachable" from a dead address in the code isn't an error on the next read
    DWORD got = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &no, sizeof no, nullptr, 0, &got, nullptr, nullptr);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
    if (bound) {
        sockaddr_in b = {};
        socklen_t bl = sizeof b;
        getsockname(s, (sockaddr*)&b, &bl);
        *bound = ntohs(b.sin_port);
    }
    return s;
}

void send_raw(sock_t s, const JoinAddr& to, const void* data, size_t n) {
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(to.port);
    a.sin_addr.s_addr = htonl(to.ip);
    sendto(s, (const char*)data, (int)n, 0, (sockaddr*)&a, sizeof a);
}
void send_to(sock_t s, const JoinAddr& to, const std::string& msg) { send_raw(s, to, msg.data(), msg.size()); }

// the next datagram: true and either the room's words (after the magic) or, for anything else, the raw
// bytes in *raw (words empty); false when none is waiting
bool recv_from(sock_t s, JoinAddr* from, std::vector<std::string>* words, std::vector<uint8_t>* raw) {
    for (int tries = 0; tries < 64; tries++) {
        char buf[600];
        sockaddr_in a = {};
        socklen_t al = sizeof a;
        int n = (int)recvfrom(s, buf, sizeof buf - 1, 0, (sockaddr*)&a, &al);
        if (n < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAECONNRESET) continue;
#endif
            return false;
        }
        from->ip = ntohl(a.sin_addr.s_addr);
        from->port = ntohs(a.sin_port);
        words->clear();
        raw->assign((uint8_t*)buf, (uint8_t*)buf + n);
        buf[n] = 0;
        if (n > (int)strlen(MAGIC) && !memcmp(buf, MAGIC, strlen(MAGIC))) {
            for (char* p = buf + strlen(MAGIC); *p;) {
                while (*p == ' ') p++;
                char* e = p;
                while (*e && *e != ' ') e++;
                if (e > p) words->emplace_back(p, e - p);
                p = e;
            }
        }
        return true;
    }
    return false;
}

bool parse_ep(const std::string& t, JoinAddr* out) {
    std::vector<JoinAddr> v;
    std::string why;
    if (t.empty() || !joincode_decode(t, 0, &v, &why) || v.size() != 1) return false;
    *out = v[0];
    return true;
}

bool same(const JoinAddr& a, const JoinAddr& b) { return a.ip == b.ip && a.port == b.port; }

// a private or shared (carrier-grade NAT) outside address: another NAT stands in front
bool not_public(uint32_t ip) {
    return (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8 || (ip >> 22) == (100u << 2 | 1) ||
           (ip >> 24) == 127 || (ip >> 16) == 0xA9FE || ip == 0;
}

// --- STUN (RFC 5389 Binding, one request resent at most twice) ---------------------------------------
struct Stun {
    std::string server;      // "host:port" ("" = none)
    JoinAddr to = {0, 0};
    uint8_t txid[12] = {};
    int sent = 0;
    double next = 0;
    std::string state = "not asked";   // asking | answered | no answer
    std::string ep;          // the answer
};

std::string stun_server_name() {
    const char* e = getenv("FFCC_ROOM_STUN");
    if (e) return (!*e || !strcmp(e, "0")) ? "" : e;
    return kStunDefault;
}

bool resolve(const std::string& hostport, JoinAddr* out) {
    const size_t c = hostport.rfind(':');
    if (c == std::string::npos) return false;
    const std::string host = hostport.substr(0, c), port = hostport.substr(c + 1);
    if (parse_ep(hostport, out)) return true;
    net_up();
    addrinfo hints = {}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) return false;
    const sockaddr_in* a = (const sockaddr_in*)res->ai_addr;
    out->ip = ntohl(a->sin_addr.s_addr);
    out->port = ntohs(a->sin_port);
    freeaddrinfo(res);
    return true;
}

void stun_begin(Stun* st) {
    st->server = stun_server_name();
    if (st->server.empty() || bind_ip() != INADDR_ANY) {
        st->state = "not asked";
        st->server.clear();
        return;
    }
    if (!resolve(st->server, &st->to)) {
        st->state = "no answer";
        say("STUN: can't resolve %s", st->server);
        return;
    }
    std::random_device rd;
    for (uint8_t& b : st->txid) b = (uint8_t)rd();
    st->state = "asking";
    st->sent = 0;
    st->next = 0;
}

void stun_pump(Stun* st, sock_t s) {
    if (st->state != "asking") return;
    const double t = now_s();
    if (t < st->next) return;
    if (st->sent >= 3) {
        st->state = "no answer";
        say("STUN: %s didn't answer", st->server);
        return;
    }
    uint8_t req[20] = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
    memcpy(req + 8, st->txid, 12);
    send_raw(s, st->to, req, sizeof req);
    st->sent++;
    st->next = t + 0.5;
}

// a Binding success response to our request: true and st->ep
bool stun_take(Stun* st, const JoinAddr& from, const std::vector<uint8_t>& b) {
    if (st->state != "asking" || !same(from, st->to) || b.size() < 20) return false;
    if (b[0] != 0x01 || b[1] != 0x01 || memcmp(&b[8], st->txid, 12) || b[4] != 0x21 || b[5] != 0x12 || b[6] != 0xA4 || b[7] != 0x42)
        return false;
    const size_t len = size_t(b[2]) << 8 | b[3];
    size_t p = 20;
    uint32_t ip = 0;
    uint16_t port = 0;
    bool got = false;
    while (p + 4 <= 20 + len && p + 4 <= b.size()) {
        const unsigned type = unsigned(b[p]) << 8 | b[p + 1], alen = unsigned(b[p + 2]) << 8 | b[p + 3];
        if (p + 4 + alen > b.size()) break;
        const uint8_t* v = &b[p + 4];
        if ((type == 0x0020 || (type == 0x0001 && !got)) && alen >= 8 && v[1] == 0x01) {
            port = uint16_t(v[2] << 8 | v[3]);
            ip = uint32_t(v[4]) << 24 | uint32_t(v[5]) << 16 | uint32_t(v[6]) << 8 | v[7];
            if (type == 0x0020) port ^= 0x2112, ip ^= 0x2112A442u;
            got = true;
            if (type == 0x0020) break;
        }
        p += 4 + ((alen + 3) & ~3u);
    }
    if (!got) return false;
    st->ep = joinaddr_text({ip, port});
    st->state = "answered";
    say("STUN: %s sees this PC as %s", st->server, st->ep);
    return true;
}

std::string exe_path() {
#ifdef _WIN32
    char p[MAX_PATH * 2] = {};
    GetModuleFileNameA(nullptr, p, sizeof p);
    return p;
#elif defined(__ANDROID__)
    return ffcc::droid::library();
#else
    char p[4096] = {};
    const ssize_t n = readlink("/proc/self/exe", p, sizeof p - 1);
    return n > 0 ? std::string(p, size_t(n)) : std::string();
#endif
}

}  // namespace

static std::string manifest_text(const char* key) {   // the package's manifest.json: a top-level string; "" without a package
    const std::string exe = exe_path();
    const size_t slash = exe.find_last_of("\\/");
    const std::string dir = slash == std::string::npos ? "." : exe.substr(0, slash);
    // the package: <package>/bin/ffcc(.exe) and <package>/manifest.json {"commit": "..."}
    for (const std::string& m : {dir + "/../manifest.json", dir + "/manifest.json"}) {
        // io: manifest.json, a few hundred bytes: small reads are fine (tools/port/lowio_scan.py)
        if (FILE* f = fopen(m.c_str(), "rb")) {
            std::string t;
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, f)) > 0 && t.size() < (1u << 20)) t.append(buf, n);
            fclose(f);
            const size_t k = t.find(std::string("\"") + key + "\"");
            const size_t q1 = k == std::string::npos ? k : t.find('"', t.find(':', k) + 1);
            const size_t q2 = q1 == std::string::npos ? q1 : t.find('"', q1 + 1);
            if (q2 != std::string::npos) return t.substr(q1 + 1, q2 - q1 - 1);
        }
    }
    return "";
}

std::string room_package_commit() {
    const std::string c = manifest_text("commit");
    return c.size() > 7 ? c.substr(0, 12) : "";
}

std::string room_release() {
    if (const char* v = env("FFCC_ROOM_RELEASE")) return v;
    if (const std::string r = manifest_text("release"); !r.empty()) return r;
    const std::string v = room_version();
    return v.compare(0, 4, "ffcc") && v.compare(0, 3, "exe") ? v.substr(0, 8) : v.substr(v.find('-') + 1, 8);
}

std::string room_build() {
    const std::string c = room_package_commit(), r = manifest_text("release");
    return c.empty() ? room_version() : r.empty() ? c : r + " (" + c + ")";
}

std::string room_version() {
    if (const char* v = env("FFCC_ROOM_VERSION")) return v;
    static std::string s_version;
    if (!s_version.empty()) return s_version;
    if (const std::string n = manifest_text("netplay"); !n.empty()) return s_version = "net-" + n;
    if (const std::string c = room_package_commit(); !c.empty()) return s_version = "ffcc-" + c;
    const std::string exe = exe_path();
    uint64_t h = 0xcbf29ce484222325ull;   // FNV-1a 64 of the exe's bytes (a development build)
    if (FILE* f = fopen(exe.c_str(), "rb")) {
        setvbuf(f, nullptr, _IOFBF, 1u << 20);   // big reads at low I/O priority (tools/port/lowio_scan.py)
        unsigned char buf[1 << 16];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0)
            for (size_t i = 0; i < n; ++i) h = (h ^ buf[i]) * 0x100000001b3ull;
        fclose(f);
    }
    char t[40];
    snprintf(t, sizeof t, "exe-%016llx", (unsigned long long)h);
    s_version = t;
    return s_version;
}

// ---- the host --------------------------------------------------------------------------------------

struct Guest {
    uint32_t nonce;
    JoinAddr addr;
    JoinAddrKind via;
    double first, last;
    std::string visitor;   // the character it brings ("" none)
    int face = portrait::kNone;   // ... its portrait
    int ping = -1;                // as it measured it, in ms
    std::string name;             // ... and its name
};

// A character's name as one word of a message: "-" for none
static std::string name_word(const std::string& name) {
    std::string s = name.substr(0, 16);
    for (char& c : s) c = c == ' ' ? '_' : c < 0x21 || c > 0x7E || c == ',' ? '?' : c;
    return s.empty() ? "-" : s;
}
static std::string name_read(const std::string& word) {   // anyone's text
    if (word == "-") return "";
    std::string s = word.substr(0, 16);
    for (char& c : s) c = c == '_' || c < 0x20 || c > 0x7E ? ' ' : c;
    return s;
}

struct RoomHost {
    uint16_t port;
    int players;
    bool try_router;
    std::vector<uint32_t> local;
    RoomStart start;
    RNetHostPort* hp = nullptr;
    sock_t s = SOCK_BAD;
    RoomHostStatus st;
    std::vector<Guest> guests;
    Stun stun;
    double t0 = 0, start_at = 0, last_go = 0, last_punch = 0, punch_until = 0;
    uint32_t nonce = 0;
};

static void host_seats(RoomHost* h) {
    const double now = now_s();
    for (size_t i = 0; i < h->guests.size();)
        if (h->st.state == RoomHostStatus::OPEN && now - h->guests[i].last > 5) h->guests.erase(h->guests.begin() + i);
        else i++;
    h->st.guests.clear();
    h->st.face = h->start.face < 0 ? (int)portrait::kUnknown : h->start.face;
    h->st.name = h->start.name;
    for (size_t i = 0; i < h->guests.size(); i++) {
        const Guest& g = h->guests[i];
        h->st.guests.push_back({g.nonce, (int)i + 1, g.addr, g.via, !g.visitor.empty(), g.visitor.empty() ? (int)portrait::kUnknown : g.face, g.ping, g.visitor.empty() ? std::string() : g.name});
    }
    h->st.saves = h->start.saves;
    if (h->start.saves == "off")
        for (const Guest& g : h->guests)
            if (!g.visitor.empty()) h->st.saves = "visit";
}

// "" = a guest with this visitor word can come, else NOVISIT's reason. `self`: the guest already seated with it
static const char* visit_refusal(const RoomHost* h, const std::string& visitor, const Guest* self) {
    if (visitor.empty()) return "";
    if (h->start.saves == "village") return "village";
    if (h->start.village_save.empty()) return "none";
    if (visitor == "staying") return "";   // it has its place there already
    if (visitor == h->start.village_save) return "same";
    int others = 0;
    for (const Guest& g : h->guests) others += &g != self && !g.visitor.empty() && g.visitor != "staying";
    return others >= h->start.free_places ? "full" : "";
}

static std::string go_line(const RoomHost* h, uint32_t nonce, int seat) {
    return MAGIC "GO " + std::to_string(nonce) + " " + std::to_string(seat) + " " + std::to_string(h->st.seats) + " " +
           std::to_string(h->st.session) + " " + h->start.mode + " " + std::to_string(h->start.delay) + " " + h->st.saves + " " +
           h->start.village + " " + h->start.options;
}

static void host_note_arrival(RoomHost* h, const JoinAddr& from, const char* what) {
    for (const RoomArrival& a : h->st.arrivals)
        if (same(a.from, from)) return;
    const JoinAddrKind k = joinaddr_kind(from.ip);
    h->st.arrivals.push_back({from, k, now_s() - h->t0, what});
    say("first datagram from %s: %s", joinaddr_text(from), what);
}

// the reachability verdict, from what the router and STUN said
static void host_judge(RoomHost* h) {
    RoomHostStatus& st = h->st;
    st.behind = false;
    st.behind_why.clear();
    JoinAddr r = {0, 0}, s = {0, 0};
    const bool have_r = parse_ep(st.router_ep, &r), have_s = parse_ep(st.stun_ep, &s);
    if (have_r && not_public(r.ip)) {
        st.behind = true;
        st.behind_why = "your router's own outside address " + joinaddr_text(r).substr(0, joinaddr_text(r).rfind(':')) +
                        " is private or shared: another router or your internet provider's NAT stands in front of it";
    } else if (have_r && have_s && r.ip != s.ip) {
        st.behind = true;
        st.behind_why = "the internet sees this PC as " + st.stun_ep.substr(0, st.stun_ep.rfind(':')) +
                        ", but your router says its outside address is " + st.router_ep.substr(0, st.router_ep.rfind(':')) +
                        ": another NAT stands in between";
    } else if (!have_r && have_s && not_public(s.ip)) {
        st.behind = true;
        st.behind_why = "the STUN server saw a private address: unusual, another NAT";
    }
}

static void host_make_code(RoomHost* h) {
    std::vector<JoinAddr> addrs;
    JoinAddr pub;
    auto add = [&](const JoinAddr& a) {
        for (const JoinAddr& x : addrs)
            if (same(x, a)) return;
        if (addrs.size() < 4) addrs.push_back(a);
    };
    if (parse_ep(h->st.router_ep, &pub) && !not_public(pub.ip)) add(pub);
    if (parse_ep(h->st.stun_ep, &pub)) add(pub);
    if (h->st.how == "env" && parse_ep(h->st.router_ep, &pub)) add(pub);
    if (!env("FFCC_ROOM_NO_LOCAL") && bind_ip() == INADDR_ANY)   // bound to one address (tests): only it answers
        for (uint32_t ip : h->local) add({ip, h->port});
    if (addrs.empty()) add({bind_ip() != INADDR_ANY ? bind_ip() : 0x7F000001u, h->port});
    h->st.addrs = addrs;
    h->st.code = joincode_encode(addrs);
    h->st.state = RoomHostStatus::OPEN;
    say("open: code %s", h->st.code);
    for (const JoinAddr& a : addrs) say("  holds %s", joinaddr_text(a));
}

static void host_after_router(RoomHost* h) {
    if (h->hp) {
        RNetHostPortStatus ps;
        rnet_host_port_status(h->hp, &ps);
        h->st.how = ps.how;
        h->st.router_detail = ps.detail;
        if (!strcmp(ps.how, "stun")) h->st.stun_ep = ps.endpoint, h->st.stun_state = "answered",
                                     h->st.stun_server = stun_server_name();
        else h->st.router_ep = ps.endpoint;
        say("router: how=%s endpoint=%s", ps.how, ps.endpoint);
        rnet_host_port_release(&h->hp);   // the socket goes; a router's forwarding stays (its lease)
    } else {   // FFCC_ROOM_BIND
        const char* e = env("RNET_HOST_RELAY_ENDPOINT");
        h->st.how = "env";
        h->st.router_ep = e ? e : "";
    }
    h->s = sock_open(h->port);
    if (h->s == SOCK_BAD) {
        h->st.state = RoomHostStatus::FAILED;
        h->st.why = "Port " + std::to_string(h->port) + " is in use by another program: choose another port.";
        return;
    }
    if (h->st.stun_state != "answered") {   // the router forwarded (or wasn't asked): STUN too, from this port
        stun_begin(&h->stun);
        h->st.stun_server = h->stun.server;
        h->st.stun_state = h->stun.state;
        h->st.stage = "stun";
    }
    if (h->stun.state != "asking") {
        host_judge(h);
        host_make_code(h);
    }
}

RoomHost* room_host_open(uint16_t port, int players, bool try_router, const std::vector<uint32_t>& local, const RoomStart& start) {
    RoomHost* h = new RoomHost;
    h->port = port;
    h->players = players;
    h->try_router = try_router;
    h->local = local;
    h->start = start;
    for (char& c : h->start.village_name) c = c == ' ' ? '_' : c < 0x21 || c > 0x7E ? '?' : c;   // one word on the wire
    if (h->start.village_name.empty()) h->start.village_name = "-";
    h->t0 = now_s();
    h->st.state = RoomHostStatus::OPENING;
    h->st.stage = try_router ? "upnp" : "stun";
    h->st.stun_state = "not asked";
    std::random_device rd;
    h->nonce = (uint32_t)rd();
    do h->st.session = (uint32_t)rd() & 0x7FFFFFFFu;
    while (!h->st.session);
    say("hosting on UDP %s, version %s", std::to_string(port), room_version());
    if (bind_ip() != INADDR_ANY) host_after_router(h);
    else if (rnet_host_port_open(&h->hp, port, stun_server_name().empty() ? nullptr : stun_server_name().c_str(),
                                 try_router ? 1 : 0) != 0) {
        h->st.state = RoomHostStatus::FAILED;
        h->st.why = "Port " + std::to_string(port) + " is in use by another program: choose another port.";
    }
    return h;
}

void room_host_pump(RoomHost* h) {
    if (!h) return;
    if (h->st.state == RoomHostStatus::OPENING && h->hp) {
        rnet_host_port_pump(h->hp);
        RNetHostPortStatus ps;
        rnet_host_port_status(h->hp, &ps);
        h->st.stage = ps.stage;
        if (ps.done) host_after_router(h);
        return;
    }
    if (h->s == SOCK_BAD) return;
    JoinAddr from;
    std::vector<std::string> w;
    std::vector<uint8_t> raw;
    const double now = now_s();
    if (h->stun.state == "asking") {
        stun_pump(&h->stun, h->s);
        if (h->stun.state != "asking") {   // no answer after its tries
            h->st.stun_state = h->stun.state;
            host_judge(h);
            host_make_code(h);
        }
    }
    while (recv_from(h->s, &from, &w, &raw)) {
        if (w.empty()) {
            if (stun_take(&h->stun, from, raw)) {
                h->st.stun_ep = h->stun.ep;
                h->st.stun_state = h->stun.state;
                host_note_arrival(h, from, "STUN answer");
                host_judge(h);
                host_make_code(h);
            } else {
                host_note_arrival(h, from, "not the room's protocol");
                h->st.refused++;
            }
            continue;
        }
        if (w.size() < 2) continue;
        host_note_arrival(h, from, w[0].c_str());
        const uint32_t nonce = (uint32_t)strtoul(w[1].c_str(), nullptr, 10);
        const std::string n = std::to_string(nonce);
        Guest* g = nullptr;
        for (Guest& x : h->guests)
            if (x.nonce == nonce) g = &x;
        if (w[0] == "LEAVE") {
            if (g && h->st.state == RoomHostStatus::OPEN) h->guests.erase(h->guests.begin() + (g - h->guests.data()));
            continue;
        }
        if (w[0] != "JOIN" || w.size() < 3) continue;
        if (joinaddr_kind(from.ip) == JA_INTERNET) h->st.outside_joins++;
        if (w[2] != room_version()) {
            send_to(h->s, from, MAGIC "VER " + n + " " + room_version() + " " + room_release());
            if (!g) say("refused %s: another version (%s)", joinaddr_text(from), w[2]);
            h->st.other_version++;
            h->st.refused++;
            continue;
        }
        const std::string visitor = w.size() > 3 && w[3] != "-" ? w[3].substr(0, 40) : "";
        const std::vector<int> faces = portrait::parse(w.size() > 4 ? w[4] : "-");
        if (const char* no = visit_refusal(h, visitor, g); *no && !g) {
            send_to(h->s, from, MAGIC "NOVISIT " + n + " " + no);
            say("refused %s: its character can't visit (%s)", joinaddr_text(from), no);
            h->st.refused++;
            continue;
        }
        if (!g) {
            if (h->st.state != RoomHostStatus::OPEN || (int)h->guests.size() >= h->players - 1) {
                send_to(h->s, from, MAGIC "FULL " + n);
                h->st.refused++;
                continue;
            }
            h->guests.push_back({nonce, from, joinaddr_kind(from.ip), now, now, visitor, faces.empty() ? portrait::kUnknown : faces[0]});
            g = &h->guests.back();
            say("a guest joined from %s%s", joinaddr_text(from), visitor.empty() ? "" : ", bringing a character");
        }
        g->addr = from;
        g->last = now;
        g->name = w.size() > 7 ? name_read(w[7]) : "";
        g->ping = w.size() > 6 && w[6] != "-" ? std::max(0, std::min(9999, atoi(w[6].c_str()))) : -1;
        const std::string count = w.size() > 5 ? std::to_string((uint32_t)strtoul(w[5].c_str(), nullptr, 10)) : "0";
        host_seats(h);   // may drop others (unheard for 5 s): the seat is this one's place after it
        int seat = 0;
        for (size_t i = 0; i < h->guests.size(); i++)
            if (h->guests[i].nonce == nonce) seat = (int)i + 1;
        if (h->st.state == RoomHostStatus::OPEN) {
            std::vector<int> in{h->st.face};
            std::string visiting = "0", pings = "-", names = name_word(h->st.name);
            for (const RoomGuest& x : h->st.guests)
                in.push_back(x.face), visiting += x.visits ? '1' : '0', pings += "," + (x.ping < 0 ? std::string("-") : std::to_string(x.ping)), names += "," + name_word(x.name);
            send_to(h->s, from, MAGIC "SEAT " + n + " " + std::to_string(seat) + " " + std::to_string(h->players) + " " +
                                    std::to_string(h->guests.size() + 1) + " " + portrait::text(in) + " " + visiting + " " + count + " " + pings + " " + h->start.village_name + " " + names);
        }
        else
            send_to(h->s, from, go_line(h, nonce, seat));
    }
    host_seats(h);
    if (!h->st.punching.empty() && !env("FFCC_ROOM_NO_PUNCH") && now < h->punch_until && now - h->last_punch >= 0.25) {
        h->last_punch = now;
        for (const JoinAddr& a : h->st.punching) send_to(h->s, a, MAGIC "PUNCH " + std::to_string(h->nonce));
    }
    if (h->st.state == RoomHostStatus::STARTING) {
        if (now - h->last_go >= 0.1) {
            h->last_go = now;
            for (size_t i = 0; i < h->guests.size(); i++)
                send_to(h->s, h->guests[i].addr, go_line(h, h->guests[i].nonce, (int)i + 1));
        }
        if (now - h->start_at >= 0.8) {
            sock_close(&h->s);
            h->st.state = RoomHostStatus::STARTED;
            say("started: %s seats", std::to_string(h->st.seats));
        }
    }
}

void room_host_status(const RoomHost* h, RoomHostStatus* out) {
    *out = h->st;
    out->opened_s = now_s() - h->t0;
}

void room_host_start(RoomHost* h) {
    if (!h || h->st.state != RoomHostStatus::OPEN || h->guests.empty()) return;
    h->st.seats = (int)h->guests.size() + 1;
    h->st.state = RoomHostStatus::STARTING;
    h->start_at = now_s();
    h->last_go = 0;
    room_host_pump(h);
}

void room_host_punch(RoomHost* h, const std::vector<JoinAddr>& to) {
    if (!h) return;
    for (const JoinAddr& a : to) {
        bool dup = false;
        for (const JoinAddr& x : h->st.punching) dup |= same(x, a);
        if (!dup) h->st.punching.push_back(a), say("punching toward %s", joinaddr_text(a));
    }
    h->punch_until = now_s() + 60;
    h->last_punch = 0;
}

void room_host_close(RoomHost** ph) {
    RoomHost* h = *ph;
    if (!h) return;
    if (h->s != SOCK_BAD && h->st.state == RoomHostStatus::OPEN)
        for (const Guest& g : h->guests) send_to(h->s, g.addr, MAGIC "BYE " + std::to_string(g.nonce));
    if (h->hp) rnet_host_port_release(&h->hp);
    sock_close(&h->s);
    delete h;
    *ph = nullptr;
}

// ---- --router-check ---------------------------------------------------------------------------------

int room_router_check(int port) {
    RNetHostPort* hp = nullptr;
    if (rnet_host_port_open(&hp, (unsigned short)port, nullptr, 1) != 0) {
        printf("{\"ok\": false, \"why\": \"port %d is in use\"}\n", port);
        return 1;
    }
    RNetHostPortStatus ps;
    const double t0 = now_s();
    std::string stage;
    for (;;) {
        rnet_host_port_pump(hp);
        rnet_host_port_status(hp, &ps);
        if (stage != ps.stage) {
            stage = ps.stage;
            fprintf(stderr, "[room] %.1f s: %s\n", now_s() - t0, ps.stage);
        }
        if (ps.done || now_s() - t0 > 30) break;
#ifdef _WIN32
        Sleep(10);
#else
        usleep(10000);
#endif
    }
    const bool forwarded = !strcmp(ps.how, "upnp") || !strcmp(ps.how, "nat-pmp");
    char gw[64] = "";
    rnet_hr_default_gateway(gw, sizeof gw);
    // the forward is removed again before STUN asks from the same port (the room asks with the forward up;
    // the answer is the same mapping either way for an endpoint-independent NAT)
    rnet_host_port_unmap_release(&hp);
    fprintf(stderr, "[room] %s\n", forwarded ? "the forward removed" : "nothing to remove");
    // STUN from the port (unless recomp-net's fallback already did)
    std::string stun_ep = strcmp(ps.how, "stun") ? "" : ps.endpoint, stun_state = stun_ep.empty() ? "not asked" : "answered";
    Stun st;
    if (stun_ep.empty()) {
        sock_t s = sock_open((uint16_t)port);
        if (s != SOCK_BAD) {
            stun_begin(&st);
            while (st.state == "asking") {
                stun_pump(&st, s);
                JoinAddr from;
                std::vector<std::string> w;
                std::vector<uint8_t> raw;
                while (recv_from(s, &from, &w, &raw)) stun_take(&st, from, raw);
#ifdef _WIN32
                Sleep(10);
#else
                usleep(10000);
#endif
            }
            sock_close(&s);
            stun_ep = st.ep;
            stun_state = st.state;
        }
    }
    RoomHost probe;
    probe.st.router_ep = forwarded ? ps.endpoint : "";
    probe.st.stun_ep = stun_ep;
    host_judge(&probe);
    printf("{\"port\": %d, \"gateway\": \"%s\", \"how\": \"%s\", \"router_endpoint\": \"%s\", \"forwarded\": %s, "
           "\"stun_server\": \"%s\", \"stun_state\": \"%s\", \"stun_endpoint\": \"%s\", \"stun_requests\": %d, "
           "\"behind_another_nat\": %s, \"behind_why\": \"%s\", \"detail\": \"%s\", \"seconds\": %.1f}\n",
           port, gw, ps.how, forwarded ? ps.endpoint : "", forwarded ? "true" : "false", st.server.empty() ? stun_server_name().c_str() : st.server.c_str(),
           stun_state.c_str(), stun_ep.c_str(), st.sent, probe.st.behind ? "true" : "false", probe.st.behind_why.c_str(), ps.detail,
           now_s() - t0);
    fflush(stdout);
    return forwarded && !probe.st.behind ? 0 : 1;
}

// ---- the guest -------------------------------------------------------------------------------------

struct RoomJoin {
    std::vector<JoinAddr> addrs;   // the code's, then any PUNCH source
    std::vector<uint32_t> local;
    sock_t s = SOCK_BAD;
    uint32_t nonce;
    RoomJoinStatus st;
    Stun stun;
    double opened, last_send = 0, last_heard = 0, first_seat = 0;
    bool chosen = false;
    std::string visitor, name;
    int face = portrait::kNone;
    // its JOINs' times by their count, and the last answers' ways there and back: the shortest is shown (each end looks for
    // packets once a frame, which adds up to that much to any one of them)
    uint32_t count = 0;
    double sent[16] = {};
    std::vector<double> took;
};

static void join_reply_code(RoomJoin* j) {
    std::vector<JoinAddr> mine;
    JoinAddr pub;
    if (parse_ep(j->stun.ep, &pub)) mine.push_back(pub);
    if (bind_ip() != INADDR_ANY) mine.push_back({bind_ip(), j->st.local_port});   // the socket answers there only
    else if (!env("FFCC_ROOM_NO_LOCAL"))
        for (uint32_t ip : j->local)
            if (mine.size() < 4) mine.push_back({ip, j->st.local_port});
    j->st.reply_code = joincode_encode(mine, "FFR");
    j->st.stun_ep = j->stun.ep;
}

RoomJoin* room_join_open(const std::vector<JoinAddr>& addrs, const std::vector<uint32_t>& local, const std::string& visitor, int face, const std::string& name) {
    RoomJoin* j = new RoomJoin;
    j->visitor = visitor, j->face = face, j->name = name;
    j->addrs = addrs;
    j->local = local;
    std::random_device rd;
    j->nonce = (uint32_t)rd() ^ (uint32_t)(now_s() * 1e6);
    j->st.state = RoomJoinStatus::SEARCHING;
    j->st.host = {0, 0};
    j->opened = now_s();
    j->s = sock_open(0, &j->st.local_port);
    if (j->s == SOCK_BAD) {
        j->st.state = RoomJoinStatus::FAILED;
        j->st.why = "Can't open a network socket.";
        return j;
    }
    stun_begin(&j->stun);
    join_reply_code(j);
    say("joining from UDP port %s, version %s", std::to_string(j->st.local_port), room_version());
    for (const JoinAddr& a : addrs) say("  trying %s", joinaddr_text(a));
    return j;
}

static void join_fail(RoomJoin* j, const std::string& why) {
    j->st.state = RoomJoinStatus::FAILED;
    j->st.why = why;
    say("failed: %s", why);
    sock_close(&j->s);
}

void room_join_pump(RoomJoin* j) {
    if (!j || j->s == SOCK_BAD || j->st.state == RoomJoinStatus::GO || j->st.state == RoomJoinStatus::FAILED) return;
    const double now = now_s();
    j->st.searching_s = now - j->opened;
    stun_pump(&j->stun, j->s);
    if (j->stun.state != "asking" && j->st.stun_ep != j->stun.ep) join_reply_code(j);
    const bool seated = j->st.state == RoomJoinStatus::SEATED;
    const bool settling = seated && now - j->first_seat < 0.3;
    if (now - j->last_send >= (seated && !settling ? 0.5 : 0.25)) {
        j->last_send = now;
        j->sent[++j->count % 16] = now;
        const double best = j->took.empty() ? -1 : *std::min_element(j->took.begin(), j->took.end());
        const std::string join = MAGIC "JOIN " + std::to_string(j->nonce) + " " + room_version() + " " +
                                 (j->visitor.empty() ? "- -" : j->visitor + " " + portrait::text({j->face})) + " " + std::to_string(j->count) + " " +
                                 (best < 0 ? "-" : std::to_string(int(best * 1000 + 0.5))) + " " + name_word(j->name);
        if (seated && !settling) send_to(j->s, j->st.host, join);
        else
            for (const JoinAddr& a : j->addrs) send_to(j->s, a, join);
    }
    JoinAddr from;
    std::vector<std::string> w;
    std::vector<uint8_t> raw;
    while (recv_from(j->s, &from, &w, &raw)) {
        if (w.empty()) {
            if (stun_take(&j->stun, from, raw)) join_reply_code(j);
            continue;
        }
        if (w[0] == "PUNCH") {   // the host punched toward this reply code: its packets reach us from there
            bool known = false;
            for (const JoinAddr& a : j->addrs) known |= same(a, from);
            if (!known) {
                j->addrs.push_back(from);
                say("the host punched through from %s", joinaddr_text(from));
            }
            j->st.punched = true;
            continue;
        }
        if (w.size() < 2 || (uint32_t)strtoul(w[1].c_str(), nullptr, 10) != j->nonce) continue;
        j->last_heard = now;
        if (w[0] == "VER")
            return join_fail(j, "The host has another version (theirs: " + (w.size() > 3 ? w[3] : w.size() > 2 ? w[2] : "?") +
                                    ", yours: " + room_release() + "). Get the same release to play together.");
        if (w[0] == "FULL") return join_fail(j, "That game is full, or it has started already.");
        if (w[0] == "NOVISIT") {
            const std::string r = w.size() > 2 ? w[2] : "";
            return join_fail(j, "Your own character can't come along: " +
                                    std::string(r == "village" ? "this host plays a shared village, which every player keeps a copy of"
                                                : r == "none"  ? "the host has no saved village yet"
                                                : r == "full"  ? "the host's village has no free place (8 characters at most)"
                                                : r == "same"  ? "your save is a copy of the host's"
                                                               : "the host can't take visitors") +
                                    ". Choose \"A character from the host's save\" to join.");
        }
        if (w[0] == "BYE") return join_fail(j, "The host stopped the game.");
        if ((w[0] == "SEAT" && w.size() >= 5) || (w[0] == "GO" && w.size() >= 7)) {
            // The host is where its answer came from (the address the game will dial). The first answer
            // wins, unless a nearer kind (this network, then a VPN, then the internet) answers within 0.3 s.
            if (!j->chosen || (now - j->first_seat < 0.3 && joinaddr_kind(from.ip) < joinaddr_kind(j->st.host.ip))) {
                if (!j->chosen) j->first_seat = now;
                j->chosen = true;
                j->st.host = from;
            }
            if (!same(from, j->st.host)) continue;
            j->st.seat = atoi(w[2].c_str());
            if (w[0] == "SEAT") {
                if (j->st.state != RoomJoinStatus::SEATED) say("seated as player %s by the host at %s", std::to_string(j->st.seat + 1), joinaddr_text(from));
                j->st.players = atoi(w[3].c_str());
                j->st.here = atoi(w[4].c_str());
                j->st.faces = portrait::parse(w.size() > 5 ? w[5] : "-");
                j->st.visiting = w.size() > 6 ? w[6].substr(0, 8) : "";
                const uint32_t back = w.size() > 7 ? (uint32_t)strtoul(w[7].c_str(), nullptr, 10) : 0;
                if (back && back <= j->count && j->count - back < 16 && j->sent[back % 16] > 0) {
                    j->took.push_back(now_s() - j->sent[back % 16]);
                    j->sent[back % 16] = 0;
                    if (j->took.size() > 8) j->took.erase(j->took.begin());
                }
                j->st.village_name = w.size() > 9 && w[9] != "-" ? w[9].substr(0, 24) : "";
                for (char& c : j->st.village_name) c = c == '_' || c < 0x20 || c > 0x7E ? ' ' : c;
                j->st.names.clear();
                for (size_t at = 0; w.size() > 10 && at <= w[10].size() && j->st.names.size() < 8;) {
                    const size_t c = std::min(w[10].find(',', at), w[10].size());
                    j->st.names.push_back(name_read(w[10].substr(at, c - at)));
                    at = c + 1;
                }
                j->st.pings.clear();
                for (size_t at = 0; w.size() > 8 && at <= w[8].size() && j->st.pings.size() < 8;) {
                    const size_t c = std::min(w[8].find(',', at), w[8].size());
                    j->st.pings.push_back(isdigit((unsigned char)w[8][at < w[8].size() ? at : 0]) ? std::min(9999, atoi(w[8].c_str() + at)) : -1);
                    at = c + 1;
                }
                j->st.state = RoomJoinStatus::SEATED;
            } else {
                j->st.seats = atoi(w[3].c_str());
                j->st.session = (uint32_t)strtoul(w[4].c_str(), nullptr, 10);
                j->st.mode = w[5];
                j->st.delay = atoi(w[6].c_str());
                if (w.size() >= 9) j->st.saves = w[7], j->st.village = w[8];   // R14/R15
                if (w.size() >= 10) j->st.options = w[9];                      // the host's gameplay options
                j->st.state = RoomJoinStatus::GO;
                say("go: seat %s of %s", std::to_string(j->st.seat), std::to_string(j->st.seats));
                sock_close(&j->s);
                return;
            }
        }
    }
    if (j->st.state == RoomJoinStatus::SEARCHING && now - j->opened > 600)
        return join_fail(j, "The host didn't answer in 10 minutes. Check that the host's launcher still shows the code.");
    if (j->st.state == RoomJoinStatus::SEATED && now - j->last_heard > 6)
        return join_fail(j, "Lost the host: its launcher closed or the connection dropped.");
}

void room_join_status(const RoomJoin* j, RoomJoinStatus* out) { *out = j->st; }

void room_join_close(RoomJoin** pj) {
    RoomJoin* j = *pj;
    if (!j) return;
    if (j->s != SOCK_BAD && j->st.state == RoomJoinStatus::SEATED) send_to(j->s, j->st.host, MAGIC "LEAVE " + std::to_string(j->nonce));
    sock_close(&j->s);
    delete j;
    *pj = nullptr;
}
