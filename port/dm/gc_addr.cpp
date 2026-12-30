// The out-of-line half of port/dm/gc_ptr.h: GCAddr failures and the per-format swap registry.
//
// Status keys (port/status.h, written to $FFCC_STATUS_JSON at exit; tools/port/run.py reads them):
//   gcaddr_aborts        pointers at or above 4 GB stored to a 32-bit slot (0 in a good boot)
//   unswapped_formats    each extension the game opened with no swapping loader registered, once
//   formats_opened       {".ext": files opened}
// $FFCC_GCADDR=abort (default) aborts at the first GCAddr failure, after flushing the status;
// =log reports each failure on stderr and continues with the truncated value.
#include "gc_ptr.h"

#if __has_include("../status.h")
#include "../status.h"
#else
namespace ffcc::status {   // W5's interface (port/status.h), declared here until it lands
void set(const char* key, long long v);
void set(const char* key, const char* s);
void push(const char* list_key, const char* item);
void count(const char* map_key, const char* name, long long delta);
void flush();
}  // namespace ffcc::status
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace {

std::mutex g_mu;
long long g_gcaddr_failures = 0;
int g_gcaddr_mode = -1;   // -1 unread, 0 abort, 1 log

std::unordered_set<std::string>& swapped() {
    static std::unordered_set<std::string> s;
    return s;
}
std::unordered_set<std::string>& reported() {
    static std::unordered_set<std::string> s;
    return s;
}

std::string ext_of(const char* path) {
    if (!path) {
        return "";
    }
    const char* dot = nullptr;
    for (const char* c = path; *c; c++) {
        if (*c == '.') {
            dot = c;
        } else if (*c == '/' || *c == '\\') {
            dot = nullptr;
        }
    }
    std::string e = dot ? dot : "";
    for (char& c : e) {
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
    }
    return e.empty() ? std::string("(none)") : e;
}

std::string norm(const char* ext) {
    std::string e = ext ? ext : "";
    if (!e.empty() && e[0] != '.') {
        e.insert(e.begin(), '.');
    }
    for (char& c : e) {
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
    }
    return e;
}

}  // namespace

extern "C" void port_dm_gcaddr_fail(const void* p) {
    long long n;
    int mode;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        n = ++g_gcaddr_failures;
        if (g_gcaddr_mode < 0) {
            const char* m = std::getenv("FFCC_GCADDR");
            g_gcaddr_mode = (m && std::strcmp(m, "log") == 0) ? 1 : 0;
        }
        mode = g_gcaddr_mode;
    }
    ffcc::status::set("gcaddr_aborts", n);
    std::fprintf(stderr, "[port] GCAddr: pointer %p does not fit a 32-bit slot (failure %lld)\n", p, n);
    if (mode == 0) {
        ffcc::status::flush();
        std::fflush(stderr);
        std::abort();
    }
}

// gc_color32's planted control (FFCC_PLANT=color_le, set by port/runtime/runtime.cpp's init)
extern "C" int port_plant_color_le = 0;
// gc_color32's census (FFCC_COLOR32_LOG=1, runtime.cpp's init; gc_ptr.h): calls per site, the
// asymmetric words (x64 load != the console's) per site and the row of each site's first one
extern "C" int port_color32_log = 0;
extern "C" long long (*port_color32_row)(void) = nullptr;   // the runtime's current row (runtime.cpp)
extern "C" void port_color32_note(const char* file, int line, gc_u32_t le, gc_u32_t be) {
    struct Spans { long long a = -2, b = -2; int n = 0; std::string text; };
    static std::mutex mu;
    static std::unordered_set<std::string> asym_seen;
    static std::unordered_map<std::string, Spans> spans;
    const char* base = file;
    for (const char* q = file; *q; q++)
        if (*q == '/' || *q == '\\')
            base = q + 1;
    char site[160];
    std::snprintf(site, sizeof site, "%s:%d", base, line);
    ffcc::status::count("color32_calls", site);
    if (le == be)
        return;
    ffcc::status::count("color32_asym", site);
    const long long r = port_color32_row ? port_color32_row() : -1LL;
    std::lock_guard<std::mutex> lk(mu);
    if (asym_seen.insert(site).second) {
        char row[32];
        std::snprintf(row, sizeof row, "%lld", r);
        ffcc::status::put("color32_first_asym_row", site, row);
    }
    // "color32_asym_rows": the rows of each site's asymmetric words as spans "a-b,c-d" (at most 64)
    Spans& s = spans[site];
    if (r == s.b)
        return;
    if (r == s.b + 1) {
        s.b = r;
    } else {
        if (s.n >= 64)
            return;
        if (s.n && s.b != s.a)
            s.text += "-" + std::to_string(s.b);   // close the previous span
        if (s.n)
            s.text += ",";
        s.text += std::to_string(r);
        s.a = s.b = r;
        s.n++;
    }
    std::string out = s.text;
    if (s.b != s.a)
        out += "-" + std::to_string(s.b);   // the open span's end so far
    ffcc::status::put("color32_asym_rows", site, out.c_str());
}
// the planted control (FFCC_PLANT=shadow_efb, runtime.cpp's init): the full-screen shadow map drawn
// in the main EFB again (game/src/p_camera.cpp), clipped at its row 448
extern "C" int port_plant_shadow_efb = 0;

extern "C" long long port_dm_gcaddr_failures(void) {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_gcaddr_failures;
}

extern "C" void port_dm_format_swapped(const char* ext) {
    // may run during static initialization (a loader's registrar object): no status calls here
    std::string e = norm(ext);
    std::lock_guard<std::mutex> lk(g_mu);
    swapped().insert(e);
}

extern "C" int port_dm_format_is_swapped(const char* ext) {
    std::string e = norm(ext);
    std::lock_guard<std::mutex> lk(g_mu);
    return swapped().count(e) ? 1 : 0;
}

extern "C" void port_dm_file_opened(const char* path) {
    std::string e = ext_of(path);
    bool report = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!swapped().count(e)) {
            report = reported().insert(e).second;
        }
    }
    ffcc::status::count("formats_opened", e.c_str(), 1);
    if (report) {
        ffcc::status::push("unswapped_formats", e.c_str());
        std::fprintf(stderr, "[port] unswapped format %s (first: %s)\n", e.c_str(), path ? path : "?");
    }
}
