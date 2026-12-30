// port/debug/sampler.cpp: a sampling profiler of the game's thread (where a frame's
// time goes), without elevation.
//
// FFCC_SAMPLE=PATH: from sampler_start() until sampler_finish(), a thread wakes every ~1 ms,
// suspends the game's OS thread (every game fiber runs on it), reads its context, unwinds up to
// kDepth frames with the x64 unwind tables (RtlLookupFunctionEntry / RtlVirtualUnwind: no
// allocation, no dbghelp while the thread is suspended, so no lock it may hold is needed) into a
// preallocated buffer, and resumes it. At the finish the addresses are symbolized (dbghelp, the PDB
// beside the exe) and PATH gets a text report: the samples, then the top functions by self samples
// (the innermost frame) and by inclusive samples (anywhere in the stack, once per sample).
// (the innermost frame) and by inclusive samples (once per sample), then the slowest rows with
// their top stacks. FFCC_SAMPLE_FROM_ROW=N starts counting at game row N (sampler_row). Off by default; costs
// nothing unless set.
#include <windows.h>
#include <dbghelp.h>
#include <mmsystem.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "winmm")
#pragma comment(lib, "dbghelp")

namespace ffcc::debug {
namespace {

constexpr int kDepth = 24;
constexpr size_t kMaxSamples = 300000;   // ~5 min at 1 kHz; 58 MB

struct Sample {
    DWORD64 pc[kDepth];
    int n;
    long long row;   // the game row when the sample was taken
};

Sample* s_buf = nullptr;
volatile LONG s_count = 0;
volatile LONG s_stop = 0;
volatile LONG s_armed = 0;
HANDLE s_target = nullptr;
HANDLE s_thread = nullptr;
std::string s_path;
long long s_from_row = 0;
volatile long long s_row = -1;

void take(Sample& out) {
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_FULL;
    out.n = 0;
    if (!GetThreadContext(s_target, &ctx)) return;
    for (int i = 0; i < kDepth && ctx.Rip; ++i) {
        out.pc[out.n++] = ctx.Rip;
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &base, nullptr);
        if (!fn) {   // a leaf function: the return address is at [rsp]
            if (!ctx.Rsp) break;
            ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
            ctx.Rsp += 8;
            continue;
        }
        void* handler_data = nullptr;
        DWORD64 frame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, fn, &ctx, &handler_data, &frame, nullptr);
    }
}

DWORD WINAPI loop(void*) {
    timeBeginPeriod(1);
    while (!s_stop) {
        Sleep(1);
        if (!s_armed) continue;
        const LONG i = s_count;
        if (static_cast<size_t>(i) >= kMaxSamples) break;
        if (SuspendThread(s_target) == static_cast<DWORD>(-1)) break;
        __try {
            take(s_buf[i]);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            s_buf[i].n = 0;   // a bad unwind (a fiber switch in progress): drop the sample
        }
        s_buf[i].row = s_row;   // read while the game thread is suspended: the row it is in
        ResumeThread(s_target);
        if (s_buf[i].n) InterlockedIncrement(&s_count);
    }
    timeEndPeriod(1);
    return 0;
}

std::string name_of(DWORD64 addr, bool is_return) {
    alignas(SYMBOL_INFO) char symbuf[sizeof(SYMBOL_INFO) + 512];
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(symbuf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 511;
    DWORD64 disp = 0;
    if (SymFromAddr(GetCurrentProcess(), is_return ? addr - 1 : addr, &disp, sym)) return sym->Name;
    IMAGEHLP_MODULE64 mi{};
    mi.SizeOfStruct = sizeof(mi);
    char b[128];
    if (SymGetModuleInfo64(GetCurrentProcess(), addr, &mi)) {
        std::snprintf(b, sizeof b, "%s!+0x%llx", mi.ModuleName, static_cast<unsigned long long>(addr - mi.BaseOfImage));
    } else {
        std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(addr));
    }
    return b;
}

// The rows that took >= kSlowRowSamples samples (~ms) and, for each, its 3 most frequent stacks
// (10 frames, innermost first): where a hitch's time went. FFCC_SAMPLE_SLOW=N sets the
// threshold (a paced row is ~33 ms with its waits, and the sampler's ~1 ms sleep can run
// at ~2 ms, so a 70 ms hitch can stay under 60 samples).
long long kSlowRowSamples = 60;

