// port/online/gamelist.cpp (see gamelist.h)
#include "gamelist.h"

#include "portrait.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "joincode.h"
#include "relay_crypto.h"
#include "relays.h"
#include "websocket.h"

namespace ffcc::gamelist {
namespace {

using namespace ffcc::relaycrypto;

constexpr int kGameKind = 13772, kSwapKind = 23772;
constexpr char kTopic[] = "ffcc-pc-game";
constexpr char kPlaying[] = "ffcc-pc-playing";
constexpr int kExpires = 240, kRefresh = 90, kBetweenPosts = 5;
constexpr int kSkew = 900;               // PCs' clocks differ: a post from up to this far ahead still counts
constexpr size_t kMaxEvent = 16 * 1024;  // a relay's message; ours are under 1 KB
constexpr size_t kMaxGames = 100, kMaxPlaying = 50;
constexpr int kMaxPerMinute = 600;       // events from one relay; over it, that relay is dropped

double now_s() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
long long unix_now() { return (long long)time(nullptr); }

// ---- JSON: strict, bounded in depth and size -------------------------------------------------------------
struct Json {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type = NUL;
    bool b = false;
    long long n = 0;   // whole numbers only; another number is refused
    std::string s;
    std::vector<Json> a;
    std::map<std::string, Json> o;

    const Json* get(const char* k, Type t) const {
        if (type != OBJ) return nullptr;
        const auto it = o.find(k);
        return it == o.end() || it->second.type != t ? nullptr : &it->second;
    }
    std::string str(const char* k) const {
        const Json* j = get(k, STR);
        return j ? j->s : "";
    }
    long long num(const char* k, long long def) const {
        const Json* j = get(k, NUM);
        return j ? j->n : def;
    }
};

struct Parser {
    const std::string& t;
    size_t at = 0;
    int nodes = 0;

