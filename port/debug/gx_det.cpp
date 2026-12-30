// port/debug/gx_det.cpp: FFCC_GX_DET=PATH, a diagnostic of draw determinism.
//
// Two runs of the same input should hand Aurora the same command stream and the same bytes behind it,
// frame by frame. With the diagnostic on:
// - the FIFO tap (Aurora patch 0026: the parsed bytes, in stream order, on the thread that processes them)
//   folds every byte into a per-frame FNV-1a 64 ("hash"): the game's drawing;
// - Aurora patch 0064's hook (aurora/gx_mem_reads.h) folds every read of the game's memory the command
//   processor makes (indexed arrays, indexed matrix loads, textures, palettes: kind, address, size and the
//   bytes) into a second per-frame hash ("reads"): what the processing saw behind the stream's addresses.
// After each frame's aurora_end_frame (which drains the FIFO) one CSV line
// "row,present,bytes,hash,reads,readhash" goes to PATH. Diff two runs' files (tools/port/det_tests.py):
// a differing "hash" puts the cause in the game's drawing; equal hashes with differing "readhash" put it
// in when the processing read memory the game was still writing (the FIFO thread behind the game thread).
// At each frame's end every read is hashed again: bytes that changed were rewritten by the game after a
// command that reads them was issued, in the same frame, so with the processing behind the game thread a
// draw could see either version. Each such read goes to PATH.rewrites
// ("row,present,kind,address,size"); status gxdet_rewrites (reads), gxdet_rewrite_sites (distinct kind,
// address and size) and gxdet_rewrite_site ("kind address size count first_row", the first 32).
// FFCC_GX_DET_READS=FROM-TO: every read of presents FROM..TO, "present,seq,kind,address,size,hash", to
// PATH.reads (the first read that differs names the address). Status gxdet_presents, gxdet_bytes,
// gxdet_hash, gxdet_reads, gxdet_readhash (the whole run's). Off with frame_rate or photo mode on (they own
// the tap).
//
// FFCC_GX_LAG=US (the planted timing dependency of the determinism check): the thread that processes the
// stream spins US microseconds after each processed chunk, so with Aurora's FIFO thread the processing
// falls behind the game thread as it does on a loaded machine; inline processing (the port's default)
//  is not affected. Status gx_lag_us, gx_lag_calls.
#include <aurora/frame_replay.h>
#include <aurora/gx_mem_reads.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp")
#endif

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../status.h"

namespace {

constexpr uint64_t kFnvBasis = 1469598103934665603ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

FILE* g_out = nullptr;
FILE* g_reads = nullptr;
long long g_readsFrom = -1, g_readsTo = -1;
// written by the thread that processes the stream, read by the game thread after aurora_end_frame's drain
// (which synchronises with it)
uint64_t g_hash = kFnvBasis;
uint64_t g_bytes = 0;
uint64_t g_readHash = kFnvBasis;
uint64_t g_readCount = 0;
uint64_t g_runHash = kFnvBasis;
uint64_t g_runReadHash = kFnvBasis;
uint64_t g_runBytes = 0;
uint64_t g_runReads = 0;
long long g_presents = 0;

// the frame's reads, checked again at its end: bytes the game rewrote after the processing read them
struct Read {
    unsigned int kind;
    const void* data;
    unsigned long long size;
    uint64_t hash;
};
std::vector<Read> g_frameReads;
struct Site {
    unsigned int kind;
    uintptr_t data;
    unsigned long long size;
    long long count, firstRow, firstPresent;
};
std::vector<Site> g_sites;   // distinct (kind, address, size) rewritten, in first-seen order
long long g_rewrites = 0;
FILE* g_rw = nullptr;

long long g_lagNs = 0;   // FFCC_GX_LAG=US, in nanoseconds
long long g_lagCalls = 0;

inline uint64_t fold(uint64_t h, uint64_t v) {
    for (int i = 0; i < 8; ++i) h = (h ^ ((v >> (8 * i)) & 0xFF)) * kFnvPrime;
    return h;
}

// a fast content hash (8 bytes a step; the diagnostic hashes every array and texture the frame reads)
uint64_t content(const void* p, unsigned long long n) {
    const auto* b = static_cast<const unsigned char*>(p);
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    unsigned long long i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, b + i, 8);
        h = (h ^ v) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    for (; i < n; ++i) h = (h ^ b[i]) * kFnvPrime;
    return h;
}

void tap(const uint8_t* data, uint32_t size, void*) {
    if (g_out) {
        uint64_t h = g_hash;
        for (uint32_t i = 0; i < size; ++i) h = (h ^ data[i]) * kFnvPrime;
        g_hash = h;
        g_bytes += size;
    }
    if (g_lagNs > 0) {   // the planted lag: the processing falls behind the game thread
        ++g_lagCalls;
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count() <
               g_lagNs) {
        }
    }
}