template <class Name>
void slow_rows(FILE* out, LONG n, Name&& nm) {
    std::unordered_map<long long, std::vector<LONG>> by_row;
    for (LONG i = 0; i < n; ++i) by_row[s_buf[i].row].push_back(i);
    std::vector<std::pair<long long, long long>> rows;   // (samples, row)
    for (auto& [r, v] : by_row)
        if (static_cast<long long>(v.size()) >= kSlowRowSamples) rows.emplace_back(static_cast<long long>(v.size()), r);
    std::sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::fprintf(out, "\n## slow rows (>= %lld samples), their top stacks\n", kSlowRowSamples);
    for (size_t k = 0; k < rows.size() && k < 30; ++k) {
        const long long row = rows[k].second;
        std::unordered_map<std::string, long long> stacks;
        for (LONG i : by_row[row]) {
            std::string st;
            for (int f = 0; f < s_buf[i].n && f < 10; ++f) {
                if (f) st += " <- ";
                st += nm(s_buf[i].pc[f], f > 0);
            }
            stacks[st]++;
        }
        std::vector<std::pair<long long, std::string>> v;
        for (auto& [st, c] : stacks) v.emplace_back(c, st);
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::fprintf(out, "row %lld: %lld samples\n", row, rows[k].first);
        for (size_t j = 0; j < v.size() && j < 3; ++j) std::fprintf(out, "  %6lld  %s\n", v[j].first, v[j].second.c_str());
    }
}

}  // namespace

void sampler_start() {
    const char* p = std::getenv("FFCC_SAMPLE");
    if (!p || !*p) return;
    s_path = p;
    if (const char* r = std::getenv("FFCC_SAMPLE_FROM_ROW")) s_from_row = std::atoll(r);
    if (const char* r = std::getenv("FFCC_SAMPLE_SLOW")) kSlowRowSamples = std::atoll(r) > 0 ? std::atoll(r) : 1;
    s_buf = static_cast<Sample*>(VirtualAlloc(nullptr, kMaxSamples * sizeof(Sample), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!s_buf) return;
    s_target = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId());
    s_armed = s_from_row <= 0;
    s_thread = CreateThread(nullptr, 1 << 20, loop, nullptr, 0, nullptr);
}

void sampler_row(long long row) {
    s_row = row;
    if (s_thread && !s_armed && row >= s_from_row) s_armed = 1;
}

void sampler_finish() {
    if (!s_thread) return;
    s_stop = 1;
    WaitForSingleObject(s_thread, 2000);
    s_thread = nullptr;
    const LONG n = s_count;
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                  SYMOPT_IGNORE_NT_SYMPATH);
    char dir[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, dir, MAX_PATH);
    if (char* slash = std::strrchr(dir, '\\')) *slash = 0;
    SymInitialize(proc, dir, TRUE);   // a second call (the crash reporter's) fails harmlessly
    std::unordered_map<DWORD64, std::string> names;
    auto nm = [&](DWORD64 a, bool ret) -> const std::string& {
        auto it = names.find(a);
        if (it != names.end()) return it->second;
        return names.emplace(a, name_of(a, ret)).first->second;
    };
    std::unordered_map<std::string, long long> self, incl;
    std::unordered_map<std::string, long long> callers;   // "callee <- caller" for the top self entries
    for (LONG i = 0; i < n; ++i) {
        const Sample& s = s_buf[i];
        const std::string& top = nm(s.pc[0], false);
        self[top]++;
        if (s.n > 1) callers[top + "  <-  " + nm(s.pc[1], true)]++;
        std::unordered_set<std::string> seen;
        for (int k = 0; k < s.n; ++k) {
            const std::string& f = nm(s.pc[k], k > 0);
            if (seen.insert(f).second) incl[f]++;
        }
    }
    FILE* out = std::fopen(s_path.c_str(), "w");
    if (!out) return;
    auto dump = [&](const char* title, const std::unordered_map<std::string, long long>& m, size_t top) {
        std::vector<std::pair<long long, std::string>> v;
        v.reserve(m.size());
        for (auto& [k, c] : m) v.emplace_back(c, k);
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::fprintf(out, "\n## %s\n", title);
        for (size_t i = 0; i < v.size() && i < top; ++i)
            std::fprintf(out, "%7lld %5.1f%%  %s\n", v[i].first, n ? 100.0 * v[i].first / n : 0.0, v[i].second.c_str());
    };
    std::fprintf(out, "# FFCC_SAMPLE: %ld samples of the game thread (~1 ms apart), from row %lld\n", n, s_from_row);
    dump("self (innermost frame)", self, 60);
    dump("inclusive (anywhere in the stack)", incl, 120);
    dump("self <- caller", callers, 60);
    slow_rows(out, n, nm);
    std::fclose(out);
}

}  // namespace ffcc::debug