    void space() {
        while (at < t.size() && (t[at] == ' ' || t[at] == '\t' || t[at] == '\n' || t[at] == '\r')) ++at;
    }
    bool word(const char* w) {
        const size_t n = strlen(w);
        if (t.compare(at, n, w)) return false;
        at += n;
        return true;
    }
    static void utf8(std::string& o, uint32_t c) {
        if (c < 0x80) o += char(c);
        else if (c < 0x800) o += char(0xC0 | c >> 6), o += char(0x80 | (c & 63));
        else if (c < 0x10000) o += char(0xE0 | c >> 12), o += char(0x80 | (c >> 6 & 63)), o += char(0x80 | (c & 63));
        else o += char(0xF0 | c >> 18), o += char(0x80 | (c >> 12 & 63)), o += char(0x80 | (c >> 6 & 63)), o += char(0x80 | (c & 63));
    }
    bool hex4(uint32_t* v) {
        *v = 0;
        for (int i = 0; i < 4; ++i, ++at) {
            const char c = at < t.size() ? t[at] : 0;
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            *v = *v << 4 | uint32_t(d);
        }
        return true;
    }
    bool string(std::string& o) {
        if (at >= t.size() || t[at] != '"') return false;
        for (++at; at < t.size(); ++at) {
            const char c = t[at];
            if (c == '"') return ++at, true;
            if ((unsigned char)c < 0x20) return false;
            if (c != '\\') {
                o += c;
                continue;
            }
            if (++at >= t.size()) return false;
            static const char from[] = "\"\\/bfnrt", to[] = "\"\\/\b\f\n\r\t";
            if (const char* p = t[at] ? strchr(from, t[at]) : nullptr) {
                o += to[p - from];
                continue;
            }
            if (t[at] != 'u') return false;
            uint32_t v, w;
            ++at;
            if (!hex4(&v)) return false;
            if (v >= 0xD800 && v < 0xDC00) {
                if (!word("\\u") || !hex4(&w) || w < 0xDC00 || w > 0xDFFF) return false;
                v = 0x10000 + ((v - 0xD800) << 10) + (w - 0xDC00);
            } else if (v >= 0xDC00 && v < 0xE000) {
                return false;
            }
            utf8(o, v);
            --at;
        }
        return false;
    }
    bool value(Json& j, int depth) {
        if (depth > 6 || ++nodes > 2000) return false;
        space();
        if (at >= t.size()) return false;
        const char c = t[at];
        if (c == '"') return j.type = Json::STR, string(j.s);
        if (c == '[' || c == '{') {
            const bool obj = c == '{';
            const char end = obj ? '}' : ']';
            j.type = obj ? Json::OBJ : Json::ARR;
            ++at, space();
            if (at < t.size() && t[at] == end) return ++at, true;
            for (;;) {
                std::string k;
                Json v;
                if (obj) {
                    space();
                    if (!string(k)) return false;
                    space();
                    if (at >= t.size() || t[at++] != ':') return false;
                }
                if (!value(v, depth + 1)) return false;
                if (obj) j.o[k] = std::move(v);
                else j.a.push_back(std::move(v));
                space();
                if (at >= t.size()) return false;
                if (t[at] == end) return ++at, true;
                if (t[at++] != ',') return false;
            }
        }
        if (c == 't') return j.type = Json::BOOL, j.b = true, word("true");
        if (c == 'f') return j.type = Json::BOOL, word("false");
        if (c == 'n') return word("null");
        const bool neg = c == '-';
        if (neg) ++at;
        const size_t from = at;
        while (at < t.size() && t[at] >= '0' && t[at] <= '9' && at - from < 16) j.n = j.n * 10 + (t[at++] - '0');
        if (neg) j.n = -j.n;
        j.type = Json::NUM;
        return at > from && !(at < t.size() && (t[at] == '.' || t[at] == 'e' || t[at] == 'E' || (t[at] >= '0' && t[at] <= '9')));
    }
};
bool parse(const std::string& t, Json* out) {
    Parser p{t};
    *out = {};
    if (!p.value(*out, 0)) return false;
    p.space();
    return p.at == t.size();
}

// NIP-01's own escapes, so that every reader computes the same id
std::string json_text(const std::string& s) {
    std::string o = "\"";
    for (const char c : s) {
        if (c == '\n') o += "\\n";
        else if (c == '"') o += "\\\"";
        else if (c == '\\') o += "\\\\";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else if (c == '\b') o += "\\b";
        else if (c == '\f') o += "\\f";
        else o += c;
    }
    return o + "\"";
}

// ---- events ----------------------------------------------------------------------------------------------
struct Event {
    std::string id, pub;
    long long at = 0;
    int kind = 0;
    std::vector<std::vector<std::string>> tags;
    std::string content;

