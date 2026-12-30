// port/p6/saves.cpp: an online session's saves (port/p6/saves.h has the design).
#define _CRT_SECURE_NO_WARNINGS
#include "saves.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "../plat.h"
#include "../status.h"
#include "savefile.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>   // GetLocalTime: a backup's name in this PC's local time
#endif

// The game's own Odekake (port/p6/saves_game.cpp, compiled with the game's headers, ffcc.exe only): the
// selftest's reference. A build without it (the skeleton) links this default and the comparison is skipped.
extern "C" int port_saves_game_odekake_default(int, void*, int, void*, int) { return 0; }
extern "C" int port_saves_game_odekake(int mode, void* src, int src_member, void* dst, int dst_member);
#ifdef _WIN32
#pragma comment(linker, "/alternatename:port_saves_game_odekake=port_saves_game_odekake_default")
#endif

namespace ffcc::saves {
namespace {

namespace sf = ffcc::savefile;
using Bytes = sf::Bytes;

const char* env(const char* n) {
    const char* v = std::getenv(n);
    return v && *v ? v : nullptr;
}
void say(const std::string& s) {
    std::fprintf(stderr, "[netplay] %s\n", s.c_str());
    std::fflush(stderr);
}
std::string join(const std::string& dir, const std::string& name) { return dir + FFCC_SEP + name; }
uint32_t rnd15(uint32_t session, uint32_t salt) { return ((session ^ (salt * 0x9E3779B9u)) * 2654435761u) >> 17; }

// --- small text maps (the wire's meta, the lineage file) -------------------------------------------------
using Kv = std::map<std::string, std::string>;
std::string kv_text(const Kv& kv) {
    std::string s;
    for (const auto& [k, v] : kv) s += k + "=" + v + "\n";
    return s;
}
Kv kv_parse(const std::string& s) {
    Kv kv;
    size_t at = 0;
    while (at < s.size()) {
        size_t nl = s.find('\n', at);
        if (nl == std::string::npos) nl = s.size();
        const std::string line = s.substr(at, nl - at);
        const size_t eq = line.find('=');
        if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
        at = nl + 1;
    }
    return kv;
}
std::string get(const Kv& kv, const std::string& k, const std::string& def = "") {
    auto it = kv.find(k);
    return it == kv.end() ? def : it->second;
}
uint64_t hexu(const std::string& s) { return std::strtoull(s.c_str(), nullptr, 16); }

// "FFCCUP01" / "FFCCSES1": magic, u32 text length, text, payload
Bytes wrap(const char* magic, const std::string& text, const Bytes& payload) {
    Bytes b(8 + 4);
    std::memcpy(b.data(), magic, 8);
    const uint32_t n = uint32_t(text.size());
    std::memcpy(b.data() + 8, &n, 4);
    b.insert(b.end(), text.begin(), text.end());
    b.insert(b.end(), payload.begin(), payload.end());
    return b;
}
bool unwrap(const char* magic, const uint8_t* p, size_t n, std::string& text, const uint8_t*& payload, size_t& pn) {
    if (n < 12 || std::memcmp(p, magic, 8)) return false;
    uint32_t len;
    std::memcpy(&len, p + 8, 4);
    if (12 + size_t(len) > n) return false;
    text.assign(reinterpret_cast<const char*>(p + 12), len);
    payload = p + 12 + len;
    pn = n - 12 - len;
    return true;
}

// the card's wire form (net.cpp's card_pack: per 8 KiB block, filled or raw)
constexpr size_t kPackBlock = 8192;
Bytes pack(const Bytes& img) {
    Bytes out(16);
    std::memcpy(out.data(), "FFCCCRD1", 8);
    const uint32_t total = uint32_t(img.size()), block = uint32_t(kPackBlock);
    std::memcpy(out.data() + 8, &total, 4), std::memcpy(out.data() + 12, &block, 4);
    for (size_t off = 0; off < img.size(); off += kPackBlock) {
        const size_t n = std::min(kPackBlock, img.size() - off);
        const uint8_t* p = img.data() + off;
        size_t k = 1;
        while (k < n && p[k] == p[0]) ++k;
        if (k == n) out.push_back(0), out.push_back(p[0]);
        else out.push_back(1), out.insert(out.end(), p, p + n);
    }
    return out;
}
bool unpack(const uint8_t* p, size_t n, Bytes& img) {
    uint32_t total = 0, block = 0;
    if (n < 16 || std::memcmp(p, "FFCCCRD1", 8)) return false;
    std::memcpy(&total, p + 8, 4), std::memcpy(&block, p + 12, 4);
    if (block != kPackBlock || total > (64u << 20)) return false;
    img.assign(total, 0);
    size_t at = 16;
    for (size_t off = 0; off < total; off += kPackBlock) {
        const size_t len = std::min(kPackBlock, size_t(total) - off);
        if (at >= n) return false;
        const uint8_t kind = p[at++];
        if (kind == 0 && at < n) std::memset(img.data() + off, p[at++], len);
        else if (kind == 1 && at + len <= n) std::memcpy(img.data() + off, p + at, len), at += len;
        else return false;
    }
    return at == n;
}

// --- the village's lineage ------------------------------------------------------------------------------
struct Lineage {
    std::string id;
    uint64_t gen = 0, head = 0, parent = 0;
    std::vector<uint64_t> history;   // every head, oldest first (the head last)
    bool valid() const { return !id.empty() && head; }
    bool has(uint64_t h) const { return std::find(history.begin(), history.end(), h) != history.end(); }
};
constexpr size_t kHistoryMax = 2000;

std::string hist_text(const Lineage& l) {
    std::string s;
    for (uint64_t h : l.history) s += (s.empty() ? "" : ",") + sf::hex64(h);
    return s;
}
void hist_parse(Lineage& l, const std::string& s) {
    l.history.clear();
    size_t at = 0;
    while (at < s.size()) {
        size_t c = s.find(',', at);
        if (c == std::string::npos) c = s.size();
        if (c > at) l.history.push_back(hexu(s.substr(at, c - at)));
        at = c + 1;
    }
}
std::string lin_wire(const Lineage& l) {   // id:gen:head:parent:h1,h2,...
    return l.id + ":" + std::to_string(l.gen) + ":" + sf::hex64(l.head) + ":" + sf::hex64(l.parent) + ":" + hist_text(l);
}
Lineage lin_unwire(const std::string& s) {
    Lineage l;
    size_t a = s.find(':'), b = s.find(':', a + 1), c = s.find(':', b + 1), d = s.find(':', c + 1);
    if (d == std::string::npos) return l;
    l.id = s.substr(0, a);
    l.gen = std::strtoull(s.substr(a + 1, b - a - 1).c_str(), nullptr, 10);
    l.head = hexu(s.substr(b + 1, c - b - 1));
    l.parent = hexu(s.substr(c + 1, d - c - 1));
    hist_parse(l, s.substr(d + 1));
    return l;
}
std::string lin_json(const Lineage& l, int seats, uint32_t session) {
    std::string h;
    for (uint64_t x : l.history) h += (h.empty() ? "\"" : ", \"") + sf::hex64(x) + "\"";
    char b[256];
    std::snprintf(b, sizeof b, "{\n  \"format\": \"ffcc-village/1\",\n  \"id\": \"%s\",\n  \"generation\": %llu,\n  \"head\": \"%s\",\n"
                  "  \"parent\": \"%s\",\n  \"seats\": %d,\n  \"session\": %u,\n",
                  l.id.c_str(), (unsigned long long)l.gen, sf::hex64(l.head).c_str(), sf::hex64(l.parent).c_str(), seats, session);
    return std::string(b) + "  \"history\": [" + h + "]\n}\n";
}
// the values this file's own writer puts there (not a general JSON reader)
std::string json_field(const std::string& t, const std::string& key) {
    const size_t k = t.find("\"" + key + "\":");
    if (k == std::string::npos) return "";
    size_t a = k + key.size() + 3;
    while (a < t.size() && (t[a] == ' ' || t[a] == '"')) ++a;
    size_t b = a;
    while (b < t.size() && t[b] != '"' && t[b] != ',' && t[b] != '\n') ++b;
    return t.substr(a, b - a);
}
bool lin_load(const std::string& json_path, Lineage& l) {
    Bytes b;
    if (!sf::read_file(json_path, b)) return false;
    const std::string t(b.begin(), b.end());
    if (t.find("ffcc-village/1") == std::string::npos) return false;
    l.id = json_field(t, "id");
    l.gen = std::strtoull(json_field(t, "generation").c_str(), nullptr, 10);
    l.head = hexu(json_field(t, "head"));
    l.parent = hexu(json_field(t, "parent"));
    l.history.clear();
    const size_t h = t.find("\"history\": [");
    if (h != std::string::npos) {
        size_t at = h + 12;
        const size_t end = t.find(']', at);
        while (at < end) {
            const size_t q = t.find('"', at);
            if (q == std::string::npos || q >= end) break;
            l.history.push_back(hexu(t.substr(q + 1, 16)));
            at = q + 18;
        }
    }
    return l.valid();
}
void lin_advance(Lineage& l, uint64_t head) {
    if (head == l.head) return;
    l.parent = l.head;
    l.head = head;
    ++l.gen;
    l.history.push_back(head);
    if (l.history.size() > kHistoryMax) l.history.erase(l.history.begin(), l.history.end() - kHistoryMax);
}
enum class Order { Same, FirstNewer, SecondNewer, Fork };
Order order(const Lineage& a, const Lineage& b) {
    if (a.head == b.head) return Order::Same;
    if (a.has(b.head)) return Order::FirstNewer;
    if (b.has(a.head)) return Order::SecondNewer;
    return Order::Fork;
}
std::string new_id() {
    std::random_device rd;
    const uint64_t v = (uint64_t(rd()) << 32) ^ rd() ^ (uint64_t(std::time(nullptr)) << 16);
    return sf::hex64(v ? v : 1);
}

// --- state ----------------------------------------------------------------------------------------------
enum class Mode { Off, Village, Visit };
struct State {
    Mode mode = Mode::Off;
    int seat = 0, seats = 2;
    uint32_t session = 1;
    std::string online, home;   // <online>, the player's own online card (FFCC_NET_CARD_HOME)
    // village
    std::string want;          // the id asked for (host: an id or "new"; guest: an id or "auto")
    bool resolve = false;
    Lineage lin;               // this PC's copy of the session's village (as settled)
    std::vector<Lineage> mine; // guest: every village this PC holds
    Bytes my_image;            // guest: its copy of `want`, if any
    // village, the newer copy fetched: host: the seat asked once; guest: the request answered
    std::vector<int> fetch_asked;
    // visit, guest
    std::string visit_path;
    Bytes visit_img, visit_file, visit_dat;
    int visit_save = -1, visit_member = 0;
    bool stay = false;   // FFCC_NET_VISIT_STAY: the character stays in the host's village after this session
    bool cont = false;   // this session continues a long visit (the journal's)
    bool none = false;   // FFCC_NET_VISIT_NONE: this guest brings no character (it plays one of the host's)
    // visit, host
    int into = -1, into_save = -1;
    Bytes into_orig, into_merged;   // the visited save's encoded slot before the merge and as shipped
    struct Merged {
        int seat, slot;
        uint32_t char_id;
        uint64_t serial;
        uint32_t random;
        bool stay;   // a long visit: kept in the host's own card after the session
    };
    std::vector<Merged> merged;
    std::map<int, Bytes> uploads;   // host: seat -> hello
    uint64_t confirmed = 0, home_writes = 0, village_writes = 0, journal_writes = 0;
} g;

std::string village_dir() { return join(g.online, "villages"); }
std::string journal_path(const std::string& online) { return join(online, "visit-journal.bin"); }

bool village_write(const std::string& dir, const Lineage& l, const Bytes& img, const std::string& suffix = "") {
    sf::make_dirs(dir);
    const std::string base = join(dir, l.id + suffix);
    const std::string j = lin_json(l, g.seats, g.session);
    return sf::write_file_atomic(base + ".raw", img) && sf::write_file_atomic(base + ".json", Bytes(j.begin(), j.end()));
}
std::vector<Lineage> village_list(const std::string& dir) {
    std::vector<Lineage> out;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = e.path().filename().string();
        if (name.size() != 21 || name.substr(16) != ".json") continue;   // <16 hex>.json (not the fork backups)
        Lineage l;
        if (lin_load(e.path().string(), l) && l.id == name.substr(0, 16)) out.push_back(l);
    }
    return out;
}

// --- the visit journal ------------------------------------------------------------------------------------
// One per player (one visit at a time: a new one starts only once the last went home; a long visit,
// keeps its journal open between sessions and every later visit session continues it). Binary, native:
// "FFCCVJ03", then the fields below, the home path, v0 and v1 (kChar each), b0 and b1 (the family bonds as
// they left and as last confirmed; kBondBlock each), family (1: the bonds went along), then the long visit's
// fields (FFCCVJ02, written before long visits, ends at family and reads with them zero).
struct Journal {
    uint32_t state = 0;   // 0 merged (nothing confirmed), 1 a confirmed save recorded, 2 writing home
    uint32_t session = 0, kind = 0;   // kind: 0 .gci, 1 raw card
    int32_t home_save = 0, home_member = 0, into_save = 0, into_slot = 0, v1_save = -1;
    uint64_t home_hash = 0, result_hash = 0, serial = 0;
    uint32_t char_id = 0, origin_random = 0, v1_tick = 0;
    std::string home_path;
    Bytes v0 = Bytes(sf::kChar, 0), v1 = Bytes(sf::kChar, 0);
    Bytes b0 = Bytes(sf::kBondBlock, 0), b1 = Bytes(sf::kBondBlock, 0);
    uint32_t family = 0;
    // FFCCVJ03: the visit's own id (its done marker), the visited village's data identity (the game's
    // m_mcSerial / m_mcRandom of the save it joined: where a later session finds it), stay (1: the character
    // stays in the host's village after the current session), away_marked (1: the home record carries the
    // game's away flag, written by this PC)
    uint64_t visit_id = 0, village_serial = 0;
    uint32_t village_random = 0, stay = 0, away_marked = 0;
};
bool journal_write(const std::string& path, const Journal& j) {
    Bytes b(8);
    std::memcpy(b.data(), "FFCCVJ03", 8);
    auto add = [&](const void* p, size_t n) { b.insert(b.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
    add(&j.state, 4), add(&j.session, 4), add(&j.kind, 4), add(&j.home_save, 4), add(&j.home_member, 4);
    add(&j.into_save, 4), add(&j.into_slot, 4), add(&j.v1_save, 4), add(&j.home_hash, 8), add(&j.result_hash, 8);
    add(&j.serial, 8), add(&j.char_id, 4), add(&j.origin_random, 4), add(&j.v1_tick, 4);
    const uint32_t n = uint32_t(j.home_path.size());
    add(&n, 4), add(j.home_path.data(), n);
    add(j.v0.data(), sf::kChar), add(j.v1.data(), sf::kChar);
    add(j.b0.data(), sf::kBondBlock), add(j.b1.data(), sf::kBondBlock), add(&j.family, 4);
    add(&j.visit_id, 8), add(&j.village_serial, 8), add(&j.village_random, 4), add(&j.stay, 4), add(&j.away_marked, 4);
    return sf::write_file_atomic(path, b);
}
bool journal_read(const std::string& path, Journal& j) {
    Bytes b;
    if (!sf::read_file(path, b) || b.size() < 8) return false;
    const bool v3 = !std::memcmp(b.data(), "FFCCVJ03", 8);
    if (!v3 && std::memcmp(b.data(), "FFCCVJ02", 8)) return false;
    size_t at = 8;
    bool ok = true;
    auto take = [&](void* p, size_t n) {
        if (at + n > b.size()) {
            ok = false;
            return;
        }
        std::memcpy(p, b.data() + at, n);
        at += n;
    };
    take(&j.state, 4), take(&j.session, 4), take(&j.kind, 4), take(&j.home_save, 4), take(&j.home_member, 4);
    take(&j.into_save, 4), take(&j.into_slot, 4), take(&j.v1_save, 4), take(&j.home_hash, 8), take(&j.result_hash, 8);
    take(&j.serial, 8), take(&j.char_id, 4), take(&j.origin_random, 4), take(&j.v1_tick, 4);
    uint32_t n = 0;
    take(&n, 4);
    if (!ok || at + n > b.size()) return false;
    j.home_path.assign(reinterpret_cast<const char*>(b.data() + at), n);
    at += n;
    take(j.v0.data(), sf::kChar), take(j.v1.data(), sf::kChar);
    take(j.b0.data(), sf::kBondBlock), take(j.b1.data(), sf::kBondBlock), take(&j.family, 4);
    if (v3) take(&j.visit_id, 8), take(&j.village_serial, 8), take(&j.village_random, 4), take(&j.stay, 4), take(&j.away_marked, 4);
    return ok;
}
std::string visit_key(const Journal& j) { return j.visit_id ? sf::hex64(j.visit_id) : std::to_string(j.session); }
std::string done_path(const std::string& online, const Journal& j) {
    return join(join(online, "visits"), "visit-" + visit_key(j) + ".done.bin");
}
uint64_t new_visit_id() {
    std::random_device rd;
    const uint64_t v = (uint64_t(rd()) << 32) ^ rd() ^ uint64_t(std::time(nullptr));
    return v ? v : 1;
}

// FFCC_NET_SAVES_DIE=... (tests only): this process ends at once, as a crash would
void die_if(const char* when);

// the home file's save and member of a journal, decoded ("" = fine)
std::string home_open(const Journal& j, Bytes& img, Bytes& file, Bytes& dat) {
    std::string why;
    if (!sf::read_file(j.home_path, img)) return "the home save " + j.home_path + " can't be read";
    if (!sf::get_ffcc(img, file, &why)) return "the home save " + j.home_path + ": " + why;
    if (!sf::decode(sf::slot_bytes(file, j.home_save), dat) || !sf::crc_ok(dat)) return "the home save's slot fails the game's CRC";
    const size_t m = sf::member(j.home_member);
    if (!sf::member_exists(dat, j.home_member) || sf::get<uint32_t>(dat, m + sf::cd::char_id) != j.char_id)
        return "the home save no longer holds the member that visited";
    return "";
}

// A long visit: the home record marked away, the game's way (savefile::mark_away), once the host's
// village holds the character durably (its first confirmed save). The home as it was is kept beside the
// journal. Idempotent: a record already away is only noted.
std::string mark_home(const std::string& online, Journal& j) {
    Bytes img, file, dat;
    if (std::string why = home_open(j, img, file, dat); !why.empty()) return why + ": not marked away yet";
    if (!sf::is_away(dat, j.home_member)) {
        sf::make_dirs(join(online, "visits"));
        sf::write_file_atomic(join(join(online, "visits"), "home-before-away-" + visit_key(j) + (j.kind == 0 ? ".gci" : ".raw")), img);
        const int cleared = sf::mark_away(dat, j.home_member, rnd15(j.session, 0x41574159u));
        sf::set_slot(file, j.home_save, sf::encode(dat));
        std::string why;
        if (!sf::put_ffcc(img, file, &why) || !sf::write_file_atomic(j.home_path, img))
            return "the home save " + j.home_path + " can't be written: not marked away yet";
        if (cleared) ffcc::status::set("net_visit_party_cleared", (long long)cleared);
    }
    j.home_hash = sf::fnv64(sf::slot_bytes(file, j.home_save));
    j.away_marked = 1;
    return "";
}

// The return (journal state >= 1) onto the home file. Idempotent: the journal names the home slot's hash
// before (home_hash, taken again just before the write) and, once computed, after (result_hash), and is
// set to state 2 before the home is written: a crash between leaves a journal whose result the home
// already holds, which is then only closed. A home that holds neither while in state 2 is not touched
// (reported). A visit already home (its done marker, by the visit's id) is never applied again: a stale
// journal of it is only closed (the "nothing twice"; the planted replay of R15's long test). A long visit
// whose home record was revived at home meanwhile (the game's own way to give up a visit: its away flag
// cleared, goout.cpp:1879) can no longer come home, as on the console: the journal is closed, nothing
// written.
std::string apply_return(const std::string& online, Journal& j, sf::ReturnReport* rep_out = nullptr) {
    const std::string jp = journal_path(online);
    const std::string done = done_path(online, j);
    if (sf::exists(done)) {
        std::remove(jp.c_str());
        return "the visit " + visit_key(j) + " already came home (" + done + "): its journal closed, nothing applied again";
    }
    Bytes img, file, dat;
    std::string why;
    if (!sf::read_file(j.home_path, img)) return "the home save " + j.home_path + " can't be read: the return waits";
    if (!sf::get_ffcc(img, file, &why)) return "the home save " + j.home_path + ": " + why;
    const Bytes slot = sf::slot_bytes(file, j.home_save);
    const uint64_t cur = sf::fnv64(slot);
    if (j.state == 2 && cur == j.result_hash) {
        sf::make_dirs(join(online, "visits"));
        std::remove(done.c_str());
        std::rename(jp.c_str(), done.c_str());
        return "the visit's return was already home (closed the journal)";
    }
    if (j.state == 2 && cur != j.home_hash)
        return "the home save changed while its return was being written: nothing done, the journal kept (" + jp + ")";
    if (!sf::decode(slot, dat) || !sf::crc_ok(dat)) return "the home save's slot fails the game's CRC: the return waits";
    const size_t m = sf::member(j.home_member);
    if (!sf::member_exists(dat, j.home_member) || sf::get<uint32_t>(dat, m + sf::cd::char_id) != j.char_id)
        return "the home save no longer holds the member that visited: the return waits (journal " + jp + ")";
    if (j.state != 2 && j.away_marked && !sf::is_away(dat, j.home_member)) {
        sf::make_dirs(join(online, "visits"));
        const std::string ab = join(join(online, "visits"), "visit-" + visit_key(j) + ".abandoned.bin");
        std::remove(ab.c_str());
        std::rename(jp.c_str(), ab.c_str());
        ffcc::status::set("net_visit_abandoned", 1LL);
        return "the visiting character was revived at home (the game's away flag cleared): the visit is given up, "
               "as on the console, and nothing comes home (journal kept as " + ab + ")";
    }
    const sf::ReturnReport rep = sf::visit_return(dat, j.home_member, j.v0.data(), j.v1.data(),
                                                   j.family ? j.b0.data() : nullptr, j.family ? j.b1.data() : nullptr);
    sf::fix_crc(dat, rnd15(j.session, 0x484F4D45u));
    const Bytes enc = sf::encode(dat);
    sf::set_slot(file, j.home_save, enc);
    if (!sf::put_ffcc(img, file, &why)) return "the home save: " + why;
    j.home_hash = cur;   // a long visit's home changed between sessions (marked away, played): this is "before"
    j.result_hash = sf::fnv64(enc);
    j.state = 2;
    j.stay = 0;
    if (!journal_write(jp, j)) return "the journal can't be written: the return waits";
    {   // the home as it was, beside the journal (the user's way back)
        Bytes before;
        if (sf::read_file(j.home_path, before)) {
            sf::make_dirs(join(online, "visits"));
            sf::write_file_atomic(join(join(online, "visits"), "home-before-" + visit_key(j) + (j.kind == 0 ? ".gci" : ".raw")), before);
        }
    }
    die_if("returning");   // the crash mid-return (R15's long test): the journal says state 2, the home not written
    if (!sf::write_file_atomic(j.home_path, img)) return "the home save " + j.home_path + " can't be written: the return waits";
    die_if("returned");    // written, the journal not closed
    sf::make_dirs(join(online, "visits"));
    std::remove(done.c_str());
    std::rename(jp.c_str(), done.c_str());
    if (rep_out) *rep_out = rep;
    return "the visit came home to " + j.home_path + ": " + rep.text();
}

Journal g_journal;
bool g_journal_on = false;

// FFCC_NET_SAVES_DIE=settled|saved|returning|returned (tests only): this process ends at once, as a crash
// would (no finish, no return), after the visit's journal is begun (settled), after its first confirmed save
// (saved), mid-return (returning: the journal in state 2, the home not yet written) or after the home is
// written with the journal not yet closed (returned)
void die_if(const char* when) {
    const char* d = env("FFCC_NET_SAVES_DIE");
    if (!d || std::strcmp(d, when)) return;
    std::fprintf(stderr, "[netplay] FFCC_NET_SAVES_DIE=%s: ending here, as a crash would\n", when);
    std::fflush(nullptr);
    std::_Exit(70);
}

// --- this player's visit (guest) -----------------------------------------------------------------------
// cj: a long visit's journal (the session continues it: its save, file and member, whatever the switches say)
std::string visit_load(const Journal* cj = nullptr) {
    g.visit_path = cj ? cj->home_path : env("FFCC_NET_VISIT_SAVE") ? env("FFCC_NET_VISIT_SAVE") : "";
    if (g.visit_path.empty()) {
        const char* u = env("FFCC_USER_DIR");
        g.visit_path = join(join(join(u ? u : ".", "USA"), "Card A"), "01-GCCE-FFCC.gci");
    }
    std::string why;
    if (!sf::read_file(g.visit_path, g.visit_img)) return "the visit's save " + g.visit_path + " can't be read (FFCC_NET_VISIT_SAVE)";
    if (!sf::get_ffcc(g.visit_img, g.visit_file, &why)) return "the visit's save " + g.visit_path + ": " + why;
    const char* f = env("FFCC_NET_VISIT_FILE");
    g.visit_save = cj ? cj->home_save
                      : (!f || !std::strcmp(f, "newest") || !std::strcmp(f, "auto")) ? sf::newest_save(g.visit_file) : std::atoi(f);
    if (g.visit_save < 0 || g.visit_save >= sf::kSaves || !sf::decode(sf::slot_bytes(g.visit_file, g.visit_save), g.visit_dat))
        return "the visit's save " + g.visit_path + " has no such save (FFCC_NET_VISIT_FILE)";
    g.visit_member = cj ? cj->home_member : env("FFCC_NET_VISIT_MEMBER") ? std::atoi(env("FFCC_NET_VISIT_MEMBER")) : 0;
    if (g.visit_member < 0 || g.visit_member >= sf::kMembers || !sf::member_exists(g.visit_dat, g.visit_member))
        return "the visit's save has no member " + std::to_string(g.visit_member) + " (FFCC_NET_VISIT_MEMBER)";
    return "";
}

// The host's own card from a session image (img, in place): with restore_into, the visited save as the host
// had it before the merge when the game never saved over it in this session (the merge was only the
// session's: a guest in it would otherwise be a second copy beside the one the game saved); then every
// guest of this session that doesn't stay (one-session visits, and long visits ending now) taken out, the
// game's return half, in every save the game put it in. A guest that stays is kept where the game
// saved it.
void host_home_strip(Bytes& img, bool restore_into) {
    Bytes file, dat;
    if (!sf::get_ffcc(img, file)) return;
    for (int n = 0; n < sf::kSaves; ++n) {
        if (restore_into && n == g.into_save && !g.into_orig.empty() && sf::slot_bytes(file, n) == g.into_merged)
            sf::set_slot(file, n, g.into_orig);
        if (!sf::decode(sf::slot_bytes(file, n), dat)) continue;
        bool changed = false;
        for (int m = 0; m < sf::kMembers; ++m) {
            const size_t c = sf::member(m);
            if (!sf::member_exists(dat, m) || !dat[c + sf::cd::is_guest]) continue;
            for (const auto& x : g.merged)
                if (!x.stay && sf::get<uint32_t>(dat, c + sf::cd::char_id) == x.char_id &&
                    sf::get<uint64_t>(dat, c + sf::cd::origin_serial) == x.serial &&
                    sf::get<uint32_t>(dat, c + sf::cd::origin_random) == x.random) {
                    sf::strip_guest(dat, m, rnd15(g.session, 0x5354u + uint32_t(n)));
                    changed = true;
                    break;
                }
        }
        if (changed) sf::set_slot(file, n, sf::encode(dat));
    }
    sf::put_ffcc(img, file);
}

// --- the host's own save (FFCC_NET_CARD_HOME) ------------------------------------------------------------------
// the user's one save for single player and online: the home is a raw card (the separate online
// card, --online-card: the confirmed image as it is) or a .gci (the single-player save, netcli's default: the
// confirmed card's file GCCE/FFCC as a .gci, savefile::gci_from_card, so single player reads it next).
bool home_is_gci() {
    const size_t n = g.home.size();
    return n > 4 && (g.home.compare(n - 4, 4, ".gci") == 0 || g.home.compare(n - 4, 4, ".GCI") == 0);
}

bool write_home(const Bytes& img) {
    if (!home_is_gci()) return sf::write_file_atomic(g.home, img);
    Bytes gci;
    std::string why;
    if (!sf::gci_from_card(img, gci, &why)) {   // the game left no file on the session's card: the save stays as it was
        say("your save " + g.home + " was not written: the session's card has no save to give it (" + why + ")");
        ffcc::status::count("net_card_home_skipped", why.c_str());
        return false;
    }
    const size_t s = g.home.find_last_of("/\\");
    if (s != std::string::npos) sf::make_dirs(g.home.substr(0, s));
    return sf::write_file_atomic(g.home, gci);
}

// Before a session can write the host's .gci: a copy of it beside it, <name>.<local time>-online.bak (not a .gci:
// Aurora's GCI folder mounts only canonical *.gci names, so a backup is never mounted beside the save; the import's
// backups are <name>.<local time>.bak, port/online/saveimport.h). One per session that finds the save changed since
// the newest such backup; the newest kHomeBackups kept. "" or why the session can't start (no backup, no session).
constexpr size_t kHomeBackups = 10;
std::string home_backup() {
    if (g.home.empty() || !home_is_gci() || g.seat != 0 || g.mode == Mode::Village) return "";
    Bytes cur;
    if (!sf::read_file(g.home, cur)) {
        ffcc::status::set("net_card_home_backup", "none (no save yet)");
        return "";
    }
    const std::filesystem::path p(g.home);
    const std::string dir = p.parent_path().string(), base = p.filename().string() + ".";
    const std::string tail = "-online.bak";
    std::vector<std::string> mine;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(p.parent_path(), ec)) {
        const std::string n = e.path().filename().string();
        if (n.size() > base.size() + tail.size() && n.compare(0, base.size(), base) == 0 &&
            n.compare(n.size() - tail.size(), tail.size(), tail) == 0)
            mine.push_back(n);
    }
    std::sort(mine.begin(), mine.end());   // the local time stamps sort by name
    Bytes last;
    if (!mine.empty() && sf::read_file(join(dir, mine.back()), last) && last == cur) {
        ffcc::status::set("net_card_home_backup", join(dir, mine.back()).c_str());
        ffcc::status::set("net_card_home_backup_new", 0LL);
        return "";
    }
    // this PC's local time, as the launcher's import names its backups (SDL's clock: the system's zone, not the CRT's TZ)
    char stamp[40] = "backup";
#ifdef _WIN32
    SYSTEMTIME lt;
    GetLocalTime(&lt);
    std::snprintf(stamp, sizeof stamp, "%04u-%02u-%02u-%02u%02u%02u", lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute, lt.wSecond);
#else
    const std::time_t now = std::time(nullptr);
    std::tm tmv{};
    if (localtime_r(&now, &tmv)) std::strftime(stamp, sizeof stamp, "%Y-%m-%d-%H%M%S", &tmv);
#endif
    std::string name = base + stamp + tail;
    for (int k = 2; sf::exists(join(dir, name)); ++k) name = base + stamp + "-" + std::to_string(k) + tail;
    Bytes back;
    if (!sf::write_file_atomic(join(dir, name), cur) || !sf::read_file(join(dir, name), back) || back != cur)
        return "can't keep a backup of your save before this session writes it (" + join(dir, name) +
               "): the session was not started, and your save is as it was";
    mine.push_back(name);
    while (mine.size() > kHomeBackups) {
        std::remove(join(dir, mine.front()).c_str());
        mine.erase(mine.begin());
    }
    ffcc::status::set("net_card_home_backup", join(dir, name).c_str());
    ffcc::status::set("net_card_home_backup_new", 1LL);
    say("your save is kept as " + name + " before this session writes it");
    return "";
}

}  // namespace

// --- the session ----------------------------------------------------------------------------------------
bool on() { return g.mode != Mode::Off; }
const char* mode_name() { return g.mode == Mode::Village ? "village" : g.mode == Mode::Visit ? "visit" : "off"; }

std::string init(int seat, int seats, uint32_t session, bool mounted) {
    g.seat = seat, g.seats = seats, g.session = session;
    const char* m = env("FFCC_NET_SAVES");
    if (!m || !std::strcmp(m, "off")) g.mode = Mode::Off;
    else if (!std::strcmp(m, "village")) g.mode = Mode::Village;
    else if (!std::strcmp(m, "visit")) g.mode = Mode::Visit;
    else return std::string("FFCC_NET_SAVES=") + m + ": want off, village or visit";
    if (const char* o = env("FFCC_NET_ONLINE_DIR")) g.online = o;
    else g.online = join(env("FFCC_USER_DIR") ? env("FFCC_USER_DIR") : ".", "online");
    g.home = env("FFCC_NET_CARD_HOME") ? env("FFCC_NET_CARD_HOME") : "";
    ffcc::status::set("net_saves", mode_name());
    if (!g.home.empty()) ffcc::status::set("net_card_home_kind", home_is_gci() ? "gci" : "raw");
    if (mounted) {   // the host's .gci kept beside it before the session can write it
        if (std::string why = home_backup(); !why.empty()) return why;
    }
    if (g.mode == Mode::Off) return "";
    if (!mounted) return "online saves (FFCC_NET_SAVES) need the session's card (FFCC_CARD)";
    if (g.mode == Mode::Village) {
        g.want = env("FFCC_NET_VILLAGE") ? env("FFCC_NET_VILLAGE") : (seat == 0 ? "" : "auto");
        g.resolve = env("FFCC_NET_VILLAGE_RESOLVE") && !std::strcmp(env("FFCC_NET_VILLAGE_RESOLVE"), "1");
        if (seat == 0) {
            if (g.want.empty() || g.want == "auto") return "the host names the shared village: FFCC_NET_VILLAGE=ID or new (--village)";
            if (g.want != "new") {
                Bytes img;
                if (!lin_load(join(village_dir(), g.want + ".json"), g.lin) || !sf::read_file(join(village_dir(), g.want + ".raw"), img))
                    return "this PC holds no shared village " + g.want + " (" + village_dir() + ")";
                if (sf::fnv64(img) != g.lin.head) return "the shared village " + g.want + "'s card doesn't match its lineage (edited?)";
            }
        } else {
            g.mine = village_list(village_dir());
            if (g.want != "auto") {
                auto it = std::find_if(g.mine.begin(), g.mine.end(), [](const Lineage& l) { return l.id == g.want; });
                if (it != g.mine.end() && sf::read_file(join(village_dir(), g.want + ".raw"), g.my_image) &&
                    sf::fnv64(g.my_image) != it->head)
                    return "this PC's copy of the shared village " + g.want + " doesn't match its lineage (edited?)";
            }
        }
    }
    g.none = g.mode == Mode::Visit && seat != 0 && env("FFCC_NET_VISIT_NONE") && !std::strcmp(env("FFCC_NET_VISIT_NONE"), "1");
    if (g.none) ffcc::status::set("net_visit_none", 1LL);
    if (g.mode == Mode::Visit && seat != 0 && !g.none) {
        g.stay = env("FFCC_NET_VISIT_STAY") && !std::strcmp(env("FFCC_NET_VISIT_STAY"), "1");
        // a return left by an earlier session goes home first, so this visit leaves from the new home; a long
        // visit still away is continued by this session instead
        const std::string r = recover(g.online);
        if (!r.empty()) say(r);
        if (sf::exists(journal_path(g.online))) {
            Journal j;
            if (!journal_read(journal_path(g.online), j) || !j.stay || j.state != 1)
                return "an earlier visit's return is still pending (" + journal_path(g.online) + "): " + r;
            g.cont = true;
            g_journal = j;
            if (std::string why = visit_load(&g_journal); !why.empty()) return "the visit going on: " + why;
            ffcc::status::set("net_visit_continue", 1LL);
            say("this session continues the visit of " + sf::member_name(g.visit_dat, g.visit_member) +
                (g.stay ? " (it stays after the session)" : " (it comes home after the session)"));
        } else if (std::string why = visit_load(); !why.empty()) {
            return why;
        }
    }
    if (g.mode == Mode::Visit && seat == 0) {
        const char* i = env("FFCC_NET_VISIT_INTO");
        g.into = (!i || !std::strcmp(i, "newest") || !std::strcmp(i, "auto")) ? -1 : std::atoi(i);
        if (i && g.into >= sf::kSaves) return "FFCC_NET_VISIT_INTO: want 0-3 or newest";
    }
    return "";
}

std::vector<uint8_t> guest_upload() {
    Kv kv{{"mode", mode_name()}};
    Bytes payload;
    if (g.mode == Mode::Village) {
        kv["want"] = g.want;
        int i = 0;
        for (const Lineage& l : g.mine) kv["copy." + std::to_string(i++)] = lin_wire(l);
        if (!g.my_image.empty()) {
            kv["image"] = g.want;
            payload = pack(g.my_image);
        }
    } else if (g.mode == Mode::Visit && g.none) {
        kv["visit"] = "none";
    } else if (g.mode == Mode::Visit) {
        kv["member"] = std::to_string(g.visit_member);
        kv["name"] = sf::member_name(g.visit_dat, g.visit_member);
        kv["file"] = std::to_string(g.visit_save);
        kv["stay"] = g.stay ? "1" : "0";
        if (g.cont) {   // a long visit going on: where the host finds the character (no save sent)
            const Journal& j = g_journal;
            kv["visit"] = "continue";
            kv["char_id"] = std::to_string(j.char_id);
            kv["origin_serial"] = sf::hex64(j.serial);
            kv["origin_random"] = std::to_string(j.origin_random);
            kv["village_serial"] = sf::hex64(j.village_serial);
            kv["village_random"] = std::to_string(j.village_random);
        } else {
            payload = sf::slot_bytes(g.visit_file, g.visit_save);
        }
    }
    return wrap("FFCCUP01", kv_text(kv), payload);
}

std::vector<uint8_t> guest_fetch(const std::string& meta) {
    const Kv kv = kv_parse(meta);
    if (g.mode != Mode::Village || get(kv, "fetch") != std::to_string(g.seat)) return {};
    const std::string id = get(kv, "id");
    Kv up{{"mode", mode_name()}, {"want", g.want}, {"fetched", id}};
    auto it = std::find_if(g.mine.begin(), g.mine.end(), [&](const Lineage& l) { return l.id == id; });
    Bytes img;
    if (it != g.mine.end()) up["copy.0"] = lin_wire(*it);
    if (it != g.mine.end() && sf::read_file(join(village_dir(), id + ".raw"), img) && !img.empty()) {
        if (env("FFCC_NET_VILLAGE_PLANT") && !std::strcmp(env("FFCC_NET_VILLAGE_PLANT"), "badfetch")) {   // the control
            img[img.size() / 2] ^= 0x01;
            ffcc::status::set("net_village_plant", "badfetch");
        }
        up["image"] = id;
    }
    const Bytes payload = img.empty() ? Bytes{} : pack(img);
    say("the host asked for this PC's copy of the shared village " + id + " (the newest): " + std::to_string(payload.size()) +
        " bytes sent");
    ffcc::status::set("net_village_fetch_sent", (long long)payload.size());
    return wrap("FFCCUP01", kv_text(up), payload);
}

bool fetch_request(const std::string& meta) { return kv_parse(meta).count("fetch") != 0; }

void host_upload(int seat, const uint8_t* p, size_t n) { g.uploads[seat] = Bytes(p, p + n); }

// Every mode, off too: the host's card and a guest's hello never cross (two transfers begun at once each
// waited on the other: measured, a 2-seat session stuck at f=1 with both open)
bool host_ready() {
    for (int s = 1; s < g.seats; ++s)
        if (!g.uploads.count(s)) return false;
    return true;
}

std::vector<uint8_t> envelope(const std::string& meta, const std::vector<uint8_t>& packed) { return wrap("FFCCSES1", meta, packed); }

bool open_envelope(const uint8_t*& p, size_t& n, std::string& meta) {
    const uint8_t* q = nullptr;
    size_t qn = 0;
    if (!unwrap("FFCCSES1", p, n, meta, q, qn)) return false;
    p = q, n = qn;
    return true;
}

std::string host_decide(std::vector<uint8_t>& img, std::string& meta_out, int* fetch) {
    if (fetch) *fetch = -1;
    Kv out{{"mode", mode_name()}};
    auto refuse = [&](const std::string& why) {
        out["refuse"] = why;
        meta_out = kv_text(out);
        ffcc::status::set("net_saves_refused", why.c_str());
        return why;
    };
    std::map<int, Kv> hello;
    std::map<int, Bytes> payload;
    for (int s = 1; s < g.seats; ++s) {
        std::string text;
        const uint8_t* p = nullptr;
        size_t n = 0;
        const Bytes& u = g.uploads[s];
        if (!unwrap("FFCCUP01", u.data(), u.size(), text, p, n)) return refuse("seat " + std::to_string(s) + " sent no hello");
        hello[s] = kv_parse(text);
        payload[s] = Bytes(p, p + n);
        if (get(hello[s], "mode") != mode_name())
            return refuse("seat " + std::to_string(s) + " plays with online saves '" + get(hello[s], "mode") + "', the host with '" +
                          mode_name() + "': every player needs the same choice");
    }
    if (g.mode == Mode::Village) {
        Lineage win;
        Bytes win_img;
        int source = 0;
        if (g.want == "new") {
            win.id = new_id();
            win.head = sf::fnv64(img);
            win.history = {win.head};
            win_img = img;
        } else {
            win = g.lin;
            if (!sf::read_file(join(village_dir(), win.id + ".raw"), win_img)) return refuse("the host's village card can't be read");
        }
        std::vector<std::string> forks;
        int pending = -1;   // the seat whose newer copy plays but didn't come along: fetched before the card
        for (int s = 1; s < g.seats; ++s) {
            const Kv& kv = hello[s];
            Lineage gl;
            for (const auto& [k, v] : kv)
                if (k.rfind("copy.", 0) == 0) {
                    Lineage l = lin_unwire(v);
                    if (l.id == win.id) gl = l;
                }
            const std::string ss = "seat " + std::to_string(s);
            if (get(kv, "want") != "auto" && get(kv, "want") != win.id)
                return refuse(ss + " asked for the shared village " + get(kv, "want") + ", the host plays " + win.id);
            if (!gl.valid()) continue;   // a new member: adopts the host's
            Bytes gimg;
            const bool unpacked = get(kv, "image") == win.id && unpack(payload[s].data(), payload[s].size(), gimg);
            const bool has_img = unpacked && sf::fnv64(gimg) == gl.head;
            const bool asked = std::find(g.fetch_asked.begin(), g.fetch_asked.end(), s) != g.fetch_asked.end();
            switch (order(win, gl)) {
            case Order::Same:
            case Order::FirstNewer: break;
            case Order::SecondNewer:
                if (!has_img && asked)   // fetched once already: what came isn't the copy its lineage names
                    return refuse(ss + "'s copy of the shared village " + win.id + " (generation " + std::to_string(gl.gen) + ") " +
                                  (unpacked ? "hashes to " + sf::hex64(sf::fnv64(gimg)) + ", its lineage names " + sf::hex64(gl.head)
                                            : std::string("didn't come (no file on that PC)")) +
                                  ": not played (edited or damaged); the other copies are unchanged");
                win = gl, source = s;
                if (has_img) win_img = gimg, pending = -1;
                else win_img.clear(), pending = s;
                break;
            case Order::Fork:
                forks.push_back(ss + "'s (generation " + std::to_string(gl.gen) + ", " + sf::hex64(gl.head) + ")");
                if (has_img) {   // kept on the host too: the user chooses later
                    Lineage f = gl;
                    village_write(village_dir(), f, gimg, ".fork-" + sf::hex64(gl.head));
                }
                break;
            }
        }
        if (!forks.empty() && !g.resolve) {
            std::string list;
            for (const auto& f : forks) list += (list.empty() ? "" : ", ") + f;
            return refuse("the shared village " + win.id + " has two histories that went apart: " +
                          (source ? "seat " + std::to_string(source) + "'s (generation " + std::to_string(win.gen) + ", " +
                                        sf::hex64(win.head) + ", the newest of the host's line)"
                                  : "the host's (generation " + std::to_string(g.lin.gen) + ", " + sf::hex64(g.lin.head) + ")") +
                          " and " + list + ": neither holds the other's last save, so they can't be joined. Every copy is kept as "
                          "it was. To go on with the host's line, the host starts with --village-resolve (the other copies are "
                          "then kept as backups beside it); or the player whose copy should win hosts with --village-resolve");
        }
        if (pending >= 0) {   // ask that seat for its copy over this connection, then decide again
            g.fetch_asked.push_back(pending);
            g.uploads.erase(pending);
            out["fetch"] = std::to_string(pending);
            out["id"] = win.id;
            out["generation"] = std::to_string(win.gen);
            meta_out = kv_text(out);
            ffcc::status::set("net_village_fetch_from", (long long)pending);
            say("seat " + std::to_string(pending) + " holds the newest copy of the shared village " + win.id + " (generation " +
                std::to_string(win.gen) + "): fetching it before the game starts");
            if (fetch) *fetch = pending;
            return "";
        }
        // every member holds the session's starting copy, the host's own file included
        if (source != 0 || g.want == "new") village_write(village_dir(), win, win_img);
        g.lin = win;
        img = win_img;
        out["id"] = win.id;
        out["lineage"] = lin_wire(win);
        out["source"] = std::to_string(source);
        out["resolve"] = g.resolve ? "1" : "0";
        if (!forks.empty()) out["forks"] = std::to_string(forks.size());
        meta_out = kv_text(out);
        ffcc::status::set("net_village", win.id.c_str());
        ffcc::status::set("net_village_generation", (long long)win.gen);
        ffcc::status::set("net_village_source", (long long)source);
        say("shared village " + win.id + ", generation " + std::to_string(win.gen) +
            (source ? " (seat " + std::to_string(source) + "'s copy, the newest)" : ""));
        return "";
    }
    // the visit; a guest whose hello says visit=none brings no character. With no visitor at all the card goes out
    // as it is, as with the modes off
    const auto brings = [&](int s) { return get(hello[s], "visit") != "none"; };
    int visitors = 0;
    for (int s = 1; s < g.seats; ++s) visitors += brings(s);
    if (!visitors) {
        meta_out = kv_text(out);
        ffcc::status::set("net_visit_guests", 0LL);
        return "";
    }
    Bytes file;
    std::string why;
    const Bytes home_img = img;   // the host's own card as mounted (= its online card)
    if (!sf::get_ffcc(img, file, &why)) return refuse("the host's card: " + why);
    // a long visit going on: the character is already in this village (where the game last saved it)
    std::map<int, std::pair<int, int>> cont;   // seat -> (save, member slot)
    int cont_save = -1;
    for (int s = 1; s < g.seats; ++s) {
        const Kv& kv = hello[s];
        if (get(kv, "visit") != "continue") continue;
        const std::string ss = "seat " + std::to_string(s);
        const uint32_t cid = uint32_t(std::strtoul(get(kv, "char_id").c_str(), nullptr, 10));
        const uint64_t os = hexu(get(kv, "origin_serial")), vs = hexu(get(kv, "village_serial"));
        const uint32_t orr = uint32_t(std::strtoul(get(kv, "origin_random").c_str(), nullptr, 10));
        const uint32_t vr = uint32_t(std::strtoul(get(kv, "village_random").c_str(), nullptr, 10));
        bool village_here = false;
        int best = -1, bslot = -1;
        uint64_t t = 0;
        for (int n = 0; n < sf::kSaves; ++n) {
            Bytes d;
            if (!sf::decode(sf::slot_bytes(file, n), d)) continue;
            if (sf::get<uint64_t>(d, sf::sd::mc_serial) == vs && sf::get<uint32_t>(d, sf::sd::mc_random) == vr) village_here = true;
            for (int m = 0; m < sf::kMembers; ++m) {
                const size_t c = sf::member(m);
                if (!sf::member_exists(d, m) || !d[c + sf::cd::is_guest] || sf::get<uint32_t>(d, c + sf::cd::char_id) != cid ||
                    sf::get<uint64_t>(d, c + sf::cd::origin_serial) != os || sf::get<uint32_t>(d, c + sf::cd::origin_random) != orr)
                    continue;
                if (best < 0 || sf::save_time(d) > t) best = n, bslot = m, t = sf::save_time(d);
            }
        }
        if (best < 0 && village_here) {   // the host's game removed it (the game's own delete): it comes home
            out["gone." + std::to_string(s)] = "1";
            return refuse(ss + "'s " + get(kv, "name") + " is no longer in this village (removed in the game): it comes home "
                               "with what it had at its last confirmed save; start the session again");
        }
        if (best < 0)
            return refuse(ss + "'s " + get(kv, "name") + " is visiting another village (not this host's): it continues only "
                               "there, or comes home with `ffcc --saves-recover --visit-home` on that player's PC");
        if (cont_save >= 0 && cont_save != best)
            return refuse("two visitors staying in this village are in different saves (" + std::to_string(cont_save + 1) + ", " +
                          std::to_string(best + 1) + "): the host plays one save per session");
        cont_save = best;
        cont[s] = {best, bslot};
    }
    if (cont_save >= 0 && g.into >= 0 && g.into != cont_save)
        return refuse("a visitor staying in this village is in the host's save " + std::to_string(cont_save + 1) +
                      ", the host chose save " + std::to_string(g.into + 1) + " (--visit-into): leave it out");
    const int into = cont_save >= 0 ? cont_save : g.into >= 0 ? g.into : sf::newest_save(file);
    Bytes host;
    if (into < 0 || !sf::decode(sf::slot_bytes(file, into), host)) return refuse("the host's card has no village save to visit (play and save first)");
    g.into_save = into;
    g.into_orig = sf::slot_bytes(file, into);
    const uint32_t random = rnd15(g.session, 0x56495354u);
    // the member's family bonds go along (letters from the family can be chosen in the host's village);
    // FFCC_NET_VISIT_FAMILY=0: the game's own reset
    const bool family = !(env("FFCC_NET_VISIT_FAMILY") && !std::strcmp(env("FFCC_NET_VISIT_FAMILY"), "0"));
    bool merged_any = false, leaving_cont = false;
    for (int s = 1; s < g.seats; ++s) {
        if (!brings(s)) continue;
        const std::string ss = "seat " + std::to_string(s);
        const bool stay = get(hello[s], "stay") == "1";
        if (cont.count(s)) {
            const int slot = cont[s].second;
            const size_t c = sf::member(slot);
            g.merged.push_back({s, slot, sf::get<uint32_t>(host, c + sf::cd::char_id), sf::get<uint64_t>(host, c + sf::cd::origin_serial),
                                sf::get<uint32_t>(host, c + sf::cd::origin_random), stay});
            out["guest." + std::to_string(s)] = std::to_string(slot);
            out["cont." + std::to_string(s)] = "1";
            leaving_cont = leaving_cont || !stay;
            say(ss + "'s " + get(hello[s], "name") + " goes on visiting as member " + std::to_string(slot + 1) + " of save " +
                std::to_string(into + 1) + (stay ? " (it stays after the session)" : " (it comes home after the session)"));
            continue;
        }
        merged_any = true;
        Bytes guest;
        if (payload[s].size() != sf::kSlotBytes || !sf::decode(payload[s], guest)) return refuse(ss + "'s save isn't a save");
        const int gm = std::atoi(get(hello[s], "member", "-1").c_str());
        int slot = -1;
        if (std::string w = sf::check_visit(host, guest, gm, &slot); !w.empty()) return refuse(ss + "'s visit: " + w);
        sf::visit_out(host, slot, guest, gm, random, family);
        g.merged.push_back({s, slot, sf::get<uint32_t>(guest, sf::member(gm) + sf::cd::char_id),
                            sf::get<uint64_t>(guest, sf::sd::mc_serial), sf::get<uint32_t>(guest, sf::sd::mc_random), stay});
        out["guest." + std::to_string(s)] = std::to_string(slot);
        say(ss + "'s " + get(hello[s], "name") + " visits as member " + std::to_string(slot + 1) + " of save " + std::to_string(into + 1) +
            (stay ? " (it stays after the session: a long visit)" : ""));
        if (env("FFCC_NET_VISIT_PLANT") && !std::strcmp(env("FFCC_NET_VISIT_PLANT"), "alter")) {   // the control
            host[sf::member(slot) + sf::cd::gil] ^= 0x01;
            sf::fix_crc(host, random);
            ffcc::status::set("net_visit_plant", "alter");
        }
    }
    if (merged_any) sf::set_slot(file, into, sf::encode(host));
    g.into_merged = sf::slot_bytes(file, into);
    if (!sf::put_ffcc(img, file, &why)) return refuse("the host's card: " + why);
    // a long visit ending this session leaves the host's own card now (the session's card still holds it
    // for its last session), so a session that makes no save still ends it on this side
    if (leaving_cont && !g.home.empty()) {
        Bytes h = home_img;
        host_home_strip(h, false);
        if (write_home(h)) ++g.home_writes;
        ffcc::status::set("net_card_home_writes", (long long)g.home_writes);
    }
    out["into"] = std::to_string(into);
    out["random"] = std::to_string(random);
    out["family"] = family ? "1" : "0";
    meta_out = kv_text(out);
    ffcc::status::set("net_visit_into", (long long)into);
    ffcc::status::set("net_visit_guests", (long long)g.merged.size());
    ffcc::status::set("net_visit_continued", (long long)cont.size());
    return "";
}

std::string guest_check(bool has_env, const std::string& meta) {
    if (!has_env) {
        if (on()) return std::string("the host plays with online saves off; this player chose '") + mode_name() + "': every player needs the same choice";
        return "";
    }
    const Kv kv = kv_parse(meta);
    if (kv.count("refuse")) {
        std::string r = "refused before the game started: " + get(kv, "refuse");
        // the host's game removed this player's staying character: it comes home with its last confirmed
        // gains (the journal's), and the host can't hand it back again (it's gone from its village)
        if (g.mode == Mode::Visit && g.cont && kv.count("gone." + std::to_string(g.seat))) {
            Journal j = g_journal;
            j.stay = 0;
            r += " | " + apply_return(g.online, j);
            ffcc::status::set("net_visit_return", r.c_str());
        }
        return r;
    }
    if (get(kv, "mode") != mode_name())
        return "the host plays with online saves '" + get(kv, "mode") + "', this player with '" + mode_name() + "'";
    return "";
}

std::string guest_settle(const std::string& meta, const std::vector<uint8_t>& img) {
    const Kv kv = kv_parse(meta);
    if (g.mode == Mode::Village) {
        const Lineage l = lin_unwire(get(kv, "lineage"));
        if (!l.valid() || sf::fnv64(img) != l.head) return "the host's village card doesn't match its lineage";
        auto it = std::find_if(g.mine.begin(), g.mine.end(), [&](const Lineage& x) { return x.id == l.id; });
        if (it != g.mine.end() && it->head != l.head && !l.has(it->head)) {   // a fork the host resolved: ours kept
            Bytes mine;
            if (sf::read_file(join(village_dir(), l.id + ".raw"), mine)) village_write(village_dir(), *it, mine, ".fork-" + sf::hex64(it->head));
            say("the shared village's other history (this PC's, " + sf::hex64(it->head) + ") is kept as a backup");
        }
        if (it == g.mine.end() || it->head != l.head) village_write(village_dir(), l, img);
        g.lin = l;
        ffcc::status::set("net_village", l.id.c_str());
        ffcc::status::set("net_village_generation", (long long)l.gen);
        say("shared village " + l.id + ", generation " + std::to_string(l.gen));
        return "";
    }
    if (g.mode == Mode::Visit && g.none) return "";   // the host's card as it is: nothing of this player's in it
    if (g.mode == Mode::Visit) {
        const std::string key = "guest." + std::to_string(g.seat);
        if (!kv.count(key)) return "the host's card holds no visit for this seat";
        const int slot = std::atoi(get(kv, key).c_str()), into = std::atoi(get(kv, "into").c_str());
        const uint32_t random = uint32_t(std::strtoul(get(kv, "random").c_str(), nullptr, 10));
        const bool family = get(kv, "family") == "1";
        Bytes file, host;
        std::string why;
        if (!sf::get_ffcc(img, file, &why) || into < 0 || into >= sf::kSaves || slot < 0 || slot >= sf::kMembers ||
            !sf::decode(sf::slot_bytes(file, into), host) || !sf::crc_ok(host))
            return "the host's card doesn't hold a valid village save for the visit";
        if (g.cont) {   // a long visit going on: the character as the host's village holds it now
            if (!kv.count("cont." + std::to_string(g.seat))) return "the host didn't take this player's visit going on as such";
            Journal& j = g_journal;
            const size_t c = sf::member(slot);
            if (!sf::member_exists(host, slot) || !host[c + sf::cd::is_guest] || sf::get<uint32_t>(host, c + sf::cd::char_id) != j.char_id ||
                sf::get<uint64_t>(host, c + sf::cd::origin_serial) != j.serial ||
                sf::get<uint32_t>(host, c + sf::cd::origin_random) != j.origin_random)
                return "the host's card doesn't hold this player's visiting character where it says: refused";
            Bytes b(sf::kBondBlock);
            sf::bonds_get(host, slot, b.data());
            const bool changed = std::memcmp(j.v1.data(), host.data() + c, sf::kChar) != 0 || (j.family && b != j.b1);
            std::memcpy(j.v1.data(), host.data() + c, sf::kChar);
            if (j.family) j.b1 = b;
            j.into_save = into, j.into_slot = slot, j.state = 1, j.stay = g.stay ? 1 : 0;
            if (!journal_write(journal_path(g.online), j)) return "the visit's journal can't be written in " + g.online;
            g_journal_on = true;
            ++g.journal_writes;
            ffcc::status::set("net_visit_slot", (long long)slot);
            ffcc::status::set("net_visit_changed_between", changed ? 1LL : 0LL);
            say("visiting on: " + sf::member_name(g.visit_dat, g.visit_member) + " is member " + std::to_string(slot + 1) +
                " of the host's save " + std::to_string(into + 1) +
                (changed ? " (changed since this PC's last confirmed save: the host's village played it meanwhile; taken as it is)"
                         : " (as this PC last saw it)"));
            die_if("settled");
            return "";
        }
        Bytes expect = host;
        sf::visit_out(expect, slot, g.visit_dat, g.visit_member, random, family);
        const size_t at = sf::member(slot);
        size_t diff = SIZE_MAX;
        for (size_t i = 0; i < sf::kChar && diff == SIZE_MAX; ++i)
            if (expect[at + i] != host[at + i]) diff = i;
        for (int i = 0; i < 8 && diff == SIZE_MAX; ++i)
            for (int j = 0; j < 8; ++j)
                if (expect[sf::link_at(slot, i, slot, j)] != host[sf::link_at(slot, i, slot, j)]) diff = 0x10000 + size_t(i * 8 + j);
        if (diff != SIZE_MAX) {
            char b[200];
            std::snprintf(b, sizeof b, "the host's copy of this player's member differs from this PC's own (%s 0x%zx): refused",
                          diff >= 0x10000 ? "family-bond byte" : "record byte", diff & 0xFFFF);
            ffcc::status::set("net_visit_refused", b);
            return b;
        }
        Journal& j = g_journal;
        j = Journal{};
        j.session = g.session;
        j.kind = sf::is_gci(g.visit_img) ? 0 : 1;
        j.home_save = g.visit_save, j.home_member = g.visit_member, j.into_save = into, j.into_slot = slot;
        j.home_hash = sf::fnv64(sf::slot_bytes(g.visit_file, g.visit_save));
        j.serial = sf::get<uint64_t>(g.visit_dat, sf::sd::mc_serial);
        j.origin_random = sf::get<uint32_t>(g.visit_dat, sf::sd::mc_random);
        j.char_id = sf::get<uint32_t>(g.visit_dat, sf::member(g.visit_member) + sf::cd::char_id);
        j.home_path = g.visit_path;
        std::memcpy(j.v0.data(), host.data() + at, sf::kChar);
        j.family = family ? 1 : 0;
        sf::bonds_get(host, slot, j.b0.data());
        j.b1 = j.b0;
        j.visit_id = new_visit_id();
        j.village_serial = sf::get<uint64_t>(host, sf::sd::mc_serial);
        j.village_random = sf::get<uint32_t>(host, sf::sd::mc_random);
        j.stay = g.stay ? 1 : 0;
        sf::make_dirs(g.online);
        if (!journal_write(journal_path(g.online), j)) return "the visit's journal can't be written in " + g.online;
        g_journal_on = true;
        ++g.journal_writes;
        ffcc::status::set("net_visit_slot", (long long)slot);
        say("visiting: " + sf::member_name(g.visit_dat, g.visit_member) + " is member " + std::to_string(slot + 1) + " of the host's save " +
            std::to_string(into + 1) + " (the record checked)");
        die_if("settled");
        return "";
    }
    return "";
}

void on_confirmed(const std::vector<uint8_t>& img, uint32_t tick) {
    if (img.empty()) {   // never silently: the player believes it was saved
        say("the save made in the game could not be kept: its card is empty");
        ffcc::status::count("net_saves_empty", "tick");
        return;
    }
    ++g.confirmed;
    ffcc::status::set("net_saves_confirmed", (long long)g.confirmed);
    if (g.mode == Mode::Village) {
        lin_advance(g.lin, sf::fnv64(img));
        if (village_write(village_dir(), g.lin, img)) ++g.village_writes;
        ffcc::status::set("net_village_generation", (long long)g.lin.gen);
        ffcc::status::set("net_village_writes", (long long)g.village_writes);
        return;
    }
    if (g.mode == Mode::Visit && g.seat != 0) {
        if (!g_journal_on) return;
        Bytes file, dat;
        if (!sf::get_ffcc(img, file)) return;
        int best = -1;
        uint64_t t = 0;
        for (int n = 0; n < sf::kSaves; ++n) {
            if (!sf::decode(sf::slot_bytes(file, n), dat)) continue;
            for (int m = 0; m < sf::kMembers; ++m) {
                const size_t c = sf::member(m);
                if (!sf::member_exists(dat, m) || !dat[c + sf::cd::is_guest] ||
                    sf::get<uint32_t>(dat, c + sf::cd::char_id) != g_journal.char_id ||
                    sf::get<uint64_t>(dat, c + sf::cd::origin_serial) != g_journal.serial ||
                    sf::get<uint32_t>(dat, c + sf::cd::origin_random) != g_journal.origin_random)
                    continue;
                if (best < 0 || sf::save_time(dat) > t) {
                    best = n, t = sf::save_time(dat);
                    std::memcpy(g_journal.v1.data(), dat.data() + c, sf::kChar);
                    sf::bonds_get(dat, m, g_journal.b1.data());
                }
            }
        }
        if (best < 0) return;   // the host removed the guest (the game's own delete): nothing goes home
        g_journal.state = 1, g_journal.v1_save = best, g_journal.v1_tick = tick;
        // a long visit marks the home record away once the host's village holds the character (this save)
        if (g_journal.stay && !g_journal.away_marked) {
            if (std::string why = mark_home(g.online, g_journal); !why.empty()) say("the long visit: " + why);
            else say("the long visit: " + sf::member_name(g.visit_dat, g.visit_member) + " is marked away in " + g_journal.home_path);
            ffcc::status::set("net_visit_away_marked", (long long)g_journal.away_marked);
        }
        if (journal_write(journal_path(g.online), g_journal)) ++g.journal_writes;
        ffcc::status::set("net_visit_journal_writes", (long long)g.journal_writes);
        ffcc::status::set("net_visit_v1_save", (long long)best);
        die_if("saved");
        return;
    }
    // the host's own online card: "off" and "visit" (the merge undone where the game never saved, this
    // session's guests taken out but those that stay)
    if (g.seat != 0 || g.home.empty()) return;
    Bytes out = img;
    if (g.mode == Mode::Visit && !g.merged.empty()) host_home_strip(out, true);
    if (write_home(out)) ++g.home_writes;
    else say("the save made in the game could not be written to " + g.home + ": the session's own copy still has it, in " +
             join(g.online, "session"));
    ffcc::status::set("net_card_home_writes", (long long)g.home_writes);
}

void finish() {
    ffcc::status::set("net_saves_confirmed", (long long)g.confirmed);
    if (g.mode != Mode::Visit || g.seat == 0 || !g_journal_on) return;
    g_journal_on = false;
    const std::string r = recover(g.online);
    if (!r.empty()) say(r);
    ffcc::status::set("net_visit_return", r.empty() ? "nothing" : r.c_str());
}

Staying staying(const std::string& online_dir) {
    Journal j;
    if (!journal_read(journal_path(online_dir), j) || !j.stay || j.state != 1) return {};
    Bytes img, file, dat;
    if (!home_open(j, img, file, dat).empty()) return {true, ""};
    if (j.away_marked && !sf::is_away(dat, j.home_member)) return {};   // revived at home: the next launch closes the visit
    return {true, sf::member_name(dat, j.home_member)};
}

static std::string recover_with(const std::string& online, bool home_now);
std::string recover(const std::string& online) {
    return recover_with(online, env("FFCC_NET_VISIT_HOME") && !std::strcmp(env("FFCC_NET_VISIT_HOME"), "1"));
}

static std::string recover_with(const std::string& online, bool home_now) {
    Journal j;
    const std::string jp = journal_path(online);
    if (!sf::exists(jp)) return "";
    if (!journal_read(jp, j)) return "the visit journal " + jp + " can't be read: left as it is";
    if (sf::exists(done_path(online, j))) return apply_return(online, j);   // a visit already home: only closed
    if (j.state == 0) {   // merged, never saved: nothing to carry, the home untouched
        std::remove(jp.c_str());
        return "the last visit (session " + std::to_string(j.session) + ") made no save: nothing to carry home";
    }
    if (j.stay && j.state == 1) {   // a long visit, away between sessions
        Bytes img, file, dat;
        const std::string why = home_open(j, img, file, dat);
        if (why.empty() && j.away_marked && !sf::is_away(dat, j.home_member))
            return apply_return(online, j);   // revived at home meanwhile: given up (apply_return closes it)
        if (home_now) {   // `--saves-recover --visit-home`: it comes home without its host (its last confirmed gains)
            j.stay = 0;
            return apply_return(online, j) + " (brought home without a session: the host's village keeps a guest copy that "
                                             "can't come home again; its player can delete it in the game)";
        }
        if (why.empty() && !j.away_marked) {   // a crash between the journal and the home's away flag
            if (std::string w = mark_home(online, j); w.empty()) journal_write(jp, j);
        }
        ffcc::status::set("net_visit_away", 1LL);
        return std::string("a long visit is going on: ") + (why.empty() ? sf::member_name(dat, j.home_member) : "the character") +
               " stays in another village (visit " + visit_key(j) + "); the next visit session continues it (without "
               "--visit-stay it comes home at that session's end), `ffcc --saves-recover --visit-home` brings it home "
               "without a session (" + jp + ")";
    }
    return apply_return(online, j);
}

// --- the selftest ---------------------------------------------------------------------------------------
int selftest(const char* card, const char* out_path) {
    std::string json = "{";
    bool all = true;
    auto row = [&](const std::string& name, bool ok, const std::string& detail) {
        all = all && ok;
        std::string d;
        for (char c : detail) d += (c == '"' || c == '\\') ? '\'' : c;
        json += std::string(json.size() > 1 ? ",\n " : "\n ") + "\"" + name + "\": {\"ok\": " + (ok ? "true" : "false") + ", \"detail\": \"" + d + "\"}";
    };
    Bytes img, file;
    std::string why;
    if (!sf::read_file(card, img) || !sf::get_ffcc(img, file, &why)) {
        std::fprintf(stderr, "[saves] %s: %s\n", card, why.c_str());
        return 2;
    }
    Bytes save[sf::kSaves];
    int nsaves = 0;
    {   // every save decodes, its CRC holds, every member passes the sanity checks, encode gives the bytes back
        std::string bad;
        int members = 0;
        for (int n = 0; n < sf::kSaves; ++n) {
            if (!sf::decode(sf::slot_bytes(file, n), save[n])) continue;
            ++nsaves;
            if (!sf::crc_ok(save[n])) bad += "save " + std::to_string(n) + " crc; ";
            if (sf::encode(save[n]) != sf::slot_bytes(file, n)) bad += "save " + std::to_string(n) + " round trip; ";
            for (int m = 0; m < sf::kMembers; ++m)
                if (sf::member_exists(save[n], m)) {
                    ++members;
                    if (std::string w = sf::check_member(save[n], m); !w.empty()) bad += w + "; ";
                }
        }
        row("decode", nsaves > 0 && bad.empty(), std::to_string(nsaves) + " saves, " + std::to_string(members) + " members " + bad);
    }
    if (nsaves == 0) return 2;
    {   // the one save: the card's file as a .gci (card.py extract), the card built back from it (card.py build,
        // the copy counter kept) equal to the card byte for byte when the card is card.py's (the corpus card), the
        // .gci out of that card equal again, the blank card's hash (the caller compares it with card.py build([]))
        // and the refusals (a cut .gci, a .gci whose entry disagrees with its size, a card with no FFCC file)
        Bytes gci, built, back, blank, cut;
        std::string w1, w2, w3;
        const bool got = sf::gci_from_card(img, gci, &w1);
        const bool made = got && sf::card_from_gci(&gci, built, &w2);
        const bool again = made && sf::gci_from_card(built, back, &w3);
        sf::card_from_gci(nullptr, blank);
        cut = gci;
        if (!cut.empty()) cut.resize(cut.size() - 100);
        Bytes wrong = gci;
        if (wrong.size() > 0x39) wrong[0x39] ^= 1;   // the entry's block count
        Bytes none;
        const bool refusals = !sf::card_from_gci(&cut, none) && !sf::card_from_gci(&wrong, none) && !sf::gci_from_card(blank, none);
        row("shared_card_extract", got && gci.size() == 0x40 + 22 * 0x2000, got ? std::to_string(gci.size()) + " bytes" : w1);
        row("shared_card_build_equal", made && built == img,
            "built " + sf::hex64(sf::fnv64(built)) + " vs the card " + sf::hex64(sf::fnv64(img)) + (made ? "" : " " + w2));
        row("shared_card_round_trip", again && back == gci, again ? "" : w3);
        row("shared_card_blank", blank.size() == 0x1000000 && blank == sf::blank_card(), "blank " + sf::hex64(sf::fnv64(blank)));
        row("shared_card_refusals", refusals, "cut, wrong count, no file");
    }
    // the fixture: the host's village = save 0; a friend's save = save 1 as another data (m_mcRandom changed)
    Bytes host = save[0], friend_ = save[1].empty() ? save[0] : save[1];
    sf::put<uint32_t>(friend_, sf::sd::mc_random, sf::get<uint32_t>(friend_, sf::sd::mc_random) ^ 0x2A5Au);
    sf::fix_crc(friend_, 0x1234);
    {   // the port's copy out equals the game's Odekake (mode 1) on every member, but m_random / m_crc
        int compared = 0, equal = 0, slot = -1;
        std::string w = sf::check_visit(host, friend_, 0, &slot);
        std::string firstdiff;
        bool game = true;
        for (int m = 0; m < sf::kMembers && w.empty(); ++m) {
            if (!sf::member_exists(friend_, m)) continue;
            Bytes a = host, b = host, src = friend_;
            sf::visit_out(a, slot, friend_, m, 7);
            if (!port_saves_game_odekake(1, src.data(), m, b.data(), slot)) {
                game = false;
                break;
            }
            ++compared;
            size_t d = SIZE_MAX;
            for (size_t i = 0; i < sf::kDatBytes && d == SIZE_MAX; ++i)
                if (i < sf::sd::random || i >= sf::sd::crc + 4)
                    if (a[i] != b[i]) d = i;
            if (d == SIZE_MAX) ++equal;
            else if (firstdiff.empty()) firstdiff = "member " + std::to_string(m) + " byte 0x" + sf::hex64(d).substr(10);
            // the game's own: the home record marked away (the port's one-session visit doesn't)
            if (!src[sf::member(m) + sf::cd::is_away]) firstdiff += " (the game didn't mark the home away)";
        }
        row("visit_out_vs_game", w.empty() && (!game || (compared > 0 && equal == compared)),
            w.empty() ? (game ? std::to_string(equal) + "/" + std::to_string(compared) + " members equal " + firstdiff
                              : std::string("the game's Odekake not linked (skeleton): not compared"))
                      : w);
        // the game's return half on the visited save (mode 0's src side) vs strip_guest
        if (w.empty() && game) {
            Bytes a = host, b = host, home = friend_;
            sf::visit_out(a, slot, friend_, 0, 7);
            b = a;
            sf::strip_guest(a, slot, 9);
            port_saves_game_odekake(0, b.data(), slot, home.data(), 0);
            size_t d = SIZE_MAX;
            for (size_t i = 0; i < sf::kDatBytes && d == SIZE_MAX; ++i)
                if (i < sf::sd::random || i >= sf::sd::crc + 4)
                    if (a[i] != b[i]) d = i;
            row("strip_vs_game", d == SIZE_MAX, d == SIZE_MAX ? "equal" : "byte 0x" + sf::hex64(d).substr(10));
            // the home record marked away = the game's Odekake mode 1 on its own save, then McCtrl::ChkParty
            // (the game's write of that save); member 0 put in the party first so ChkParty has one to take out
            Bytes src = friend_, dst = host, mine = friend_;
            sf::put<int32_t>(src, sf::sd::party, 0);
            sf::put<int32_t>(mine, sf::sd::party, 0);
            port_saves_game_odekake(1, src.data(), 0, dst.data(), slot);
            for (int i = 0; i < 4; ++i)
                if (sf::get<int32_t>(src, sf::sd::party + 4 * size_t(i)) == 0) sf::put<int32_t>(src, sf::sd::party + 4 * size_t(i), -1);
            const int cleared = sf::mark_away(mine, 0, 7);
            size_t e = SIZE_MAX;
            for (size_t i = 0; i < sf::kDatBytes && e == SIZE_MAX; ++i)
                if (i < sf::sd::random || i >= sf::sd::crc + 4)
                    if (src[i] != mine[i]) e = i;
            row("mark_away_vs_game", e == SIZE_MAX && sf::is_away(mine, 0) && cleared >= 1 && sf::crc_ok(mine),
                (e == SIZE_MAX ? "equal" : "byte 0x" + sf::hex64(e).substr(10)) + std::string(", party slots cleared ") +
                    std::to_string(cleared));
        }
    }
    {   // the refusals
        int slot;
        Bytes bad = friend_;
        bad[sf::member(0) + sf::cd::gil] ^= 0x40;   // not re-CRC'd
        const bool crc = !sf::check_visit(host, bad, 0, &slot).empty();
        bad = friend_;
        sf::put<int16_t>(bad, sf::member(0) + sf::cd::items, 0x1234);
        sf::fix_crc(bad, 1);
        const bool item = !sf::check_visit(host, bad, 0, &slot).empty();
        Bytes full = host;
        for (int m = 0; m < sf::kMembers; ++m)
            if (!sf::member_exists(full, m)) std::memcpy(full.data() + sf::member(m), host.data() + sf::member(0), sf::kChar);
        sf::fix_crc(full, 1);
        const bool fullr = !sf::check_visit(full, friend_, 0, &slot).empty();
        const bool same = !sf::check_visit(host, save[0], 0, &slot).empty();
        row("refusals", crc && item && fullr && same,
            std::string("bad crc ") + (crc ? "refused" : "ALLOWED") + ", item id " + (item ? "refused" : "ALLOWED") + ", full village " +
                (fullr ? "refused" : "ALLOWED") + ", same data " + (same ? "refused" : "ALLOWED"));
    }
    {   // every category comes home: v1 = v0 + an item (equipped), gil, an artifact, two letters, an event flag
        // and word, a food like; and an equipped item sold
        int slot = 0;
        sf::check_visit(host, friend_, 0, &slot);
        Bytes village = host;
        sf::visit_out(village, slot, friend_, 0, 7, true);   // the family bonds along
        const size_t c = sf::member(slot), h = sf::member(0);
        uint8_t fb_home[sf::kBondBlock], fb_out[sf::kBondBlock];
        sf::bonds_get(friend_, 0, fb_home);
        sf::bonds_get(village, slot, fb_out);
        row("visit_out_family", !std::memcmp(fb_home, fb_out, sf::kBondBlock),
            "the member's family bonds in the host's save equal its own (" + std::to_string(fb_home[1]) + "," +
                std::to_string(fb_home[2]) + ",... at [0][1..])");
        uint8_t fb1[sf::kBondBlock];
        std::memcpy(fb1, fb_out, sf::kBondBlock);
        fb1[1] = uint8_t(fb1[1] + 5);   // a bond grew during the visit
        Bytes v0(village.begin() + c, village.begin() + c + sf::kChar), v1 = v0;
        auto p16 = [&](Bytes& r, size_t off, int16_t v) { std::memcpy(r.data() + off, &v, 2); };
        auto g16 = [&](const Bytes& r, size_t off) { int16_t v; std::memcpy(&v, r.data() + off, 2); return v; };
        auto g32 = [&](const Bytes& r, size_t off) { int32_t v; std::memcpy(&v, r.data() + off, 4); return v; };
        int free1 = -1;   // a slot free in v1 (any but the equipped)
        for (int s = sf::kItems - 1; s >= 0 && free1 < 0; --s)
            if (g16(v1, sf::cd::items + 2 * s) <= 0) free1 = s;
        p16(v1, sf::cd::items + 2 * free1, 0x0009);              // a weapon
        p16(v1, sf::cd::equip + 0, int16_t(free1));               // equipped as the weapon
        const int16_t old_weapon_slot = g16(v0, sf::cd::equip);   // the old weapon sold
        if (old_weapon_slot >= 0) p16(v1, sf::cd::items + 2 * old_weapon_slot, -1);
        int32_t gil = 1234;
        std::memcpy(v1.data() + sf::cd::gil, &gil, 4);
        uint32_t art;
        std::memcpy(&art, v1.data() + sf::cd::artifacts + 8, 4);
        int bit = 0;
        while (bit < 32 && (art >> bit & 1)) ++bit;
        art |= 1u << bit;
        std::memcpy(v1.data() + sf::cd::artifacts + 8, &art, 4);
        std::memcpy(v1.data() + sf::cd::letters, friend_.data() + sf::member(0) + sf::cd::letters, 2 * sf::cd::letter_bytes);
        int32_t two = 2;
        std::memcpy(v1.data() + sf::cd::letter_count, &two, 4);
        v1[sf::cd::evt_flags + 200] ^= 0x10;
        p16(v1, sf::cd::evt_words + 2 * 200, 77);
        p16(v1, sf::cd::food + 2, 55);
        Bytes home = friend_;
        const Bytes before = home;
        home[h + sf::cd::is_away] = 1;   // a long visit's home: the return clears it
        const sf::ReturnReport r = sf::visit_return(home, 0, v0.data(), v1.data(), fb_out, fb1);
        const int16_t eq = g16(home, h + sf::cd::equip);
        std::string miss;
        if (home[h + sf::cd::is_away]) miss += "away-flag ";
        if (home[sf::link_at(0, 0, 0, 1)] != uint8_t(before[sf::link_at(0, 0, 0, 1)] + 5)) miss += "family-bond ";
        if (eq < 0 || g16(home, h + sf::cd::items + 2 * eq) != 0x0009) miss += "item/equipment ";
        if (old_weapon_slot >= 0 && g16(home, h + sf::cd::items + 2 * old_weapon_slot) == g16(before, h + sf::cd::items + 2 * old_weapon_slot) &&
            eq != old_weapon_slot)
            miss += "sold-item ";
        if (g32(home, h + sf::cd::gil) != g32(before, h + sf::cd::gil) + 1234) miss += "gil ";
        uint32_t art2;
        std::memcpy(&art2, home.data() + h + sf::cd::artifacts + 8, 4);
        if (!(art2 >> bit & 1)) miss += "artifact ";
        if (g32(home, h + sf::cd::letter_count) != std::min(100, g32(before, h + sf::cd::letter_count) + 2) ||
            std::memcmp(home.data() + h + sf::cd::letters, v1.data() + sf::cd::letters, 2 * sf::cd::letter_bytes))
            miss += "letters ";
        if (home[h + sf::cd::evt_flags + 200] != (before[h + sf::cd::evt_flags + 200] ^ 0x10)) miss += "event-flag ";
        if (g16(home, h + sf::cd::evt_words + 400) != 77 || g16(home, h + sf::cd::evt_words + 10) != 0x0C) miss += "event-word ";
        if (g16(home, h + sf::cd::food + 2) != 55) miss += "food ";
        int count = 0;
        for (int s = 0; s < sf::kItems; ++s) count += g16(home, h + sf::cd::items + 2 * s) > 0;
        if (count != g16(home, h + sf::cd::item_count)) miss += "item-count ";
        row("return_categories", miss.empty(), miss.empty() ? r.text() : "missing: " + miss + "(" + r.text() + ")");
        // the overflow: a home whose 64 slots are full gets the equipped one only where the sold one left room
        Bytes fullhome = before;
        for (int s = 0; s < sf::kItems; ++s)
            if (g16(fullhome, h + sf::cd::items + 2 * s) <= 0) p16(fullhome, h + sf::cd::items + 2 * s, 0x0130);
        Bytes v1b = v1;
        int free2 = -1;
        for (int s = 0; s < sf::kItems && free2 < 0; ++s)
            if (s != free1 && g16(v1b, sf::cd::items + 2 * s) <= 0) free2 = s;
        p16(v1b, sf::cd::items + 2 * free2, 0x0131);   // a second, unequipped gain
        const sf::ReturnReport r2 = sf::visit_return(fullhome, 0, v0.data(), v1b.data());
        const int16_t eq2 = g16(fullhome, h + sf::cd::equip);
        const bool over_ok = old_weapon_slot >= 0 ? (r2.items_added == 1 && r2.items_dropped == 1 && eq2 >= 0 &&
                                                     g16(fullhome, h + sf::cd::items + 2 * eq2) == 0x0009 && r2.dropped_ids.size() == 1 &&
                                                     r2.dropped_ids[0] == 0x0131)
                                                  : r2.items_dropped == 2;
        row("return_overflow", over_ok, r2.text());
        // the letter cap: 99 at home + 2 new = 100, the oldest dropped
        Bytes lhome = before;
        int32_t ninety9 = 99;
        std::memcpy(lhome.data() + h + sf::cd::letter_count, &ninety9, 4);
        const sf::ReturnReport r3 = sf::visit_return(lhome, 0, v0.data(), v1.data());
        row("return_letter_cap", g32(lhome, h + sf::cd::letter_count) == 100 && r3.letters_dropped == 1 && r3.letters_added == 2, r3.text());
        // the journal: applied once; applied again (a crash before closing, a rejoin) changes nothing
        {
            const char* tmp = env("FFCC_SAVES_SELFTEST_DIR");
            const std::string dir = tmp ? tmp : join(".", "saves-selftest");
            sf::make_dirs(dir);
            const std::string hp = join(dir, "home.gci");
            Bytes gci(sf::kGciHeader, 0);
            std::memcpy(gci.data(), "GCCE", 4);
            Bytes f2 = file;
            sf::set_slot(f2, 1, sf::encode(friend_));
            gci.insert(gci.end(), f2.begin(), f2.end());
            sf::write_file_atomic(hp, gci);
            Journal j;
            j.state = 1, j.session = 4242, j.kind = 0, j.home_save = 1, j.home_member = 0, j.into_save = 0, j.into_slot = slot;
            j.home_hash = sf::fnv64(sf::slot_bytes(f2, 1));
            j.char_id = sf::get<uint32_t>(friend_, h + sf::cd::char_id);
            j.home_path = hp;
            j.v0 = v0, j.v1 = v1;
            journal_write(journal_path(dir), j);
            const std::string r1 = recover(dir);
            Bytes after1;
            sf::read_file(hp, after1);
            // a second journal for the same session in state 2 (the crash before closing): only closed
            Journal j2 = j;
            Bytes f3, d3;
            sf::get_ffcc(after1, f3);
            j2.state = 2, j2.result_hash = sf::fnv64(sf::slot_bytes(f3, 1));
            journal_write(journal_path(dir), j2);
            const std::string r2s = recover(dir);
            Bytes after2;
            sf::read_file(hp, after2);
            sf::decode(sf::slot_bytes(f3, 1), d3);
            const bool once = after1 == after2 && g32(d3, h + sf::cd::gil) == g32(before, h + sf::cd::gil) + 1234 &&
                              !sf::exists(journal_path(dir)) && sf::crc_ok(d3);
            row("journal_idempotent", once, r1 + " | " + r2s);
            // state 0 (killed before any save): the home untouched, the journal closed
            Journal j0 = j;
            j0.state = 0;
            journal_write(journal_path(dir), j0);
            recover(dir);
            Bytes after3;
            sf::read_file(hp, after3);
            row("journal_no_save", after3 == after2 && !sf::exists(journal_path(dir)), "home unchanged, journal closed");
        }
        // a long visit's journal between sessions (the friend's save 1 member 0 as the home record)
        {
            const char* tmp = env("FFCC_SAVES_SELFTEST_DIR");
            const std::string dir = join(tmp ? tmp : join(".", "saves-selftest"), "long");
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
            sf::make_dirs(dir);
            const std::string hp = join(dir, "home.gci");
            Bytes gci(sf::kGciHeader, 0);
            std::memcpy(gci.data(), "GCCE", 4);
            Bytes f2 = file, home0 = friend_;
            sf::put<int32_t>(home0, sf::sd::party, 0);   // in the party: the away mark takes it out (ChkParty)
            sf::fix_crc(home0, 0x55);
            sf::set_slot(f2, 1, sf::encode(home0));
            gci.insert(gci.end(), f2.begin(), f2.end());
            sf::write_file_atomic(hp, gci);
            auto home_dat = [&]() {
                Bytes img, f, d;
                sf::read_file(hp, img);
                sf::get_ffcc(img, f);
                sf::decode(sf::slot_bytes(f, 1), d);
                return d;
            };
            Journal L;
            L.state = 1, L.stay = 1, L.session = 5151, L.visit_id = 0xABCDEF12345ull, L.kind = 0, L.home_save = 1, L.home_member = 0;
            L.char_id = sf::get<uint32_t>(friend_, h + sf::cd::char_id);
            L.home_path = hp;
            L.v0 = v0, L.v1 = v1;
            journal_write(journal_path(dir), L);
            Bytes jbytes;
            sf::read_file(journal_path(dir), jbytes);
            // between sessions: the home marked away (once), the journal kept
            const std::string r1 = recover_with(dir, false);
            const Bytes d1 = home_dat();
            Bytes img1;
            sf::read_file(hp, img1);
            const std::string r2 = recover_with(dir, false);
            Bytes img2;
            sf::read_file(hp, img2);
            Journal L1;
            journal_read(journal_path(dir), L1);
            size_t other = SIZE_MAX;   // the only changes: the away flag, the party slot, m_random / m_crc
            for (size_t i = 0; i < sf::kDatBytes && other == SIZE_MAX; ++i)
                if (d1[i] != home0[i] && i != h + sf::cd::is_away && !(i >= sf::sd::party && i < sf::sd::party + 16) &&
                    !(i >= sf::sd::random && i < sf::sd::crc + 4))
                    other = i;
            const bool away_ok = sf::is_away(d1, 0) && sf::crc_ok(d1) && sf::get<int32_t>(d1, sf::sd::party) == -1 &&
                                 other == SIZE_MAX && img1 == img2 && sf::exists(journal_path(dir)) && L1.away_marked == 1;
            row("long_away", away_ok, r1 + (other == SIZE_MAX ? "" : " | other byte 0x" + sf::hex64(other).substr(10)));
            // revived at home (the game's way to give up a visit): nothing comes home, the journal closed
            Bytes jmarked;
            sf::read_file(journal_path(dir), jmarked);
            Bytes revived = d1;
            revived[h + sf::cd::is_away] = 0;
            sf::fix_crc(revived, 0x66);
            {
                Bytes img, f;
                sf::read_file(hp, img);
                sf::get_ffcc(img, f);
                sf::set_slot(f, 1, sf::encode(revived));
                sf::put_ffcc(img, f);
                sf::write_file_atomic(hp, img);
            }
            Bytes imgr;
            sf::read_file(hp, imgr);
            const std::string rr = recover_with(dir, false);
            Bytes imgr2;
            sf::read_file(hp, imgr2);
            row("long_revived", imgr == imgr2 && !sf::exists(journal_path(dir)), rr);
            // brought home without a session (--visit-home): applied once, the away flag cleared
            sf::write_file_atomic(hp, img1);
            sf::write_file_atomic(journal_path(dir), jmarked);
            const std::string rh = recover_with(dir, true);
            const Bytes dh = home_dat();
            const bool home_ok = !sf::is_away(dh, 0) && sf::crc_ok(dh) && g32(dh, h + sf::cd::gil) == g32(home0, h + sf::cd::gil) + 1234 &&
                                 !sf::exists(journal_path(dir));
            row("long_home_now", home_ok, rh);
            // the planted replay: the journal of that visit put back (a restored backup): only closed
            Bytes imgh;
            sf::read_file(hp, imgh);
            sf::write_file_atomic(journal_path(dir), jbytes);
            const std::string rp = recover_with(dir, false);
            Bytes imgp;
            sf::read_file(hp, imgp);
            row("journal_replay", imgp == imgh && !sf::exists(journal_path(dir)), rp);
        }
    }
    {   // the village lineage: newest wins, a fork is a fork
        Lineage a{"00000000000000aa", 0, 1, 0, {1}};
        Lineage b = a;
        lin_advance(b, 2);
        Lineage c = a;
        lin_advance(c, 3);
        Lineage d = lin_unwire(lin_wire(b));
        const bool ok = order(a, b) == Order::SecondNewer && order(b, a) == Order::FirstNewer && order(b, c) == Order::Fork &&
                        order(b, d) == Order::Same && d.gen == 1 && d.parent == 1;
        row("lineage", ok, "linear newer, fork, wire round trip");
    }
    json += "\n}\n";
    if (out_path) {
        if (FILE* f = std::fopen(out_path, "w")) {
            std::fputs(json.c_str(), f);
            std::fclose(f);
        }
    } else {
        std::fputs(json.c_str(), stdout);
    }
    return all ? 0 : 1;
}

}  // namespace ffcc::saves