void on_read(unsigned int kind, const void* data, unsigned long long size, void*) {
    const uint64_t c = data != nullptr && size != 0 ? content(data, size) : 0;
    uint64_t h = fold(g_readHash, kind);
    h = fold(h, reinterpret_cast<uintptr_t>(data));
    h = fold(h, size);
    g_readHash = fold(h, c);
    if (data != nullptr && size != 0) g_frameReads.push_back({kind, data, size, c});
    if (g_reads && g_presents >= g_readsFrom && g_presents <= g_readsTo) {
        std::fprintf(g_reads, "%lld,%llu,%u,%llx,%llu,%016llx\n", g_presents, static_cast<unsigned long long>(g_readCount),
                     kind, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(data)), size,
                     static_cast<unsigned long long>(c));
    }
    ++g_readCount;
}

// FFCC_GX_DET_WATCH=ADDR[@ROW] (Windows): who writes ADDR (a game address, e.g. a rewritten site's): from
// row ROW (default 0) a hardware write breakpoint (DR0, 8 bytes) on the thread that runs the frames; each
// write's instruction counted, symbolized at the end (status gxdet_watch: "count symbol+offset row").
#ifdef _WIN32
uintptr_t g_watchAddr = 0;
long long g_watchRow = 0;
bool g_watchArmed = false;
struct WatchHit {
    uintptr_t ip;
    long long count, firstRow;
};
WatchHit g_watchHits[16];
int g_watchN = 0;
long long g_curRow = 0;

LONG WINAPI watch_handler(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || (e->ContextRecord->Dr6 & 1) == 0)
        return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t ip = reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress);
    int i = 0;
    while (i < g_watchN && g_watchHits[i].ip != ip) ++i;
    if (i == g_watchN && g_watchN < 16) g_watchHits[g_watchN++] = {ip, 0, g_curRow};
    if (i < 16) ++g_watchHits[i].count;
    e->ContextRecord->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void watch_arm() {
    AddVectoredExceptionHandler(1, watch_handler);
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    GetThreadContext(GetCurrentThread(), &c);
    c.Dr0 = g_watchAddr;
    c.Dr7 = (c.Dr7 & ~0xF0003ull) | 1ull | (1ull << 16) | (2ull << 18);   // L0, write, 8 bytes
    SetThreadContext(GetCurrentThread(), &c);
    g_watchArmed = true;
}

void watch_report() {
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(proc, nullptr, TRUE);   // a second call (the crash reporter's) fails harmlessly
    for (int i = 0; i < g_watchN; ++i) {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        char line[400];
        if (SymFromAddr(proc, g_watchHits[i].ip - 1, &disp, sym))
            std::snprintf(line, sizeof line, "%lld %s+0x%llx %lld", g_watchHits[i].count, sym->Name,
                          static_cast<unsigned long long>(disp + 1), g_watchHits[i].firstRow);
        else
            std::snprintf(line, sizeof line, "%lld %llx %lld", g_watchHits[i].count,
                          static_cast<unsigned long long>(g_watchHits[i].ip), g_watchHits[i].firstRow);
        ffcc::status::push("gxdet_watch", line);
    }
}
#endif

}  // namespace

extern "C" void port_gx_det_init(int tap_free) {
#ifdef _WIN32
    if (const char* w = std::getenv("FFCC_GX_DET_WATCH"); w && *w) {
        unsigned long long a = 0;
        long long r = 0;
        if (std::sscanf(w, "%llx@%lld", &a, &r) >= 1) {
            g_watchAddr = static_cast<uintptr_t>(a);
            g_watchRow = r;
        }
    }
#endif
    const char* p = std::getenv("FFCC_GX_DET");
    const char* lag = std::getenv("FFCC_GX_LAG");
    if ((!p || !*p) && (!lag || !*lag)) return;
    if (!tap_free) {
        ffcc::status::set("gxdet", "off: the FIFO tap is taken");
        return;
    }
    if (lag && *lag) {
        g_lagNs = std::atoll(lag) * 1000;
        ffcc::status::set("gx_lag_us", std::atoll(lag));
    }
    if (p && *p) {
        g_out = std::fopen(p, "w");
        if (!g_out) {
            ffcc::status::set("gxdet", "off: PATH not writable");
            return;
        }
        std::setvbuf(g_out, nullptr, _IOFBF, 1 << 16);
        std::fprintf(g_out, "row,present,bytes,hash,reads,readhash\n");
        if (const char* r = std::getenv("FFCC_GX_DET_READS");
            r && std::sscanf(r, "%lld-%lld", &g_readsFrom, &g_readsTo) == 2) {
            g_reads = std::fopen((std::string(p) + ".reads").c_str(), "w");
            if (g_reads) {
                std::setvbuf(g_reads, nullptr, _IOFBF, 1 << 16);
                std::fprintf(g_reads, "present,seq,kind,address,size,hash\n");
            }
        }
        g_rw = std::fopen((std::string(p) + ".rewrites").c_str(), "w");
        if (g_rw) std::fprintf(g_rw, "row,present,kind,address,size\n");
        aurora_set_mem_read_hook(&on_read, nullptr);
    }
    aurora_set_fifo_tap(&tap, nullptr);
    ffcc::status::set("gxdet", "on");
}