    std::string tag(const char* name) const {
        for (const auto& t : tags)
            if (t.size() > 1 && t[0] == name) return t[1];
        return "";
    }
};
std::string tags_text(const std::vector<std::vector<std::string>>& tags) {
    std::string o = "[";
    for (size_t i = 0; i < tags.size(); ++i) {
        o += i ? ",[" : "[";
        for (size_t k = 0; k < tags[i].size(); ++k) o += (k ? "," : "") + json_text(tags[i][k]);
        o += "]";
    }
    return o + "]";
}
Key event_id(const Event& e) {
    return sha256("[0," + json_text(e.pub) + "," + std::to_string(e.at) + "," + std::to_string(e.kind) + "," + tags_text(e.tags) + "," +
                  json_text(e.content) + "]");
}

struct Me {   // this opening's key
    Key secret{}, pub{};
    std::string hex_pub;
    bool ok = false;
    void make() { ok = make_key(&secret, &pub), hex_pub = hex(pub); }
};

// ["EVENT", {...}], "" when it can't be signed
std::string signed_event(const Me& me, Event e) {
    Key aux;
    Sig sig;
    e.pub = me.hex_pub;
    const Key id = event_id(e);
    if (!me.ok || !random_bytes(aux.data(), 32) || !sign(me.secret, id, aux, &sig)) return "";
    return "[\"EVENT\",{\"id\":\"" + hex(id) + "\",\"pubkey\":\"" + e.pub + "\",\"created_at\":" + std::to_string(e.at) + ",\"kind\":" +
           std::to_string(e.kind) + ",\"tags\":" + tags_text(e.tags) + ",\"content\":" + json_text(e.content) + ",\"sig\":\"" +
           hex(sig.data(), 64) + "\"}]";
}

// an event of the wanted kind whose id and signature are right
bool read_event(const Json& j, int kind, Event* e) {
    const Json* tags = j.get("tags", Json::ARR);
    if (!tags || tags->a.size() > 20 || j.num("kind", -1) != kind || !j.get("content", Json::STR)) return false;
    *e = {};
    e->id = j.str("id"), e->pub = j.str("pubkey"), e->at = j.num("created_at", -1), e->kind = kind, e->content = j.str("content");
    for (const Json& t : tags->a) {
        if (t.type != Json::ARR || t.a.size() > 10) return false;
        std::vector<std::string> v;
        for (const Json& s : t.a) {
            if (s.type != Json::STR) return false;
            v.push_back(s.s);
        }
        e->tags.push_back(v);
    }
    Key id, pub;
    Sig sig;
    if (e->at < 0 || !unhex(e->id, id.data(), 32) || !unhex(e->pub, pub.data(), 32) || !unhex(j.str("sig"), sig.data(), 64)) return false;
    return event_id(*e) == id && verify(pub, id, sig);
}

// letters, digits and signs without controls, spaces alone or at the ends; n characters at most
std::string clean(const std::string& s, size_t n) {
    std::string o;
    for (const char c : s) {
        if (o.size() >= n) break;
        if (c > 0x20 && c < 0x7F) o += c;
        else if (c == ' ' && !o.empty() && o.back() != ' ') o += c;
    }
    while (!o.empty() && o.back() == ' ') o.pop_back();
    return o;
}
std::string clean_options(const std::string& s) {   // "name=value,...": the launcher drops what it doesn't know
    for (const char c : s)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("_-=.,+", c)) || !c) return "-";
    return s.empty() || s.size() > 1500 ? "-" : s;
}

bool read_game(const Event& e, long long now, Game* g, bool* open) {
    Json j;
    if (e.content.size() > 4096 || !parse(e.content, &j) || j.num("v", 0) != 1) return false;
    g->playing = e.tag("t") == kPlaying;
    if (!g->playing && e.tag("t") != kTopic) return false;
    const std::string ex = e.tag("expiration");
    if (ex.empty() || ex.size() > 12 || ex.find_first_not_of("0123456789") != std::string::npos) return false;
    // its own end, and never longer than a post of ours lives, whatever it says
    const long long end = std::min(atoll(ex.c_str()), e.at + kExpires);
    if (e.at > now + kSkew || end < now - 120) return false;
    *open = j.num("open", 1) != 0;
    g->id = e.pub;
    if (!*open) return true;
    g->release.clear();
    g->name = clean_name(j.str("name")), g->version = clean(j.str("version"), 40);
    for (const char c : j.str("release"))   // letters and digits: a release's page is found by it
        if (g->release.size() < 12 && (isalnum((unsigned char)c) || c == '.' || c == '-') && (unsigned char)c < 0x7F) g->release += c;
    if (g->release.empty()) g->release = g->version.substr(g->version.compare(0, 5, "ffcc-") ? 0 : 5, 8);
    g->saves = j.str("saves") == "village" ? "village" : "own";
    g->options = clean_options(j.str("options"));
    const long long p = j.num("players", 0), s = j.num("seats", 0);
    if (g->version.empty() || s < 2 || s > 8 || p < 1 || p > s) return false;
    if (g->name.empty()) g->name = "(no name)";
    g->players = (int)p, g->seats = (int)s;
    g->locked = j.num("lock", 0) != 0;
    g->faces.clear();
    if (const Json* f = j.get("faces", Json::ARR))
        for (const Json& x : f->a)
            if ((int)g->faces.size() < g->players)
                g->faces.push_back(x.type == Json::NUM && x.n >= 0 && x.n < portrait::kUnknown ? (int)x.n : (int)portrait::kUnknown);
    g->since = std::max(now - 86400, std::min(now, j.num("since", now)));
    return true;
}

