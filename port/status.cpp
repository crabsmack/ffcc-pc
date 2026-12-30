// port/status.cpp: see status.h.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "status.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace {
struct Value {
    enum Kind { Num, Str, List, Map, StrMap } kind = Num;
    long long num = 0;
    std::string str;
    std::vector<std::string> list;
    std::map<std::string, long long> map;
    std::map<std::string, std::string> strs;
};

struct State {
    SRWLOCK lock = SRWLOCK_INIT;
    std::map<std::string, Value> values;
};

State& state() {
    static State* s = new State;   // never destroyed: flush runs from atexit and crash paths
    return *s;
}

struct Guard {
    SRWLOCK* l;
    explicit Guard(SRWLOCK* x) : l(x) { AcquireSRWLockExclusive(l); }
    ~Guard() { ReleaseSRWLockExclusive(l); }
};

void escape(std::string& out, const std::string& s) {
    out += '"';
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += static_cast<char>(c); }
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); out += b; }
        else out += static_cast<char>(c);
    }
    out += '"';
}

std::string render(const std::map<std::string, Value>& values) {
    std::string out = "{";
    bool first = true;
    for (const auto& [k, v] : values) {
        out += first ? "\n " : ",\n ";
        first = false;
        escape(out, k);
        out += ": ";
        switch (v.kind) {
        case Value::Num: out += std::to_string(v.num); break;
        case Value::Str: escape(out, v.str); break;
        case Value::List: {
            out += '[';
            for (size_t i = 0; i < v.list.size(); ++i) {
                if (i) out += ", ";
                escape(out, v.list[i]);
            }
            out += ']';
            break;
        }
        case Value::Map: {
            out += '{';
            bool f2 = true;
            for (const auto& [n, c] : v.map) {
                if (!f2) out += ", ";
                f2 = false;
                escape(out, n);
                out += ": " + std::to_string(c);
            }
            out += '}';
            break;
        }
        case Value::StrMap: {
            out += '{';
            bool f2 = true;
            for (const auto& [n, s] : v.strs) {
                if (!f2) out += ", ";
                f2 = false;
                escape(out, n);
                out += ": ";
                escape(out, s);
            }
            out += '}';
            break;
        }
        }
    }
    out += "\n}\n";
    return out;
}

void at_exit() { ffcc::status::flush(); }

void ensure_atexit() {
    static bool done = [] { std::atexit(at_exit); return true; }();
    (void)done;
}
}  // namespace

namespace ffcc::status {

void set(const char* key, long long v) {
    ensure_atexit();
    auto& s = state();
    Guard g(&s.lock);
    Value& x = s.values[key];
    x.kind = Value::Num;
    x.num = v;
}

void set(const char* key, const char* str) {
    ensure_atexit();
    auto& s = state();
    Guard g(&s.lock);
    Value& x = s.values[key];
    x.kind = Value::Str;
    x.str = str ? str : "";
}

void push(const char* list_key, const char* item) {
    ensure_atexit();
    auto& s = state();
    Guard g(&s.lock);
    Value& x = s.values[list_key];
    x.kind = Value::List;
    x.list.emplace_back(item ? item : "");
}

void count(const char* map_key, const char* name, long long delta) {
    ensure_atexit();
    auto& s = state();
    Guard g(&s.lock);
    Value& x = s.values[map_key];
    x.kind = Value::Map;
    x.map[name ? name : "?"] += delta;
}

void put(const char* map_key, const char* name, const char* value) {
    ensure_atexit();
    auto& s = state();
    Guard g(&s.lock);
    Value& x = s.values[map_key];
    x.kind = Value::StrMap;
    x.strs[name ? name : "?"] = value ? value : "";
}

void flush() {
    const char* path = std::getenv("FFCC_STATUS_JSON");
    if (!path || !*path) return;
    auto& s = state();
    // a crash may arrive while another thread holds the lock: try for a while, then give up
    bool locked = false;
    for (int i = 0; i < 200 && !locked; ++i) {
        locked = TryAcquireSRWLockExclusive(&s.lock);
        if (!locked) Sleep(5);
    }
    if (!locked) return;
    const std::string text = render(s.values);
    ReleaseSRWLockExclusive(&s.lock);
    if (FILE* f = std::fopen(path, "wb")) {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
    }
}

}  // namespace ffcc::status
