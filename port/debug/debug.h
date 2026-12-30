// port/debug: day-one debugging for the native port (N7 base). Windows x64, clang + lld-link
// with /DEBUG PDBs. Everything is driven by environment variables so tools/port/run.py can set it:
//
//   FFCC_CRASH_JSON=path     crash report (exception, faulting address, call chain) as JSON; the
//                            same report always goes to stderr
//   FFCC_NULL_READS=log|crash  (default log) reads of the null page [0, kNullLimit) are
//                            logged once per site and continue reading 0; `crash` = a crash report
//   FFCC_NULL_JSON=path      every logged null-read site, written at exit (and on a crash)
//   FFCC_PLANT=null          FFCC_PLANT_NULL_READ() sites read through a null pointer
//   FFCC_PLANT=field:ROW[:NAME]  the trace writer changes one field (default rng) at ROW
//   FFCC_PLANT=crash:ROW     a write through null at the top of game frame ROW (port/runtime)
//   FFCC_TRACE, FFCC_TRACE_REF, FFCC_FIRST_DIFF, FFCC_TRACE_STOP, FFCC_TRACE_ROWS, FFCC_TRACE_TOL:
//                            see trace.h
//
// Call ffcc::debug::install() once, first thing in main, on the main thread.
#pragma once

#include <cstddef>
#include <cstdint>

namespace ffcc::debug {

// The null page. Windows never maps the first 64 KiB of a process, and under the port's memory
// model (guest pointers are zero-extended 32-bit values, MEM1 at 0x80000000) a null guest
// or native pointer plus a field offset lands here for every struct the game has (the largest
// offsets traced are < 0x1300; CCaravanWork is 0xC30). Faults at [0x10000, 0x80000000) are
// host-owned memory (DLLs, heaps, stacks) and are wild pointers, not nulls: those crash.
inline constexpr uintptr_t kNullLimit = 0x10000;

enum class NullMode { Log, Crash };

// Installs the crash report (unhandled-exception filter, SIGABRT, a reporter thread that does all
// symbol work on its own stack) and the null-read handler (a first vectored handler).
void install();

// Optional, on every other OS thread that runs game code: reserves stack for the crash path after
// a stack overflow. (Fibers share the crash path: reports are made on the reporter thread.)
void thread_init();

NullMode null_mode();

// Called on the crashing thread after the crash report is written, before the process ends
// (port/main.cpp: the status JSON's exit_reason "crash" and its flush). nullptr: none.
void set_crash_hook(void (*hook)());

// Writes FFCC_NULL_JSON now (install() also registers it for exit). Safe to call repeatedly.
void write_null_json();
// Number of distinct null-read sites / total null reads continued so far.
int null_read_sites();
long long null_read_count();

// The frames of the current call stack (for diagnostics such as the first-diff report), as a
// JSON array string written into buf: [{"function","file","line","addr"}, ...]. Returns length.
size_t stack_json(char* buf, size_t cap, int skip = 0, int max_frames = 16);

// --- plants (negative controls for the checker) -------------------------------------------------
bool plant_null();   // FFCC_PLANT=null
extern int* volatile g_plant_null_ptr;  // always nullptr; volatile so the read is a real load
extern volatile int g_plant_sink;

// --- the hang watchdog (W13; FFCC_WATCHDOG=SECONDS, off by default) -------------------------------
// heartbeat() at each trace row (port/main.cpp's frame hook); alive() where the game thread waits in
// a loop by design (the netplay session's wait for its peers). With FFCC_WATCHDOG set, a host thread
// started by install() that sees neither for that many seconds, while the process also read or wrote
// less than 1 MiB a minute and faulted fewer than 6 pages a minute in (a starved process is slow, not
// hung), writes "WATCHDOG:" and three walks of the game's thread 0.5 s apart to stderr
// (the same stack each time: blocked or spinning there) and ends the process with exit code 4. It
// watches from install(), before the first row: a start that froze was
// watched by nothing but the harness's own bound.
void heartbeat();
void alive();
void set_alive_hook(void (*hook)());   // called at each alive() (played_log.cpp: the time spent waiting)

// --- host counters: what this thread, this process and the machine did over a stretch -------
// host_counters() is cheap (a few system calls: the netplay session reads it at every pump), cumulative, read at one
// moment; the difference of two is the stretch between them. host_memory() is read at the moment something is to be
// explained (a self stall): it walks the system's process list for this process's hard faults.
struct HostCounters {
    unsigned long long wall_ms = 0;        // UTC, ms since the Unix epoch (comparable across the seats' processes)
    unsigned long long thread_cpu_ms = 0;  // the calling thread's user + kernel CPU
    unsigned long long proc_faults = 0;    // this process's page faults (soft and hard)
    unsigned long long proc_io = 0;        // this process's bytes read + written
    unsigned long long sys_busy_ms = 0;    // every CPU's busy time (not idle) ...
    unsigned long long sys_total_ms = 0;   // ... and its total (busy / total = the machine's CPU busy share)
};
HostCounters host_counters();
struct HostMemory {
    unsigned long long avail_mb = 0;         // physical memory available
    unsigned long long commit_mb = 0;        // the system's commit charge ...
    unsigned long long commit_limit_mb = 0;  // ... and its limit
    unsigned load_pct = 0;                   // the share of physical memory in use
    unsigned long long hard_faults = 0;      // this process's hard page faults so far (0: unreadable)
};
HostMemory host_memory();

// --- memory ranges dumped at the first differing trace row (trace.h) -----------------------------
void register_dump(const char* name, const void* ptr, size_t size);
void unregister_dump(const char* name);

// --- the sampling profiler (sampler.cpp; FFCC_SAMPLE=PATH, off by default) ----------------------
// sampler_start() on the game thread (main), sampler_row() at each trace row (FFCC_SAMPLE_FROM_ROW),
// sampler_finish() at exit writes the report.
void sampler_start();
void sampler_row(long long row);
void sampler_finish();

}  // namespace ffcc::debug

// Put this in the game function that should fault (a test build or FFCC_PLANT=null): a load of
// a field at +0x1C through a null pointer, made inside the caller's own frame so the report names
// that function. Under FFCC_NULL_READS=log it reads 0 and the function continues.
#define FFCC_PLANT_NULL_READ()                                                   \
    do {                                                                         \
        if (::ffcc::debug::plant_null())                                         \
            ::ffcc::debug::g_plant_sink = ::ffcc::debug::g_plant_null_ptr[7];    \
    } while (0)