// After each aurora_end_frame (the FIFO drained): the frame's line.
extern "C" void port_gx_det_frame(long long row) {
#ifdef _WIN32
    g_curRow = row;
    if (g_watchAddr && !g_watchArmed && row >= g_watchRow) watch_arm();
#endif
    if (!g_out) return;
    // the bytes behind this frame's reads again, now that the frame is drained: any that changed were
    // rewritten by the game after a command that reads them was issued, in the same frame; with the
    // processing behind the game thread (FFCC_GX_PROCESSING=thread) the draw would see either version
    for (const Read& r : g_frameReads) {
        if (content(r.data, r.size) == r.hash) continue;
        ++g_rewrites;
        const auto addr = reinterpret_cast<uintptr_t>(r.data);
        Site* s = nullptr;
        for (Site& x : g_sites)
            if (x.kind == r.kind && x.data == addr && x.size == r.size) s = &x;
        if (!s && g_sites.size() < 4096) {
            g_sites.push_back({r.kind, addr, r.size, 0, row, g_presents});
            s = &g_sites.back();
        }
        if (s) ++s->count;
        if (g_rw) std::fprintf(g_rw, "%lld,%lld,%u,%llx,%llu\n", row, g_presents, r.kind,
                               static_cast<unsigned long long>(addr), r.size);
    }
    g_frameReads.clear();
    std::fprintf(g_out, "%lld,%lld,%llu,%016llx,%llu,%016llx\n", row, g_presents,
                 static_cast<unsigned long long>(g_bytes), static_cast<unsigned long long>(g_hash),
                 static_cast<unsigned long long>(g_readCount), static_cast<unsigned long long>(g_readHash));
    g_runHash = fold(g_runHash, g_hash);
    g_runReadHash = fold(g_runReadHash, g_readHash);
    g_runBytes += g_bytes;
    g_runReads += g_readCount;
    ++g_presents;
    g_hash = kFnvBasis;
    g_bytes = 0;
    g_readHash = kFnvBasis;
    g_readCount = 0;
}

extern "C" void port_gx_det_finish(void) {
    if (g_lagNs > 0) ffcc::status::set("gx_lag_calls", g_lagCalls);
#ifdef _WIN32
    if (g_watchArmed) watch_report();
#endif
    if (!g_out) return;
    aurora_set_mem_read_hook(nullptr, nullptr);
    std::fclose(g_out);
    g_out = nullptr;
    if (g_reads) {
        std::fclose(g_reads);
        g_reads = nullptr;
    }
    if (g_rw) {
        std::fclose(g_rw);
        g_rw = nullptr;
    }
    ffcc::status::set("gxdet_rewrites", g_rewrites);
    ffcc::status::set("gxdet_rewrite_sites", static_cast<long long>(g_sites.size()));
    for (size_t i = 0; i < g_sites.size() && i < 32; ++i) {   // "kind address size count first_row"
        char line[96];
        std::snprintf(line, sizeof line, "%u %llx %llu %lld %lld", g_sites[i].kind,
                      static_cast<unsigned long long>(g_sites[i].data), g_sites[i].size, g_sites[i].count,
                      g_sites[i].firstRow);
        ffcc::status::push("gxdet_rewrite_site", line);
    }
    char h[24];
    std::snprintf(h, sizeof h, "%016llx", static_cast<unsigned long long>(g_runHash));
    ffcc::status::set("gxdet_presents", g_presents);
    ffcc::status::set("gxdet_bytes", static_cast<long long>(g_runBytes));
    ffcc::status::set("gxdet_hash", h);
    std::snprintf(h, sizeof h, "%016llx", static_cast<unsigned long long>(g_runReadHash));
    ffcc::status::set("gxdet_reads", static_cast<long long>(g_runReads));
    ffcc::status::set("gxdet_readhash", h);
}