// ---- the connections ---------------------------------------------------------------------------------------
struct Link {
    std::string url, why;
    std::shared_ptr<websocket::Socket> s;
    bool greeted = false;        // our subscriptions went out
    bool listed = false;         // it sent its whole list (EOSE), or it won't
    bool posted = false;         // it took the last post
    double retry_at = 0, quiet_until = 0, minute = 0;
    int fails = 0, events = 0;
};

std::atomic<int> g_closing{0};

struct Net {   // used by one thread
    std::vector<Link> links;
    bool again;   // reconnect (a host, for as long as its room waits)

    Net(const std::vector<std::string>& urls, bool reconnect) : again(reconnect) {
        for (const auto& u : urls) {
            Link l;
            l.url = u;
            links.push_back(std::move(l));
        }
    }
    template <class Greet, class Message>
    void pump(Greet greet, Message message) {
        const double now = now_s();
        for (Link& l : links) {
            if (!l.s) {
                if (now < l.retry_at) continue;
                l.s = websocket::open(l.url);
                l.greeted = l.posted = false, l.events = 0, l.minute = now;
            }
            std::string why, text;
            const auto st = l.s->state(&why);
            if (st == websocket::Socket::OPEN && !l.greeted) l.greeted = true, l.fails = 0, greet(l);
            int n = 0;
            for (; n < 50 && l.s->take(&text); ++n) {
                if (now - l.minute > 60) l.minute = now, l.events = 0;
                if (++l.events > kMaxPerMinute) break;
                Json j;
                if (text.size() > kMaxEvent || !parse(text, &j) || j.type != Json::ARR || j.a.size() < 2 || j.a[0].type != Json::STR) continue;
                message(l, j);
            }
            if (l.events > kMaxPerMinute) l.s->close(), drop(l, "it sends too much", 1e9);
            else if (st == websocket::Socket::CLOSED && n < 50) drop(l, why, again ? std::min(300.0, 10.0 * (1 << std::min(l.fails, 5))) : 1e9);
        }
    }
    void drop(Link& l, const std::string& why, double wait) {
        l.why = why, l.s.reset(), l.posted = false, l.listed = true;
        ++l.fails, l.retry_at = now_s() + wait;
    }
    void send(const std::string& t, bool post = false) {
        for (Link& l : links)
            if (l.s && l.greeted && now_s() >= l.quiet_until) {
                if (post) l.posted = false;
                l.s->send(t);
            }
    }
    Links status() {
        Links k;
        k.total = (int)links.size();
        for (Link& l : links) {
            k.open += l.s && l.greeted, k.waiting += l.s && !l.greeted;
            if (!l.why.empty()) k.why = l.why;
        }
        return k;
    }
    void close() {
        for (Link& l : links)
            if (l.s) l.s->close();
    }
};

std::string swap_event(const Me& me, const Key& conv, const std::string& to, const std::string& text) {
    Event e;
    e.at = unix_now(), e.kind = kSwapKind, e.tags = {{"p", to}}, e.content = encrypt(conv, text);
    return e.content.empty() ? "" : signed_event(me, e);
}
std::string listen_request(const Me& me) {
    return "[\"REQ\",\"swap\",{\"kinds\":[" + std::to_string(kSwapKind) + "],\"#p\":[\"" + me.hex_pub + "\"],\"limit\":20}]";
}
// a swap message for this key: who sent it, what it says
bool read_swap(const Me& me, const Json& ev, std::set<std::string>& seen, Event* e, Key* conv, Json* body) {
    if (seen.size() > 2000 || !seen.insert(ev.str("id")).second) return false;
    Key from;
    std::string text;
    return read_event(ev, kSwapKind, e) && e->tag("p") == me.hex_pub && std::llabs(e->at - unix_now()) <= kSkew &&
           unhex(e->pub, from.data(), 32) && conversation_key(me.secret, from, conv) && decrypt(*conv, e->content, &text) &&
           text.size() < 1024 && parse(text, body) && body->type == Json::OBJ;
}

// ---- the host's side -----------------------------------------------------------------------------------------
struct HostImpl : Host {
    std::mutex m;
    Post want;
    HostStatus st;
    std::vector<std::string> replies;
    std::atomic<bool> closing{false};
    std::vector<std::string> urls;

