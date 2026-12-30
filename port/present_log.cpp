// port/present_log.cpp: the present log (contract in present_log.h).
#include "present_log.h"

#include <aurora/present_readback.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "sdk/port_sdk.h"
#include "status.h"

namespace ffcc::presents {
namespace {

struct Meta {
    long long row = 0;
    uint32_t field = 0;
    const char* kind = "";
};

std::string g_prefix;
long long g_row = 0;
uint32_t g_count = 16;
uint32_t g_pixels = 0;
bool g_armed = false;     // the stream has been requested
bool g_done = false;      // every item collected (or the request refused)
uint64_t g_seq = 0;       // our count of aurora_end_frame calls (Aurora's present sequence)
uint64_t g_first = 0;     // the first present of the stream
uint32_t g_logged = 0;
long long g_mismatch = 0;
std::unordered_map<uint64_t, Meta> g_meta;
// the present a screenshot wants from the stream (covers/want/take)
uint64_t g_want = UINT64_MAX;
int g_wantState = 0;      // 0 waiting, 1 in g_wantPx, -1 failed
std::vector<uint8_t> g_wantPx;
uint32_t g_wantW = 0, g_wantH = 0;
FILE* g_csv = nullptr;
std::vector<uint8_t> g_px;
FILE* g_tiles = nullptr;          // FFCC_PRESENT_TILES
std::vector<uint8_t> g_tile;
uint64_t g_pixFrom = 0;           // FFCC_PRESENT_PIXELS_FROM
uint32_t g_dumped = 0;

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

void collect() {
    if (!g_armed || g_done) return;
    for (;;) {
        uint32_t w = 0, h = 0;
        uint64_t info = 0;
        int r = aurora_present_stream_next(nullptr, 0, &w, &h, &info);
        if (r == 0) return;
        if (r < 0) {
            g_done = true;
            if (g_want != UINT64_MAX && g_wantState == 0) g_wantState = -1;
            ffcc::status::set("present_log_rows", static_cast<long long>(g_logged));
            if (g_csv) std::fflush(g_csv);
            if (g_tiles) std::fflush(g_tiles);
            return;
        }
        const uint64_t seq = info >> 1;
        const bool copied = info & 1;
        const auto it = g_meta.find(seq);
        const Meta m = it != g_meta.end() ? it->second : Meta{-1, 0, "?"};
        if (it == g_meta.end()) ++g_mismatch;
        if (r == 3) {
            std::fprintf(g_csv, "%llu,%lld,%u,%s,%d,failed,,,,,,,\n", static_cast<unsigned long long>(seq), m.row, m.field,
                         m.kind, copied ? 1 : 0);
            ++g_logged;
            if (seq == g_want && g_wantState == 0) g_wantState = -1;
            continue;
        }
        g_px.resize(size_t(w) * h * 4);
        r = aurora_present_stream_next(g_px.data(), g_px.size(), &w, &h, &info);
        if (r != 1) continue;
        if (seq == g_want && g_wantState == 0) {
            g_wantPx = g_px;
            g_wantW = w, g_wantH = h;
            g_wantState = 1;
        }
        uint64_t fnv = 1469598103934665603ull;
        unsigned long long sum[3] = {0, 0, 0};
        unsigned long long lit = 0;
        bool uniform = true;
        const size_t n = size_t(w) * h;
        for (size_t i = 0; i < n; ++i) {
            const uint8_t* p = &g_px[i * 4];
            for (int c = 0; c < 4; ++c) fnv = (fnv ^ p[c]) * 1099511628211ull;
            sum[0] += p[0], sum[1] += p[1], sum[2] += p[2];
            lit += (p[0] > 16 || p[1] > 16 || p[2] > 16) ? 1 : 0;
            uniform = uniform && p[0] == g_px[0] && p[1] == g_px[1] && p[2] == g_px[2];
        }
        const double dn = n ? static_cast<double>(n) : 1.0;
        std::fprintf(g_csv, "%llu,%lld,%u,%s,%d,%016llx,%.2f,%.2f,%.2f,%.4f,%d,%u,%u\n",
                     static_cast<unsigned long long>(seq), m.row, m.field, m.kind, copied ? 1 : 0,
                     static_cast<unsigned long long>(fnv), sum[0] / dn, sum[1] / dn, sum[2] / dn, lit / dn,
                     uniform ? 1 : 0, w, h);
        if (g_tiles && w >= 16 && h >= 16) {
            const uint32_t tw = w / 16, th = h / 16;
            g_tile.assign(size_t(tw) * th * 3, 0);
            std::vector<uint32_t> acc(size_t(tw) * th * 3, 0);
            for (uint32_t y = 0; y < th * 16; ++y)
                for (uint32_t x = 0; x < tw * 16; ++x) {
                    const uint8_t* p = &g_px[(size_t(y) * w + x) * 4];
                    uint32_t* a = &acc[(size_t(y / 16) * tw + x / 16) * 3];
                    a[0] += p[0], a[1] += p[1], a[2] += p[2];
                }
            for (size_t i = 0; i < acc.size(); ++i) g_tile[i] = static_cast<uint8_t>((acc[i] + 128) / 256);
            const uint64_t s64 = seq;
            const uint16_t dims[2] = {static_cast<uint16_t>(tw), static_cast<uint16_t>(th)};
            std::fwrite(&s64, 8, 1, g_tiles);
            std::fwrite(dims, 2, 2, g_tiles);
            std::fwrite(g_tile.data(), 1, g_tile.size(), g_tiles);
        }
        if (seq >= g_pixFrom && g_dumped < g_pixels) {
            ++g_dumped;
            const std::string path = g_prefix + "." + std::to_string(seq) + ".rgba";
            if (FILE* f = std::fopen(path.c_str(), "wb")) {
                std::fwrite(g_px.data(), 1, g_px.size(), f);
                std::fclose(f);
            }
        }
        ++g_logged;
        g_meta.erase(seq);
    }
}

}  // namespace

void init() {
    const char* p = env("FFCC_PRESENT_LOG");
    if (!p) return;
    g_prefix = p;
    if (const char* r = env("FFCC_PRESENT_ROW")) g_row = std::atoll(r);
    if (const char* c = env("FFCC_PRESENT_COUNT")) g_count = static_cast<uint32_t>(std::strtoul(c, nullptr, 10));
    if (g_count == 0 || g_count > 4096) g_count = 16;
    if (const char* k = env("FFCC_PRESENT_PIXELS")) g_pixels = static_cast<uint32_t>(std::strtoul(k, nullptr, 10));
    g_csv = std::fopen((g_prefix + ".csv").c_str(), "w");
    if (!g_csv) {
        ffcc::status::set("present_log_error", "cannot open PREFIX.csv");
        g_prefix.clear();
        return;
    }
    std::fprintf(g_csv, "seq,row,field,kind,copied,fnv64,mean_r,mean_g,mean_b,lit,uniform,width,height\n");
    if (const char* f = env("FFCC_PRESENT_PIXELS_FROM")) g_pixFrom = std::strtoull(f, nullptr, 10);
    if (const char* t = env("FFCC_PRESENT_TILES"); t && std::strcmp(t, "0") != 0)
        g_tiles = std::fopen((g_prefix + ".tiles").c_str(), "wb");
}

void before_end_frame(long long row, const char* kind) {
    const uint64_t seq = g_seq++;
    if (g_prefix.empty() || g_done) return;
    if (!g_armed && row >= g_row) {
        if (!aurora_present_stream_request(g_count)) {
            ffcc::status::set("present_log_error", "stream request refused");
            g_done = true;
            return;
        }
        g_armed = true;
        g_first = seq;
        ffcc::status::set("present_log_first_seq", static_cast<long long>(seq));
    }
    if (g_armed && seq - g_first < g_count) g_meta[seq] = Meta{row, port_vi_fields(), kind};
}

void after_present() { collect(); }

unsigned long long seq() { return g_seq; }

bool covers(unsigned long long seq) {
    return g_armed && !g_done && seq >= g_first && seq - g_first < g_count;
}

void want(unsigned long long seq) {
    g_want = seq;
    g_wantState = 0;
    g_wantPx.clear();
}

int take(std::vector<uint8_t>& px, uint32_t& w, uint32_t& h) {
    if (g_want == UINT64_MAX) return -1;
    if (g_wantState == 0 && g_done) g_wantState = -1;
    if (g_wantState == 0) return 0;
    const int r = g_wantState;
    if (r == 1) {
        px.swap(g_wantPx);
        w = g_wantW, h = g_wantH;
    }
    g_want = UINT64_MAX;
    g_wantState = 0;
    g_wantPx.clear();
    return r;
}

void finish(void (*present)()) {
    for (int i = 0; i < 16 && g_armed && !g_done; ++i) {
        present();
        collect();
    }
    if (g_tiles) std::fflush(g_tiles);
    if (g_csv) {
        std::fflush(g_csv);
        ffcc::status::set("present_log_rows", static_cast<long long>(g_logged));
        if (g_mismatch) ffcc::status::set("present_log_unmatched", g_mismatch);
    }
}

}  // namespace ffcc::presents
