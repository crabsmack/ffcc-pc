// port/online/json.h: a JSON reader, strict, bounded in depth and size: the relays' messages (gamelist.cpp), GitHub's answer and
// the packages' manifest.json (updater.cpp).
#pragma once
#include <stdint.h>
#include <string.h>

#include <map>
#include <string>
#include <vector>

namespace ffcc::json {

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
    int most;   // values in all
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
        if (depth > 6 || ++nodes > most) return false;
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
inline bool parse(const std::string& t, Json* out, int most = 2000) {
    Parser p{t, most};
    *out = {};
    if (!p.value(*out, 0)) return false;
    p.space();
    return p.at == t.size();
}

}  // namespace ffcc::json