    void set(const Post& p) override {
        std::lock_guard<std::mutex> g(m);
        want = p;
    }
    HostStatus status() override {
        std::lock_guard<std::mutex> g(m);
        return st;
    }
    std::vector<std::string> take_replies() override {
        std::lock_guard<std::mutex> g(m);
        std::vector<std::string> r;
        r.swap(replies);
        return r;
    }
    void close() override {
        if (!closing.exchange(true)) ++g_closing;
    }

    void run() {
        Me me;
        me.make();
        Net net(urls, true);
        std::set<std::string> seen;
        struct Guest {
            int asks = 0, replies = 0;
        };
        std::map<std::string, Guest> guests;
        std::string last, last_event;
        bool last_playing = false;
        long long last_at = 0;
        const long long since = unix_now();
        double posted_at = -1e9;
        int asked = 0, answered = 0, posts = 0, reply_codes = 0;
        bool shown = false;
        auto make = [&](const Post& p) {
            Event e;
            e.kind = kGameKind, e.at = last_at = std::max(unix_now(), last_at + 1);   // the newer one replaces the older
            std::string faces;
            for (int f : p.faces) faces += (faces.empty() ? "" : ",") + std::to_string(f < 0 ? (int)portrait::kUnknown : f);
            if (p.open) last_playing = p.playing;
            e.tags = {{"t", last_playing ? kPlaying : kTopic}, {"expiration", std::to_string(e.at + (p.open ? kExpires : 60))}};
            e.content = !p.open ? "{\"v\":1,\"open\":0}"
                                : "{\"v\":1,\"name\":" + json_text(clean_name(p.name)) + ",\"version\":" + json_text(p.version) + ",\"release\":" + json_text(p.release) + ",\"players\":" +
                                      std::to_string(p.players) + ",\"seats\":" + std::to_string(p.seats) + ",\"since\":" +
                                      std::to_string(since) + ",\"saves\":" + json_text(p.saves) + ",\"options\":" + json_text(p.options) + ",\"faces\":[" + faces + "]" +
                                      (p.pass.empty() ? "" : ",\"lock\":1") + "}";
            return signed_event(me, e);
        };
        while (me.ok && !closing) {
            Post p;
            {
                std::lock_guard<std::mutex> g(m);
                p = want;
            }
            net.pump(
                [&](Link& l) {
                    l.s->send(listen_request(me));
                    if (shown && !last_event.empty()) l.s->send(last_event);
                },
                [&](Link& l, const Json& j) {
                    const std::string& what = j.a[0].s;
                    if (what == "OK" && j.a.size() >= 3 && j.a[2].type == Json::BOOL) {
                        if (j.a[2].b) {
                            l.posted = true;
                        } else {   // refused (rate, proof of work, sign-in...): leave that relay alone for a while
                            l.why = j.a.size() > 3 ? clean(j.a[3].s, 80) : "it refused the post";
                            l.quiet_until = now_s() + 600;
                        }
                    }
                    if (what != "EVENT" || j.a.size() < 3) return;
                    Event e;
                    Key conv;
                    Json b;
                    if (!read_swap(me, j.a[2], seen, &e, &conv, &b)) return;
                    if (guests.size() >= 64 && !guests.count(e.pub)) return;
                    Guest& who = guests[e.pub];
                    if (b.get("ask", Json::STR)) {
                        ++asked;
                        if (++who.asks > 8) return;   // a guest's own tries, wrong passwords included
                        const bool wrong = !p.pass.empty() && b.str("pass") != p.pass;
                        const std::string say = b.str("ask") != p.version ? "{\"no\":\"version\"}"
                                                : !p.open || p.code.empty() ? "{\"no\":\"full\"}"
                                                : wrong ? "{\"no\":\"password\"}" : "{\"code\":" + json_text(p.code) + "}";
                        const std::string t = swap_event(me, conv, e.pub, say);
                        if (t.empty()) return;
                        answered += p.open && !wrong && b.str("ask") == p.version;
                        net.send(t);
                    } else if (b.get("reply", Json::STR) && who.asks && ++who.replies <= 3 && ++reply_codes <= 32) {
                        std::lock_guard<std::mutex> g(m);
                        replies.push_back(clean(b.str("reply"), 100));
                    }
                });
            const std::string key = p.open ? p.name + "|" + std::to_string(p.players) + "/" + std::to_string(p.seats) + "|" + p.options + p.saves +
                                          "|" + portrait::text(p.faces) + (p.pass.empty() ? "" : "|lock") : "";
            const double now = now_s();
            const bool changed = key != last && now - posted_at >= kBetweenPosts;
            if ((p.open || shown) && (changed || (p.open && now - posted_at >= kRefresh)) && posts < 500) {
                last_event = make(p), last = key, posted_at = now, shown = p.open, ++posts;
                if (!last_event.empty()) net.send(last_event, true);
            }
            {
                std::lock_guard<std::mutex> g(m);
                st.links = net.status(), st.asked = asked, st.answered = answered, st.posted = 0;
                for (const Link& l : net.links) st.posted += l.posted && shown;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        while (!closing) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (shown) {
            net.send(make(Post{}));
            const double end = now_s() + 0.6;
            auto left = [&] {
                size_t n = 0;
                for (Link& l : net.links) n += l.s ? l.s->unsent() : 0;
                return n;
            };
            while (left() && now_s() < end) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            std::this_thread::sleep_for(std::chrono::milliseconds(60));   // written: let it leave before the connection ends
        }
        net.close();
        --g_closing;
    }
};

// ---- the list ---------------------------------------------------------------------------------------------------
struct ListImpl : List {
    std::mutex m;
    std::vector<std::string> urls;
    std::string version;
    std::map<std::string, std::pair<Event, Game>> found;   // by key. Event: its time; kind 0: withdrawn
    Links st;
    bool busy = true;
    JoinStep join;
    std::string my_reply, my_pass;
    std::atomic<bool> closing{false};

    int rank(const Game& g) const { return g.version != version ? 2 : g.playing ? 1 : 0; }
    std::vector<Game> games() override {
        std::lock_guard<std::mutex> g(m);
        std::vector<Game> v;
        const long long now = unix_now();
        for (const auto& [k, x] : found)
            if (x.first.kind && x.first.at + kExpires >= now - 120) v.push_back(x.second);
        std::sort(v.begin(), v.end(), [&](const Game& a, const Game& b) {
            const int x = rank(a), y = rank(b);
            return x != y ? x < y : a.since != b.since ? a.since > b.since : a.id < b.id;
        });
        return v;
    }
    Links links() override {
        std::lock_guard<std::mutex> g(m);
        return st;
    }
    bool loading() override {
        std::lock_guard<std::mutex> g(m);
        return busy;
    }
    void ask(const std::string& id, const std::string& pass) override {
        std::lock_guard<std::mutex> g(m);
        join = {}, join.state = JoinStep::ASKING, join.id = id, my_reply.clear(), my_pass = pass;
    }
    void cancel() override {
        std::lock_guard<std::mutex> g(m);
        join = {};
    }
    JoinStep step() override {
        std::lock_guard<std::mutex> g(m);
        return join;
    }
    void reply(const std::string& code) override {
        std::lock_guard<std::mutex> g(m);
        my_reply = code;
    }
    void close() override { closing = true; }

    void game(const Json& ev) {
        Event e;
        Game g;
        bool open = false;
        const long long now = unix_now();
        {   // one already here: no second check of its signature
            std::lock_guard<std::mutex> l(m);
            const auto it = found.find(ev.str("pubkey"));
            if (it != found.end() && it->second.first.at >= ev.num("created_at", 0)) return;
        }
        if (!read_event(ev, kGameKind, &e) || !read_game(e, now, &g, &open)) return;
        std::lock_guard<std::mutex> l(m);
        if (!found.count(e.pub) && found.size() >= kMaxGames) {   // full: one that can be joined takes another's place
            auto out = found.end();
            for (auto it = found.begin(); it != found.end(); ++it)
                if (!it->second.first.kind || rank(g) < rank(it->second.second)) out = it;
            if (out == found.end()) return;
            found.erase(out);
        }
        e.kind = open, e.content.clear(), e.tags.clear();   // a withdrawn one stays, so that an older copy doesn't bring it back
        found[e.pub] = {e, g};
    }

    void run() {
        Me me;
        me.make();
        Net net(urls, false);
        std::set<std::string> seen;
        Key conv{}, host{};
        std::string asking, replied;
        double ask_at = 0, ask_from = 0;
        int replies = 0;
        auto fail = [&](const char* why, bool password = false) {
            std::lock_guard<std::mutex> g(m);
            if (join.state == JoinStep::ASKING) join.state = JoinStep::FAILED, join.why = why, join.password = password;
        };
        while (!closing) {
            net.pump(
                [&](Link& l) {
                    l.s->send(listen_request(me));
                    l.s->send("[\"REQ\",\"games\",{\"kinds\":[" + std::to_string(kGameKind) + "],\"#t\":[\"" + kTopic + "\"],\"since\":" +
                              std::to_string(unix_now() - kExpires - kSkew) + ",\"limit\":" + std::to_string(kMaxGames) +
                              "},{\"kinds\":[" + std::to_string(kGameKind) + "],\"#t\":[\"" + kPlaying + "\"],\"since\":" +
                              std::to_string(unix_now() - kExpires - kSkew) + ",\"limit\":" + std::to_string(kMaxPlaying) + "}]");
                },
                [&](Link& l, const Json& j) {
                    const std::string& what = j.a[0].s;
                    const std::string sub = j.a[1].type == Json::STR ? j.a[1].s : "";
                    if ((what == "EOSE" || what == "CLOSED") && sub == "games") l.listed = true;
                    if (what == "CLOSED" && j.a.size() > 2) l.why = clean(j.a[2].s, 80);
                    if (what != "EVENT" || j.a.size() < 3) return;
                    if (sub == "games") return game(j.a[2]);
                    Event e;
                    Key c;
                    Json b;
                    if (asking.empty() || j.a[2].str("pubkey") != asking || !read_swap(me, j.a[2], seen, &e, &c, &b)) return;
                    std::vector<JoinAddr> addrs;
                    std::string why;
                    const std::string code = clean(b.str("code"), 100);
                    if (b.str("no") == "password") fail("Incorrect password.", true);
                    else if (b.get("no", Json::STR))
                        fail(b.str("no") == "version" ? "The host plays another version." : "That game is full or has started.");
                    else if (code.compare(0, 4, "FFC-") || !joincode_decode(code, 7000, &addrs, &why)) fail("The host's answer makes no sense.");
                    else {
                        std::lock_guard<std::mutex> g(m);
                        if (join.state == JoinStep::ASKING) join.state = JoinStep::CODE, join.code = code;
                    }
                });
            JoinStep s;
            std::string mine, pass;
            {
                std::lock_guard<std::mutex> g(m);
                st = net.status(), pass = my_pass;
                bool any = false, all = true;
                for (const Link& l : net.links) any |= l.listed && l.s, all &= l.listed;
                busy = !any && !all;   // until a relay sent its list or every one has failed
                s = join, mine = my_reply;
            }
            const double now = now_s();
            if (s.state == JoinStep::ASKING) {
                if (asking != s.id) asking = s.id, ask_at = 0, ask_from = now, replied.clear(), replies = 0;
                if (!me.ok || !unhex(asking, host.data(), 32) || !conversation_key(me.secret, host, &conv)) fail("That game can't be asked.");
                else if (now - ask_from > 15) fail("The host didn't answer. The game may just have closed: refresh the list.");
                else if (now - ask_at > 5) {
                    ask_at = now;
                    if (const std::string t = swap_event(me, conv, asking, "{\"ask\":" + json_text(version) + (pass.empty() ? "" : ",\"pass\":" + json_text(pass)) + "}"); !t.empty()) net.send(t);
                }
            } else if (s.state == JoinStep::CODE) {
                if (!mine.empty() && mine != replied && replies < 3) {
                    replied = mine, ++replies;
                    if (const std::string t = swap_event(me, conv, asking, "{\"reply\":" + json_text(mine) + "}"); !t.empty()) net.send(t);
                }
            } else {
                asking.clear();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        net.close();
    }
};

}  // namespace

std::vector<std::string> relays(const std::string& chosen) {
    std::vector<std::string> v;
    std::string list = chosen;
    if (const char* e = getenv("FFCC_RELAYS")) list = e;
    else if (list.empty() && !getenv("FFCC_LAUNCHER_TEST"))   // a scripted launcher never posts to the public ones
        for (const char* const* r = kRelays; *r; ++r) list += std::string(*r) + ",";
    for (size_t at = 0; at < list.size();) {
        const size_t end = std::min(list.find(',', at), list.size());
        std::string u = list.substr(at, end - at);
        u.erase(std::remove(u.begin(), u.end(), ' '), u.end());
        if (websocket::good_url(u) && v.size() < 5 && std::find(v.begin(), v.end(), u) == v.end()) v.push_back(u);
        at = end + 1;
    }
    return v;
}

std::string clean_name(const std::string& s) { return clean(s, 26); }

std::shared_ptr<Host> host_open(const std::vector<std::string>& r) {
    auto h = std::make_shared<HostImpl>();
    h->urls = r;
    std::thread([h] { h->run(); }).detach();
    return h;
}
std::shared_ptr<List> list_open(const std::vector<std::string>& r, const std::string& version) {
    auto l = std::make_shared<ListImpl>();
    l->urls = r, l->version = version;
    std::thread([l] { l->run(); }).detach();
    return l;
}

void flush(int ms) {
    const double end = now_s() + ms / 1000.0;
    while (g_closing > 0 && now_s() < end) std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

int selftest() {
    std::string why;
    bool ok = relaycrypto::selftest(&why);
    // an event of ours read back; the same with any one byte changed: refused
    Me me;
    me.make();
    Event e, back;
    Game g;
    bool open = false;
    const long long now = unix_now();
    e.kind = kGameKind, e.at = now, e.tags = {{"t", kTopic}, {"expiration", std::to_string(now + 100)}};
    e.content = "{\"v\":1,\"name\":\"\\u202eA\\n \\\"b\\\"\\u0000 c  d\",\"version\":\"x\",\"players\":1,\"seats\":4,\"options\":\"a=b\\n\",\"faces\":[7,8],\"lock\":1}";
    const std::string t = signed_event(me, e);
    Json j;
    auto reads = [&](const std::string& s) {
        return parse(s, &j) && j.type == Json::ARR && j.a.size() == 2 && j.a[0].s == "EVENT" && read_event(j.a[1], kGameKind, &back) &&
               read_game(back, now, &g, &open);
    };
    if (ok && (!reads(t) || g.name != "A \"b\" c d" || g.options != "-" || !open || g.faces != std::vector<int>{7} || !g.locked || g.playing)) ok = false, why = "reading a post back";
    int passed = 0;
    unsigned seed = 1;
    for (size_t i = 0; ok && i < t.size(); ++i) {
        std::string bad = t;
        seed = seed * 1103515245 + 12345;
        bad[i] = char(bad[i] ^ (1 + (seed >> 16) % 127));
        passed += reads(bad);
        passed += reads(t.substr(0, i));
    }
    if (passed) ok = false, why = std::to_string(passed) + " changed posts passed";
    const char* const junk[] = {"", "[", "[[[[[[[[[[[[1]]]]]]]]]]]]", "{\"a\":}", "[\"\\ud800\"]", "[1e9]", "[99999999999999999999]", "[1,]", "\"\\x\"", "[1] 2"};
    for (const char* s : junk)
        if (ok && parse(s, &j)) ok = false, why = std::string("parsed ") + s;
    if (ok && !getenv("FFCC_RELAYS") &&
        (!relays("https://a.b,ws://10.0.0.1,ws://127.0.0.1.x.com").empty() || relays("wss://a.example, wss://a.example,ws://127.0.0.1:1").size() != 2))
        ok = false, why = "relay addresses";
    printf("{\"ok\": %s, \"why\": \"%s\"}\n", ok ? "true" : "false", why.c_str());
    return ok ? 0 : 1;
}

}  // namespace ffcc::gamelist
