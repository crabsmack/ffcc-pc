// port/main.cpp: ffcc.exe's entry. In order:
//   1. MEM1 reserved and committed at exactly 0x80000000-0x817FFFFF, from a CRT
//      initializer that runs before every C++ static constructor of the game; failure is fatal.
//      Prints `[port] mem1 0x80000000 image 0x<base>`. FFCC_EXIT_AT=arena exits 0 right after it.
//   2. ffcc::debug::install() (crash report, null reads; W4).
//   3. The disc: SHA-1 of the file in FFCC_DISC (else FFCC_ISO) against config/pins.toml's pin
//      (compiled in by tools/port/build.py); a mismatch exits 3 (status refused_disc 1). The hash is
//      cached by path + size + mtime in FFCC_USER_DIR.
//   4. Aurora: headless with FFCC_HEADLESS=1, else a window; userPath = cachePath = FFCC_USER_DIR
//      (never the user's profile; default <exe dir>/user), MEM1 = our block, the OS
//      clock = port_virtual_ticks() (W3's virtual time), the present hold on (Aurora patch 0013: a
//      frame that drew nothing repeats the last picture; FFCC_PRESENT_HOLD=0 off); aurora_dvd_open(disc).
//   5. OSInit, then the game's own main (game/src/main.cpp, renamed ffcc_game_main under TARGET_PC).
// FFCC_ROWS=N exits 0 (exit_reason "rows") when the game starts its (N+1)th frame, i.e. after N
// CPad::Frame calls (port_frame_hook, called from CPad::Frame under TARGET_PC); the trace writer's
// stop (FFCC_TRACE_ROWS, FFCC_TRACE_STOP) exits 0 with exit_reason "trace". The runtime
// (port/runtime/runtime.h: trace rows, pad and load replay, the RTC, frame capture, the card) is
// set up after Aurora and fed from port_frame_hook and the VIWaitForRetrace hook. the GBA
// corner panes (port/gba/panes.h) are composed into each present after the EFB capture point.
// The status JSON (port/status.h, env FFCC_STATUS_JSON): mem1_base, image_base, rows,
// exit_reason ("rows" | "exit" | "reset" | "refused_disc" | "crash"), refused_disc, exit_code;
// soft_resets, soft_reset_row; options ({name: value}: the options as the run has them,
// port/options.h; `ffcc.exe --options` prints the registry and exits). OSResetSystem's restart (the game's reset-switch check) is a soft
// reset in-process (on_reset below): the game's main runs again from a reboot of MEM1 and the
// game's image (port/runtime/reset.cpp), Aurora and the rows going on; "reset" is any other kind.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#ifdef _WIN32
#include <bcrypt.h>
#else
#include "compat/linux/sha1.h"   // the Linux build: <windows.h> is port/compat/linux/win's
#include <fcntl.h>
#include <unistd.h>
#endif

#include <aurora/aurora.h>
#include <aurora/anisotropy.h>
#include <aurora/chan_color.h>
#include <aurora/dvd.h>
#include <aurora/event.h>
#include <aurora/gx_plant.h>
#include <aurora/tex_revalidate.h>
#include <aurora/display_aspect.h>
#include <aurora/gfx.h>
#include <aurora/os_time.h>
#include <aurora/pipeline_stats.h>
#include <aurora/present_hold.h>
#include <aurora/frame_replay.h>
#include <aurora/frame_queue.h>   // aurora_last_begin_waits
#include <aurora/resample_stats.h>
#include <aurora/tev_reg_load.h>
#include <aurora/texture_stream.h>
#include <dolphin/dvd.h>
#include <dolphin/gx.h>
#include <aurora/texture.hpp>   // after dolphin/gx.h: it names GXTexObj
#include <dolphin/os.h>
#include <dolphin/vi.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "achievements/ach_port.h"
#include "audio/audio.h"
#include "audio/snd_replay.h"
#include "debug/debug.h"
#include "debug/play_record.h"
#include "debug/played_log.h"
#include "gba/core.h"
#include "gba/panes.h"
#include "hud/buttons.h"
#include "hud/maptoggle.h"
#include "hud/menuview.h"
#include "hud/mphud.h"
#include "hud/radar.h"
#include "hud/netwait.h"
#include "online/launcher_ui.h"
#include "online/listing.h"
#include "online/saveimport.h"
#include "hud/warmup.h"
#include "options.h"
#include "p7/mods.h"
#include "p7/mog.h"
#include "p7/players.h"
#include "p7/plugins.h"
#include "runtime/cmd_request.h"
#include "sdk/aurora_bridge.h"
#include "sdk/port_sdk.h"
#include "runtime/reset.h"
#include "p5/frame_rate.h"
#include "p5/lighting.h"
#include "p5/picture.h"
#include "p5/post.h"
#include "p5/ffwd.h"
#include "p5/fullscreen.h"
#include "p5/window_keep.h"
#include "p5/flare.h"
#include "p5/shadow.h"
#include "p5/options_menu.h"
#include "p5/photo.h"
#include "p5/screenshot.h"
#include "p6/net.h"
#include "p6/netcli.h"
#include "p6/saves.h"
#include "p6/rb.h"
#include "p6/sim.h"
#include "p6/state.h"
#include "pacer.h"
#include <SDL3/SDL.h>
#include "present_log.h"
#include "compat/linux/android_app.h"
#include "runtime/gba_pads.h"
#include "runtime/runtime.h"
#include "status.h"
#include "test_window.h"
#include "window_size.h"
#include "plat.h"

#ifdef _WIN32
#pragma comment(lib, "bcrypt")
#endif

#ifndef FFCC_PIN_DISC_SHA1
#error "tools/port/build.py passes the disc pin (config/pins.toml [disc] sha1) as FFCC_PIN_DISC_SHA1"
#endif
#ifndef FFCC_PIN_DISC_SIZE
#error "tools/port/build.py passes the disc pin's size as FFCC_PIN_DISC_SIZE"
#endif

void ffcc_game_main(int argc, char** argv);   // game/src/main.cpp under TARGET_PC
// Aurora's OSInit runs these once (lib/dolphin/os/OSInit.cpp); the soft reset runs them again
void AuroraFillBootInfo();
void AuroraInitArena();
// port/debug/gx_det.cpp (FFCC_GX_DET only): the command stream's per-frame hash
extern "C" void port_gx_det_init(int tap_free);
extern "C" void port_gx_det_frame(long long row);
extern "C" void port_gx_det_finish(void);
extern "C" int port_card_busy(void);   // port/runtime/game_rows.cpp: the game is at its memory card
#ifndef _WIN32
extern char** environ;   // POSIX: the process's environment (journal_run)
#endif

namespace {
constexpr uintptr_t kMem1Base = 0x80000000u;
constexpr uint32_t kMem1Size = 0x01800000u;   // 24 MiB
void* g_mem1 = nullptr;
long long g_frames = 0;
long long g_rows_limit = -1;
// An Aurora frame is open for the game's GX work: Aurora's state, not the game's, so never in a rollback snapshot (
// port/p6/state.cpp kSkip). Restored, a replay began with the value its boundary was saved with: with
// frame_rate on, false at a VI wait whose frame had ended, while Aurora had begun the next (or the reverse)
bool g_frame_begun = false;
bool g_aurora_up = false;   // Aurora initialized and the runtime set up (port/runtime)
bool g_leaving = false;
struct NetWait {   // the online session's wait (net_wait below)
    long long pumps = 0, presents = 0, max_gap_ms = 0, ms = 0;
    unsigned long long last = 0, titled = 0;
    std::string title;
    bool have_title = false;
} g_nw;

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

// the run journal. With FFCC_RUN_JOURNAL naming a directory (a test runner
// sets it), every run writes one file there, first thing in main(): the names of the FFCC_* variables
// set (never their values) and the command line's flags (FFCC_NET or --netplay: a netplay session). A row's stored
// pass then says which switches its runs turned on and what they put out (pictures, sound), measured, not read
// from the
// tools' code.
// Nothing here reads or writes game state; without the variable nothing is written.
void journal_run(int argc, char** argv) {
    const char* dir = env("FFCC_RUN_JOURNAL");
    if (!dir) return;
    auto quote = [](std::string& out, const char* s, size_t n) {
        out += '"';
        for (size_t i = 0; i < n && s[i]; ++i) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c == '"' || c == '\\') out += '\\';
            if (c >= 0x20) out += static_cast<char>(c);
        }
        out += '"';
    };
    std::string line = "{\"env\":[";
#ifdef _WIN32
    char** envp = _environ;
#else
    char** envp = ::environ;
#endif
    bool first = true;
    for (char** e = envp; e && *e; ++e) {
        const char* eq = std::strchr(*e, '=');
        if (std::strncmp(*e, "FFCC_", 5) || !eq || !eq[1]) continue;   // set and not empty
        if (!first) line += ',';
        quote(line, *e, static_cast<size_t>(eq - *e));
        first = false;
    }
    line += "],\"args\":[";
    first = true;
    for (int i = 1; i < argc; ++i) {
        if (std::strncmp(argv[i], "--", 2)) continue;   // flags only (their values may be paths)
        if (!first) line += ',';
        quote(line, argv[i], std::strcspn(argv[i], "="));
        first = false;
    }
    line += "]}\n";
    char name[96];
    std::snprintf(name, sizeof name, FFCC_SEP "run-%lu-%llu.json", static_cast<unsigned long>(GetCurrentProcessId()),
                  static_cast<unsigned long long>(SDL_GetTicksNS()));
    if (FILE* f = std::fopen((std::string(dir) + name).c_str(), "wb")) {
        std::fwrite(line.data(), 1, line.size(), f);
        std::fclose(f);
    }
}

// `--netplay` on the command line (port/p6/netcli.h sets FFCC_NET only in main(), after MEM1 is
// allocated; without the write watch every snapshot is refused and rollback can't correct anything:
// measured, a session through the front door, 8,156 saves refused, a correction LOST at tick 2,484)
bool cmdline_netplay() {
#if defined(__linux__)
    char buf[8192];
    FILE* f = std::fopen("/proc/self/cmdline", "rb");
    if (!f) return false;
    const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    buf[n] = 0;
    for (size_t i = 0; i < n; i += std::strlen(buf + i) + 1)
        if (!std::strcmp(buf + i, "--netplay")) return true;
    return false;
#else
    const char* cl = GetCommandLineA();
    for (const char* p = cl ? std::strstr(cl, "--netplay") : nullptr; p; p = std::strstr(p + 1, "--netplay"))
        if ((p == cl || p[-1] == ' ' || p[-1] == '"') && (p[9] == 0 || p[9] == ' ' || p[9] == '"')) return true;
    return false;
#endif
}

// --- 0. This program started on its own instead of the package's front door (ffcc-pc beside bin) ---
// (issue 5, 2027-01-02: RecompLauncher without our setup file takes the bigger program.) Until the front door
// has completed it from the disc this one is blanked in places and crashed at once; completed, it ended for want
// of a disc. Now it starts the front door with its own arguments. Before anything else: only the system's calls here.
// The front door and every tool name the disc or the user folder (FFCC_DISC, FFCC_ISO, FFCC_USER_DIR): never for them.
// Windows: it leaves at once, since the front door replaces this very file.
#if defined(_WIN32)
void front_door() {
    wchar_t dir[1024], file[1100], x[4];
    for (const wchar_t* n : {L"FFCC_DISC", L"FFCC_ISO", L"FFCC_USER_DIR", L"FFCC_HANDED_OVER"})
        if (GetEnvironmentVariableW(n, x, 4)) return;
    DWORD n = GetModuleFileNameW(nullptr, dir, 1024);
    if (!n || n >= 1024) return;
    for (int up = 0; up < 2; ++up) {   // <package>\bin\ffcc.exe -> <package>
        while (n && dir[n - 1] != L'\\') --n;
        if (!n) return;
        dir[--n] = 0;
    }
    auto join = [&](const wchar_t* name) { lstrcpyW(file, dir); lstrcatW(file, name); };
    join(L"\\refill.done");
    const HANDLE h = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;   // not a package
    char mark[4] = {};
    DWORD got = 0;
    ReadFile(h, mark, 3, &got, nullptr);
    CloseHandle(h);
    const wchar_t* args = GetCommandLineW();   // past the program's own name
    bool quoted = false;
    for (; *args && (quoted || (*args != L' ' && *args != L'\t')); ++args) quoted ^= *args == L'"';
    while (*args == L' ' || *args == L'\t') ++args;
    const bool blanked = mark[0] == 'n' && mark[1] == 'o' && mark[2] == 't';   // "not refilled yet" (package.py)
    if (!blanked && *args) return;
    join(L"\\ffcc-pc.exe");
    const int room = lstrlenW(file) + lstrlenW(args) + 8;
    auto* cmd = static_cast<wchar_t*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, room * sizeof(wchar_t)));
    if (!cmd) return;
    lstrcpyW(cmd, L"\"");
    lstrcatW(cmd, file);
    lstrcatW(cmd, L"\" ");
    lstrcatW(cmd, args);
    SetEnvironmentVariableW(L"FFCC_HANDED_OVER", L"1");   // once: never in a circle
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(file, cmd, nullptr, nullptr, TRUE, 0, nullptr, dir, &si, &pi)) TerminateProcess(GetCurrentProcess(), 0);
}
#elif !defined(__ANDROID__)
void front_door(int argc, char** argv) {
    for (const char* n : {"FFCC_DISC", "FFCC_ISO", "FFCC_USER_DIR", "FFCC_HANDED_OVER"})
        if (const char* v = getenv(n); v && *v) return;
    char dir[4000], file[4100];
    ssize_t n = readlink("/proc/self/exe", dir, sizeof dir - 1);
    if (n <= 0) return;
    for (int up = 0; up < 2; ++up) {
        while (n && dir[n - 1] != '/') --n;
        if (!n) return;
        dir[--n] = 0;
    }
    std::snprintf(file, sizeof file, "%s/refill.done", dir);
    const int f = open(file, O_RDONLY | O_CLOEXEC);
    if (f < 0) return;
    char mark[4] = {};
    const ssize_t got = read(f, mark, 3);
    close(f);
    if (!(got == 3 && !std::strcmp(mark, "not")) && argc > 1) return;
    std::snprintf(file, sizeof file, "%s/ffcc-pc", dir);
    setenv("FFCC_HANDED_OVER", "1", 1);
    argv[0] = file;
    execv(file, argv);
}
#endif

// --- 1. MEM1, before any C++ static constructor ------------------------------------------------
void early_mem1() {
#ifdef _WIN32
    front_door();
#endif
    // port/p6/rb.h, measurement only: FFCC_RB_WRITE_WATCH=1 tracks MEM1's written pages
    // and the snapshots (port/p6/state.h: the probe, FFCC_RB_SNAP, FFCC_RB_SELFTEST) track MEM1 by it
    const char* ww = std::getenv("FFCC_RB_WRITE_WATCH");
    auto set = [](const char* n) {
        const char* v = std::getenv(n);
        return v && *v && std::strcmp(v, "0") != 0;
    };
    const DWORD watch = ((ww && !std::strcmp(ww, "1")) || set("FFCC_RB_PROBE") || set("FFCC_RB_SNAP") ||
                         set("FFCC_RB_SELFTEST") || set("FFCC_RB_ROLLBACK") || set("FFCC_NET") || cmdline_netplay())
                            ? MEM_WRITE_WATCH : 0;
    g_mem1 = VirtualAlloc(reinterpret_cast<void*>(kMem1Base), kMem1Size, MEM_RESERVE | MEM_COMMIT | watch, PAGE_READWRITE);
    const auto image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (g_mem1 != reinterpret_cast<void*>(kMem1Base)) {
        std::fprintf(stderr, "[port] FATAL: VirtualAlloc(0x80000000, 0x%x) failed (error %lu, got %p); image 0x%llx\n",
                     kMem1Size, GetLastError(), g_mem1, static_cast<unsigned long long>(image));
        std::fflush(stderr);
        std::_Exit(4);
    }
    std::printf("[port] mem1 0x%08llx image 0x%llx\n", static_cast<unsigned long long>(kMem1Base),
                static_cast<unsigned long long>(image));
    std::fflush(stdout);
    ffcc::status::set("mem1_base", static_cast<long long>(kMem1Base));
    ffcc::status::set("image_base", static_cast<long long>(image));
}
}  // namespace

// .CRT$XCB runs after the C runtime's own initializers (XCA) and before the compiler's C++ dynamic
// initializers (XCU), so MEM1 is ours before any game constructor runs.
#ifdef _WIN32
#pragma section(".CRT$XCB", read)
extern "C" __declspec(allocate(".CRT$XCB")) __attribute__((used)) void (*ffcc_early_mem1)(void) = early_mem1;
#else
// ELF: the first constructor priority a program may use; the game image's (reset.cpp) is 102
__attribute__((constructor(101), used)) static void ffcc_early_mem1([[maybe_unused]] int argc, [[maybe_unused]] char** argv) {
#ifndef __ANDROID__
    front_door(argc, argv);   // glibc hands a constructor main's arguments
#endif
    early_mem1();
}
#endif

namespace {
// --- the pipeline cache (FIX3, Aurora patch 0020) -----------------------------------------------
// Aurora skips a GX draw whose pipeline is still compiling (free play's default; run.py's headless
// runs block instead): the pop-in. Counted per game frame here, into status at exit:
// pipeline_skipped_draws, pipeline_skip_rows (frames in which the count grew), the first and last
// such row, the configs the warm-up loaded from user/pipeline_cache.db (pipeline_loaded_configs),
// the bundled seed's rows (pipeline_seed_rows), configs written this run, pipelines created and
// still queued at exit.
// The warm-up: the start-up queue (every config pipeline_cache.db and the seed remember) has drained
// at the first frame hook that sees Aurora's queuedPipelines at 0 (pipeline_warm_row; a run with
// nothing to warm is warm at row 0); pipeline_skipped_after_warm counts the skips after it.
uint64_t g_pipe_skipped = 0, g_pipe_skipped_at_warm = 0;
long long g_pipe_skip_rows = 0, g_pipe_skip_first = -1, g_pipe_skip_last = -1, g_pipe_warm_row = -1;

void pipeline_row(long long row) {
    AuroraPipelineStats s{};
    aurora_get_pipeline_stats(&s);
    if (s.skippedDraws != g_pipe_skipped) {
        g_pipe_skipped = s.skippedDraws;
        ++g_pipe_skip_rows;
        if (g_pipe_skip_first < 0) g_pipe_skip_first = row;
        g_pipe_skip_last = row;
    }
    if (g_pipe_warm_row < 0) {
        const AuroraStats* a = aurora_get_stats();
        if (a && a->queuedPipelines == 0) {
            g_pipe_warm_row = row;
            g_pipe_skipped_at_warm = s.skippedDraws;
        }
    }
}

void pipeline_status() {
    AuroraPipelineStats s{};
    aurora_get_pipeline_stats(&s);
    ffcc::status::set("pipeline_skipped_draws", static_cast<long long>(s.skippedDraws));
    ffcc::status::set("pipeline_skip_rows", g_pipe_skip_rows);
    ffcc::status::set("pipeline_skip_first_row", g_pipe_skip_first);
    ffcc::status::set("pipeline_skip_last_row", g_pipe_skip_last);
    ffcc::status::set("pipeline_warm_row", g_pipe_warm_row);
    ffcc::status::set("pipeline_skipped_after_warm",
                      g_pipe_warm_row < 0 ? -1LL : static_cast<long long>(s.skippedDraws - g_pipe_skipped_at_warm));
    ffcc::status::set("pipeline_loaded_configs", static_cast<long long>(s.loadedConfigs));
    ffcc::status::set("pipeline_seed_rows", static_cast<long long>(s.seedRows));
    ffcc::status::set("pipeline_written_configs", static_cast<long long>(s.writtenConfigs));
    ffcc::status::set("pipeline_rendered_draws", static_cast<long long>(s.renderedDraws));   // Aurora patch 0025
    if (const AuroraStats* a = aurora_get_stats()) {
        ffcc::status::set("pipelines_created", static_cast<long long>(a->createdPipelines));
        ffcc::status::set("pipelines_queued_at_exit", static_cast<long long>(a->queuedPipelines));
    }
}

// The boot's pipeline hold (pipeline_warmup_hold below): its numbers, for status and the log at its
// end, or at exit when the window was closed during it ("closed").
struct Hold {
    bool active = false;
    long long t0 = 0, freq = 1, ms = 0, presents = 0, max_gap_ms = 0;
    uint32_t configs = 0, left = 0;
    long long mark = -1, mark_ms = -1;   // FFCC_PIPELINE_HOLD_MARK=N (checks only): when N had compiled
};
Hold g_hold;

void hold_report(const char* outcome) {
    const uint32_t compiled = g_hold.configs - std::min(g_hold.left, g_hold.configs);
    ffcc::status::set("pipeline_hold", outcome);
    ffcc::status::set("pipeline_hold_ms", g_hold.ms);
    ffcc::status::set("pipeline_hold_compiled", static_cast<long long>(compiled));
    ffcc::status::set("pipeline_hold_left", static_cast<long long>(g_hold.left));
    ffcc::status::set("pipeline_hold_presents", g_hold.presents);
    ffcc::status::set("pipeline_hold_max_gap_ms", g_hold.max_gap_ms);
    if (g_hold.mark >= 0) ffcc::status::set("pipeline_hold_mark_ms", g_hold.mark_ms);
    std::printf("[port] pipeline warm-up: %s after %.1f s: %u queued, %u compiled, %u left; %lld presents, longest "
                "gap between event pumps %lld ms\n", outcome, double(g_hold.ms) / 1000.0, g_hold.configs, compiled,
                g_hold.left, g_hold.presents, g_hold.max_gap_ms);
    std::fflush(stdout);
    g_hold.active = false;
}

// --- exits --------------------------------------------------------------------------------------
void finish(const char* reason, int code) {
    if (g_hold.active) {   // the window was closed during the boot's pipeline hold
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        g_hold.ms = (t.QuadPart - g_hold.t0) * 1000 / g_hold.freq;
        if (const AuroraStats* a = aurora_get_stats()) g_hold.left = a->queuedPipelines;
        hold_report("closed");
    }
    ffcc::hud::warmup::finish();   // pipeline_hold_indicator_frames
    if (g_nw.pumps) {   // the online session's wait, windowed (net_wait)
        ffcc::status::set("net_wait_pumps", g_nw.pumps);
        ffcc::status::set("net_wait_presents", g_nw.presents);
        ffcc::status::set("net_wait_max_gap_ms", g_nw.max_gap_ms);
        ffcc::status::set("net_wait_ms", g_nw.ms);
        ffcc::hud::netwait::finish();
    }
    if (g_aurora_up) {   // the texture replacements' counters (Aurora patch 0021)
        ffcc::status::set("texture_replacement_pending", static_cast<long long>(aurora_texture_replacement_pending()));
        ffcc::status::set("texture_replacement_sync_loads", static_cast<long long>(aurora_texture_replacement_sync_loads()));
        ffcc::status::set("texture_replacement_lookups", static_cast<long long>(aurora_texture_replacement_lookups()));
        // the anisotropy and resample counters (Aurora patches 0040, 0041)
        AuroraAnisotropyStats as{};
        aurora_get_anisotropy_stats(&as);
        ffcc::status::set("anisotropy_samplers", static_cast<long long>(as.samplers));
        ffcc::status::set("anisotropy_samplers_aniso", static_cast<long long>(as.samplers_aniso));
        ffcc::status::set("anisotropy_binds_aniso", static_cast<long long>(as.binds_aniso));
        ffcc::status::set("anisotropy_arbitrary_kept", static_cast<long long>(as.arbitrary_kept));
        ffcc::status::set("anisotropy_arbitrary_given", static_cast<long long>(as.arbitrary_given));
        ffcc::status::set("anisotropy_binds", static_cast<long long>(as.binds));
        ffcc::status::set("anisotropy_binds_mipped", static_cast<long long>(as.binds_mipped));
        {
            static const char* kMin[8] = {"near", "linear", "near_mip_near", "lin_mip_near", "near_mip_lin", "lin_mip_lin", "6", "7"};
            std::string by;
            for (int i = 0; i < 8; ++i)
                if (as.binds_by_min[i]) by += std::string(by.empty() ? "" : ",") + kMin[i] + "=" + std::to_string(as.binds_by_min[i]);
            ffcc::status::set("anisotropy_binds_by_min", by.c_str());
        }
        AuroraResampleStats rs{};
        aurora_get_resample_stats(&rs);
        ffcc::status::set("resample_passes", static_cast<long long>(rs.passes));
        ffcc::status::set("resample_area", static_cast<long long>(rs.area));
        ffcc::status::set("resample_area_skipped", static_cast<long long>(rs.area_skipped));
        // textures and palettes the CPU rewrote in place (Aurora patch 0063): each
        // stale site "address width height format tlut count first_frame" (MEM1 is mapped at 0x80000000, so
        // a game address prints as the console's)
        AuroraTexRevalidateStats tr{};
        aurora_get_tex_revalidate_stats(&tr);
        ffcc::status::set("tex_invalidates", static_cast<long long>(tr.invalidates));
        ffcc::status::set("tex_revalidate_checks", static_cast<long long>(tr.checks));
        ffcc::status::set("tex_revalidate_bytes", static_cast<long long>(tr.check_bytes));
        ffcc::status::set("tex_stale_uploads", static_cast<long long>(tr.stale));
        ffcc::status::set("tlut_loads", static_cast<long long>(tr.tlut_loads));
        ffcc::status::set("tlut_changed", static_cast<long long>(tr.tlut_changed));
        ffcc::status::set("tex_revalidate_plant", static_cast<long long>(tr.plant));
        for (unsigned i = 0; i < tr.sites && i < AURORA_TEX_REVALIDATE_SITES; ++i) {
            const AuroraTexStaleSite& s = tr.site[i];
            char line[160];
            std::snprintf(line, sizeof line, "%llx %u %u %u %u %llu %llu",
                          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(s.data)), s.width, s.height,
                          s.format, s.is_tlut, s.count, s.first_frame);
            ffcc::status::push("tex_stale_sites", line);
        }
    }
    ffcc::listing::stop();       // the open list's post, when this game has one
    ffcc::net::finish(reason);   // the session's last rows to the peers, BYE, net_* (nothing unless FFCC_NET)
    if (ffcc::net::desync_at_end()) {   // the session ended on a fork: the run ends as a desync (net.cpp)
        reason = "desync";
        code = 75;   // net.cpp's kExitDesync
    }
    // unlocks still being sent, the achievements' counters (nothing when off); after the session's finish, whose
    // end confirms its last ticks (their frames evaluated first)
    // the played log's last summary: an online session's end (74: net.cpp, 75: a desync) comes here as a fatal stop, and is no crash
    ffcc::played::finish(!std::strcmp(reason, "crash") && code == 74 ? "the online session ended" : !std::strcmp(reason, "crash") && code == 75 ? "desync" : reason);
    ffcc::playrec::finish(reason);
    ffcc::ach::finish();
    ffcc::rb::finish();          // the census / probe report (nothing unless FFCC_RB_* is set)
    ffcc::sim::finish();         // sim_steps, sim_step_callers (nothing with the step off)
    ffcc::cmdreq::finish();      // the request/pad records, cmd_* counters
    ffcc::plugins::finish();     // the plugins' call counters (nothing without a plugin)
    ffcc::mog::finish();         // Mog in multiplayer's totals (nothing with the option off)
    ffcc::hud::radar::finish();  // tv_radar_* counters
    ffcc::ffwd::finish();  // ff_* counters (a span still held ends here)
    port_audio_finish();   // the FFCC_AUDIO_DUMP tail and the audio_* counters
    port_snd_finish();     // the sound replay's snd_replay_* counters
    ffcc::pacer::finish();   // pacer_* and boot keys
    ffcc::droid::finish();
    ffcc::fr::finish();      // frame_rate counters, FFCC_FR_LOG flushed
    ffcc::photo::finish();   // photo_* counters
    ffcc::debug::sampler_finish();
    ffcc::runtime::card_finish();   // the card image the game last wrote reaches the disk (patch 0009)
    ffcc::gba::lockstep_close();     // the files closed, the end-of-run memories written (FFCC_GBA_LOCKSTEP)
    if (g_aurora_up) pipeline_status();
    port_gx_det_finish();   // FFCC_GX_DET's totals (nothing when unset)
    if (g_aurora_up) ffcc::p5::lighting_status();   // the shaders built, per-pixel or not
    ffcc::status::set("rows", g_frames);
    ffcc::status::set("exit_reason", reason);
    ffcc::status::set("exit_code", code);
    ffcc::status::flush();
    ffcc::debug::write_null_json();
    ffcc::gamelist::flush(700);   // listing::stop's post on its way out
    std::fflush(nullptr);
}

void present_once();

[[noreturn]] void leave(const char* reason, int code) {
    // a clean end finishes the runtime's pending work (a frame capture still being read back)
    if (g_aurora_up && !g_leaving) {
        g_leaving = true;
        ffcc::winkeep::save();
        ffcc::runtime::finish(&present_once);
        ffcc::panes::finish(&present_once);
        ffcc::hud::mp::finish(&present_once);   // a shot's readback, the hud_* counters
        ffcc::hud::menus::finish(&present_once);   // the menu_view_* counters
        ffcc::presents::finish(&present_once);
        ffcc::shot::finish(&present_once);      // a screenshot still being read back
        // the configs still queued for user/pipeline_cache.db reach it (Aurora patch 0020): _Exit
        // below runs no Aurora shutdown, so the last area's pipelines were lost for the next start
        ffcc::status::set("pipeline_cache_flushed", aurora_pipeline_cache_flush() ? 1LL : 0LL);
        // the commands the game issued in the frame it leaves are processed before
        // Aurora's counters are read (tex_invalidates, pipeline_rendered_draws, ...): with the FIFO thread
        // (FFCC_GX_PROCESSING=thread) they counted however far that thread had got, a few frames' worth
        // apart between identical runs (22,015-22,021 invalidates)
        if (g_frame_begun) GXDrawDone();
    }
    finish(reason, code);
    if (ffcc::net::desync_at_end()) code = 75;   // as finish() recorded it
    std::_Exit(code);   // no static destructors: the game's globals were never meant to be torn down
}

int g_argc = 0;
char** g_argv = nullptr;
long long g_soft_resets = 0;

// The reboot's second half, on the new default thread (port_sdk_soft_reset): MEM1 as the reboot
// leaves it (ClearArena zeroes the arena; the boot info and the arena bounds are OSInit's), the
// game's RAM image (port/runtime/reset.cpp), then the game's main as at power-on. Aurora, the
// window, the disc, the card file, the runtime's rows and the virtual clock go on.
void reboot_entry() {
    std::memset(g_mem1, 0, kMem1Size);
    AuroraFillBootInfo();
    AuroraInitArena();
    port_reset_game_image();
    ffcc::runtime::on_reboot();
    OSInit();
    ffcc_game_main(g_argc, g_argv);
    leave("exit", 0);
}

// OSResetSystem (graphic.cpp's reset-switch check: the game has set the display black and
// cancelled its tagged alarms): a restart is a reboot in-process (a soft reset,
// not an exit). The GX
// FIFO is drained first (Aurora's thread may still read MEM1), the audio DMA stops
// (__OSStopAudioSystem). Any other kind (hot reset, shutdown: the game never asks) exits as before.
void on_reset(int reset, uint32_t code, int force_menu) {
    (void)code, (void)force_menu;
    if (reset != OS_RESET_RESTART) {
        finish("reset", 0);
        return;
    }
    ++g_soft_resets;
    ffcc::status::set("soft_resets", g_soft_resets);
    ffcc::status::set("soft_reset_row", ffcc::runtime::current_row());
    ffcc::played::event("a soft reset");
    std::printf("[port] soft reset at row %lld (field %u)\n", ffcc::runtime::current_row(), port_vi_fields());
    std::fflush(stdout);
    GXDrawDone();
    ffcc::fr::reset();   // the next span is held (nothing recorded before the reboot is replayed)
    ffcc::photo::on_reset();   // an armed photo mode starts over
    ffcc::ach::reset();        // a console reset for the achievements' progress (rc_client_reset)
    port_audio_reboot();
    port_sdk_soft_reset(&reboot_entry);
}

void on_fatal(int code, const char* why) {
    ffcc::status::set("exit_why", why ? why : "");
    finish("crash", code);
}

void on_crash() {
    ffcc::runtime::card_crash_flush();   // best effort, bounded, lock-free: a save the game saw done
    ffcc::status::set("rows", g_frames);
    ffcc::status::set("exit_reason", "crash");
    ffcc::status::flush();
    ffcc::played::crash_note();
}

// --- 3. the disc --------------------------------------------------------------------------------
bool sha1_file(const char* path, char out_hex[41], std::string& why) {
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        why = "cannot open (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
#ifndef _WIN32
    {   // Linux: port/compat/linux/sha1.h
        const DWORD chunk = 8u << 20;
        std::vector<unsigned char> buf(chunk);
        ffcc::sha1::Ctx c;
        DWORD got = 0;
        bool ok = true;
        while ((ok = ReadFile(f, buf.data(), chunk, &got, nullptr)) && got) ffcc::sha1::update(c, buf.data(), got);
        CloseHandle(f);
        if (!ok) {
            why = "read failed";
            return false;
        }
        unsigned char digest[20];
        ffcc::sha1::finish(c, digest);
        for (int i = 0; i < 20; ++i) std::snprintf(out_hex + 2 * i, 3, "%02x", digest[i]);
        return true;
    }
#else
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) == 0 &&
              BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0;
    const DWORD chunk = 8u << 20;
    auto* buf = static_cast<unsigned char*>(VirtualAlloc(nullptr, chunk, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    DWORD got = 0;
    while (ok && ReadFile(f, buf, chunk, &got, nullptr) && got)
        ok = BCryptHashData(h, buf, got, 0) == 0;
    unsigned char digest[20] = {};
    ok = ok && BCryptFinishHash(h, digest, sizeof digest, 0) == 0;
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    VirtualFree(buf, 0, MEM_RELEASE);
    CloseHandle(f);
    if (!ok) {
        why = "read or hash failed";
        return false;
    }
    for (int i = 0; i < 20; ++i) std::snprintf(out_hex + 2 * i, 3, "%02x", digest[i]);
    return true;
#endif
}

// The save this run starts from, for a recording's header (port/debug/play_record.h): "KIND SIZE SHA1" or "none".
std::string start_card(const std::string& user_dir) {
    if (!env("FFCC_PLAY_RECORD")) return "none";
    const std::string raw = ffcc::runtime::card_file();
    const std::string path = !raw.empty() ? raw : ffcc::saveimport::card_dir(user_dir) + "/" + ffcc::saveimport::kFileName;
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    char hex[41] = {};
    std::string why;
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fa) || !sha1_file(path.c_str(), hex, why)) return "none";
    return std::string(raw.empty() ? "gci " : "raw ") + std::to_string(fa.nFileSizeLow) + " " + hex;
}

// Returns "" when the disc is the pin, else why not. The hash is cached by path+size+mtime.
std::string check_disc(const char* path, const std::string& user_dir) {
    const bool picked = ffcc::droid::picked(path);   // Android: the address its file picker gave
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    unsigned long long size = 0, mtime = 0;
    if (picked ? !ffcc::droid::picked_stat(path, size, mtime) : !GetFileAttributesExA(path, GetFileExInfoStandard, &fa))
        return std::string("cannot stat ") + path;
    if (!picked) {
        size = (static_cast<unsigned long long>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
        mtime = (static_cast<unsigned long long>(fa.ftLastWriteTime.dwHighDateTime) << 32) | fa.ftLastWriteTime.dwLowDateTime;
    }
    if (!picked && size != static_cast<unsigned long long>(FFCC_PIN_DISC_SIZE))   // a picked one may be compressed: its disc's hash decides
        return "size " + std::to_string(size) + " is not the pinned disc's " + std::to_string((unsigned long long)FFCC_PIN_DISC_SIZE);
    char full[MAX_PATH * 2] = {};
    GetFullPathNameA(path, sizeof full, full, nullptr);
    const std::string key = std::string(picked ? path : full) + "|" + std::to_string(size) + "|" + std::to_string(mtime);
    const std::string cache = user_dir + FFCC_SEP "disc-sha1.txt";
    char hex[41] = {};
    if (FILE* c = std::fopen(cache.c_str(), "rb")) {
        char line[2048] = {};
        size_t n = std::fread(line, 1, sizeof line - 1, c);
        std::fclose(c);
        line[n] = 0;
        const char* sp = std::strrchr(line, ' ');
        if (sp && std::string(line, sp - line) == key && std::strlen(sp + 1) >= 40) std::memcpy(hex, sp + 1, 40);
    }
    if (!hex[0]) {
        std::string why;
        if (picked ? !ffcc::droid::picked_sha1(path, hex) : !sha1_file(path, hex, why)) return picked ? "read failed" : why;
        if (FILE* c = std::fopen(cache.c_str(), "wb")) {
            std::fprintf(c, "%s %s", key.c_str(), hex);
            std::fclose(c);
        }
    }
    if (std::strcmp(hex, FFCC_PIN_DISC_SHA1) != 0)
        return std::string("SHA-1 ") + hex + " is not the pinned USA disc's " FFCC_PIN_DISC_SHA1;
    return "";
}

// --- 4. Aurora ------------------------------------------------------------------------------------
int64_t virtual_time(void*) { return port_virtual_ticks(); }

void aurora_log(AuroraLogLevel level, const char* module, const char* message, unsigned int) {
    static const char* names[] = {"DEBUG", "INFO", "WARNING", "ERROR", "FATAL"};
    // GX work that reached Aurora with no frame open, by Aurora's own warnings (recording.cpp's
    // check_recording and push_command): status gx_no_frame, which every session check holds at 0
    if (level == LOG_WARNING && message &&
        (std::strstr(message, "called outside an active frame") || !std::strncmp(message, "Dropping command ", 17)))
        ffcc::status::count("gx_no_frame", "aurora_warnings");
    if (level == LOG_INFO && message && !std::strncmp(message, "Graphics adapter information", 28)) ffcc::played::adapter(message);
    if (level >= LOG_WARNING || env("FFCC_AURORA_LOG"))
        std::fprintf(stderr, "[aurora %s %s] %s\n", names[level < 5 ? level : 4], module ? module : "", message);
    if (level == LOG_FATAL) {
        std::fflush(nullptr);
        std::abort();   // the crash report names the caller
    }
}

AuroraBackend backend_of(const char* s) {
    if (!s) return BACKEND_AUTO;
    if (!std::strcmp(s, "null")) return BACKEND_NULL;
    if (!std::strcmp(s, "d3d12")) return BACKEND_D3D12;
    if (!std::strcmp(s, "vulkan")) return BACKEND_VULKAN;
    if (!std::strcmp(s, "d3d11")) return BACKEND_D3D11;
    return BACKEND_AUTO;
}

// widescreen `auto`: the picture follows the window's shape (never narrower than 4:3)
// (g_present_*: the menu during the game changes them, and a rollback must not take that back)
bool g_present_auto_aspect = false;
float g_present_last_aspect = 0.0f;
void update_auto_aspect() {
    if (!g_present_auto_aspect) return;
    // FFCC_PLANT=aspect_start_only (aspect_tests.py's control): the window's shape read at the start only
    static const bool s_start_only = env("FFCC_PLANT") && !std::strcmp(env("FFCC_PLANT"), "aspect_start_only");
    if (s_start_only) return;
    const AuroraWindowSize ws = aurora_get_window_size();
    if (!ws.width || !ws.height) return;
    const float a = float(ws.width) / float(ws.height);
    if (std::fabs(a - g_present_last_aspect) < 1e-3f) return;
    g_present_last_aspect = a;
    ffcc::p5::set_display_aspect(a);
    const float w = ffcc::p5::widescreen_aspect();
    aurora_set_display_aspect(w > 0.0f ? w : 4.0f / 3.0f);
}

// the anisotropy option (Aurora patch 0040): the game's linear-filtered textures (trilinear
// with real mipmaps; bilinear without, at their one level: the dungeon route's are all bilinear)
// sampled at least at this anisotropy (the game asks GX_ANISO_1 everywhere; its texture objects
// are not touched). E9, the resampler option (patch 0041): the EFB into the window with the area
// sampler where it downscales (resolution above the window), bilinear otherwise (upstream's default)
void apply_sampling() {
    const std::string& an = ffcc::options::get("anisotropy");
    const uint16_t level = an == "16x" ? 16 : an == "4x" ? 4 : 1;
    aurora_set_texture_anisotropy(level);
    ffcc::status::set("anisotropy_level", static_cast<long long>(aurora_get_texture_anisotropy()));
    aurora_set_resampler(ffcc::options::get("resampler") == "area" ? SAMPLER_AREA : SAMPLER_BILINEAR);
}

// The picture's shape (FIX3, Aurora patch 0019). The game draws a 640x448 EFB that the console's
// VI shows as a 4:3 picture; Aurora sized the EFB to the whole window, so play showed it
// stretched (1.33x too wide in 16:9). In a window the EFB is now the largest 4:3
// rectangle, centred, the rest black. FFCC_ASPECT=stretch is the old behaviour (the check's
// control); FFCC_ASPECT=W:H another shape (headless too). Headless runs keep their EFB by
// default, so every picture check (EFB captures, present logs) reads what it always did.
void apply_aspect() {
    const char *as = env("FFCC_ASPECT"), *headless = env("FFCC_HEADLESS");
    const bool windowed = !(headless && !std::strcmp(headless, "1"));
    float aspect = windowed ? 4.0f / 3.0f : 0.0f;
    // widescreen (port/p5/picture.cpp): the EFB takes the picture's shape, headless too, so
    // the margins are drawn and read back; `auto` follows the window (update_auto_aspect)
    g_present_auto_aspect = false;
    g_present_last_aspect = 0.0f;
    if (ffcc::p5::widescreen_aspect() > 0.0f) {
        aspect = ffcc::p5::widescreen_aspect();
        if (ffcc::p5::widescreen_auto() && windowed) {
            const AuroraWindowSize ws = aurora_get_window_size();
            if (ws.width && ws.height) ffcc::p5::set_display_aspect(float(ws.width) / float(ws.height));
            aspect = ffcc::p5::widescreen_aspect() > 0.0f ? ffcc::p5::widescreen_aspect() : 4.0f / 3.0f;
            g_present_auto_aspect = true;
        }
    }
    if (as) {
        unsigned aw = 0, ah = 0;
        if (!std::strcmp(as, "stretch") || !std::strcmp(as, "0")) aspect = 0.0f;
        else if (std::sscanf(as, "%u:%u", &aw, &ah) == 2 && aw && ah) aspect = static_cast<float>(aw) / static_cast<float>(ah);
    }
    aurora_set_display_aspect(aspect);
    char text[32] = "stretch";
    if (aspect > 0.0f) std::snprintf(text, sizeof text, "%.6f", aspect);
    ffcc::status::set("display_aspect", text);   // "1.333333" (4:3) or "stretch"
}

// the resolution option (port/options.h): "window" (off) keeps the EFB at the window's
// size (today's play; 640x448 headless); Nx fixes it at the game's 640x448 times N whatever the
// window (Aurora's VISetFrameBufferScale; with the 4:3 display aspect the height is 448 x N and
// the width 4:3 of it), resampled to the window at present. Nothing rendered is read back into
// the game: EFB copies scale with it and are sampled by normalised coordinates.
void apply_resolution() {
    const std::string& res = ffcc::options::get("resolution");
    float scale = 0.0f;
    if (res != "window") scale = static_cast<float>(std::atoi(res.c_str()));
    VISetFrameBufferScale(scale);
    ffcc::status::set("efb_scale", static_cast<long long>(scale));   // 0 = the window's size
}

// The menu during the game changed an option read here (port/p5/options_menu.h)
void apply_option(const char* name) {
    const std::string n = name;
    if (n == "widescreen") apply_aspect();
    else if (n == "resolution") apply_resolution();
    else if (n == "anisotropy" || n == "resampler") apply_sampling();
}

// Closing the window (its X, Alt+F4), or the options menu's "Quit game" (the same event): while the game is at its memory
// card the game goes on until the save is written, for a save's header comes some frames before its data. A second
// close ends it at once. Presentation state, so not in the rollback snapshot.
constexpr uint64_t kCloseMost = 10'000'000'000ull;   // wall: a card that never comes to rest doesn't keep the player
constexpr uint64_t kCloseAgain = 400'000'000ull;     // wall: one press of the X comes as two events (SDL: the window's, and quit)
constexpr long long kCardRest = 30;   // rows: a character's move between villages writes two files, one after the other
uint64_t g_present_close_at = 0;      // when it was asked for; 0: it wasn't
long long g_present_close_row = 0, g_present_close_busy = 0;   // the row then, and the last row the card was in use

void close_now(const char* how) {
    ffcc::status::set("close_how", how);
    ffcc::status::set("close_waited_rows", g_frames - g_present_close_row);
    leave("exit", 0);
}

void close_asked() {
    const uint64_t now = SDL_GetTicksNS();
    ffcc::status::count("close_events", "n");
    if (g_present_close_at) {
        if (now - g_present_close_at >= kCloseAgain) close_now("again");
        return;
    }
    if (g_leaving || !port_card_busy()) leave("exit", 0);
    g_present_close_at = now;
    g_present_close_row = g_present_close_busy = g_frames;
    ffcc::played::event("closing: the game's save first");
}

void close_wait() {
    if (!g_present_close_at || g_leaving) return;
    if (port_card_busy()) g_present_close_busy = g_frames;
    if (g_frames - g_present_close_busy > kCardRest) close_now("saved");
    if (SDL_GetTicksNS() - g_present_close_at > kCloseMost) close_now("bound");
}

void pump() {
    const ffcc::played::Timed timed(ffcc::played::kWindow);
    ffcc::droid::pump();
    const AuroraEvent* ev = ffcc::droid::away() ? nullptr : aurora_update();
    while (ev && ev->type != AURORA_NONE) {
        if (ev->type == AURORA_EXIT) close_asked();
        if (ev->type == AURORA_SDL_EVENT) {
            ffcc::played::sdl_event(ev->sdl);
            ffcc::shot::on_event(ev->sdl);    // the screenshot key
            ffcc::fullscreen::on_event(ev->sdl);   // F11
            if (!ffcc::optmenu::open()) {
                ffcc::photo::on_event(ev->sdl);   // photo mode's key, and its controls in a session
                ffcc::ffwd::on_event(ev->sdl);    // the fast-forward key
            }
            ffcc::droid::event(ev->sdl);
        }
        ++ev;
    }
    port_audio_watch();
    ffcc::ffwd::update();   // the key or the controller's button held, or not
    ffcc::hud::maptoggle::update();
    ffcc::winkeep::sample();
    update_auto_aspect();
    close_wait();
}

// FFCC_FRAME_TIMES=PATH (a measurement aid): one CSV line per VIWaitForRetrace entry,
// QueryPerformanceCounter microseconds at the entry (the game's frame done), after
// aurora_end_frame (submitted/presented) and after aurora_begin_frame (next frame acquired).
FILE* g_frame_times = nullptr;
double g_qpc_us = 0.0;
double qpc_now_us() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * g_qpc_us;
}

// port/p5/frame_rate.h: with frame_rate on, the live frame ends silent at the VI wait (its
// GPU work and the runtime's captures as before, no present) and every picture is a replay,
// presented by the slots below from the retrace while the game waits; the next live frame begins
// after them.
// The live frame ended at the VI wait and its slots are due at the next live retrace (frame_rate on). Presentation
// state, kept out of the rollback snapshot with g_frame_begun.
bool g_in_vi_wait = false;

void end_live_silent() {
    if (!g_frame_begun) return;
    aurora_set_frame_silent(true);
    aurora_end_frame();
    aurora_set_frame_silent(false);
    g_frame_begun = false;
}

// The one way a frame is begun where the game's GX work may follow
// (the game's own frames; never a presentation-only frame: fr_slots', photo mode's pictures). GX work with no frame
// reaches Aurora's recorder with none: null reads in get_render_target_size (a viewport), then an access violation in
// get_render_target_layout (a draw) or resolve_pass_into (a copy). Two crashes were a rollback's replay
// after a frame_rate VI wait (the live frame ended there, its next begun at the live retrace, which a quiet replay
// skipped). aurora_begin_frame() can also fail (window::prepare_frame: a hidden window, a lost surface; no staging
// buffer): then it is tried again, the window's events pumped between tries, until a frame begins. Status
// aurora_frames: begin_failed (each failed try), begin_waits (each begin that needed more than one), and gx_no_frame
// (no_frame_at_retrace: the game resumed with none; Aurora's own warnings, aurora_log) for the checks to hold at 0.
//   FFCC_PLANT_BEGIN_FAIL=ROW[:N]  from row ROW, the next N (default 3) game-frame begins fail as Aurora's would
//                                   (frame_tests.py's plant)
//   FFCC_FRAME_RETRY=0             a failed begin is left as it was before this fix (the plant's control)
//   FFCC_FRAME_PLANT=replay_begin  a quiet replay's retrace begins no frame, as before this fix (the replay case's control)
int g_begin_plant_left = -1;   // -1: no plant armed yet
bool begin_game_frame(const char* why) {
    if (g_frame_begun) return true;
    if (!g_aurora_up) return false;   // before main's first begin: as before this fix
    const ffcc::played::Timed timed(ffcc::played::kDraw);   // it can wait for the renderer to free a frame
    static const bool s_retry = !env("FFCC_FRAME_RETRY") || std::strcmp(env("FFCC_FRAME_RETRY"), "0");
    static long long s_plant_row = -1;
    static bool s_plant_read = false;
    if (!s_plant_read) {
        s_plant_read = true;
        if (const char* p = env("FFCC_PLANT_BEGIN_FAIL")) {
            s_plant_row = std::atoll(p);
            const char* c = std::strchr(p, ':');
            g_begin_plant_left = c ? std::atoi(c + 1) : 3;
            ffcc::status::set("begin_plant", p);
        }
    }
    unsigned long long waited_ms = 0;
    for (int tries = 0;; ++tries) {
        const bool planted = s_plant_row >= 0 && g_frames >= s_plant_row && g_begin_plant_left > 0;
        if (planted) --g_begin_plant_left;
        if (!planted && aurora_begin_frame()) {
            g_frame_begun = true;
            if (tries) {
                ffcc::status::count("aurora_frames", "begin_waits");
                ffcc::status::count("aurora_frames_begin_wait_ms", why, static_cast<long long>(waited_ms));
            }
            return true;
        }
        ffcc::status::count("aurora_frames", "begin_failed");
        if (!tries) std::fprintf(stderr, "[port] no frame to draw into (%s, row %lld): %s\n", why, g_frames,
                                 s_retry ? "trying again" : "left (FFCC_FRAME_RETRY=0)");
        if (!s_retry) return false;
        pump();   // closing the window still ends the run (leave)
        SDL_Delay(planted ? 0 : 5);
        waited_ms += planted ? 0 : 5;
    }
}

void fr_slots(double limit) {
    const ffcc::played::Timed timed(ffcc::played::kDraw);
    ffcc::fr::Slot s;
    while (ffcc::fr::next_slot(limit, &s)) {
        if (ffcc::droid::away()) continue;   // nobody sees it
        // fast-forward presents whole frames only, at most once a refresh (the rest dropped)
        if (ffcc::ffwd::active() && (s.j < s.n || ffcc::ffwd::skip_present())) continue;
        if (ffcc::fr::skip_late(s, ffcc::pacer::field_time(s.field), ffcc::pacer::now_us())) continue;
        const ffcc::state::PresentWrites writes(ffcc::state::kPresentSlot);   // FFCC_P5_DRAWONLY_LIST
        ffcc::state::plant_present_write();
        ffcc::fr::SlotTimes tm;   // where the present's time went (the FR log)
        tm.slot = ffcc::pacer::now_us();
        // queued ahead (the default), drawn from half a slot before its time and presented by Aurora's
        // render worker a slot after it, the frame ended at once; FFCC_FR_AHEAD=0, the control: drawn, waited for
        // here, presented at its time
        const bool ahead = ffcc::fr::ahead() > 0;
        if (ahead) ffcc::pacer::wait_field_time(ffcc::fr::draw_field(s));
        end_live_silent();
        if (!aurora_begin_frame()) continue;
        tm.begun = ffcc::pacer::now_us();
        {   // what the begin waited for (Aurora patch 0071)
            int64_t slot_ns = 0, staging_ns = 0;
            aurora_last_begin_waits(&slot_ns, &staging_ns);
            tm.slotw = slot_ns / 1000;
            tm.stagew = staging_ns / 1000;
        }
        ffcc::fr::draw(s);   // drawn first, presented at its time
        ffcc::panes::compose(g_frames);
        ffcc::hud::radar::compose(g_frames);
        ffcc::hud::mp::compose(g_frames);
        ffcc::hud::menus::compose(g_frames);   // the menu view (menu_view)
        ffcc::plugins::present(port_vi_fields());   // the mod plugins' overlays
        ffcc::ach::compose();   // the achievements' notices (nothing unless signed in and played)
        ffcc::hud::warmup::compose();
        ffcc::optmenu::compose();
        tm.drawn = ffcc::pacer::now_us();
        const long long due = ahead ? ffcc::fr::present_due(ffcc::pacer::field_time(s.field))
                                    : ffcc::pacer::wait_field_time(s.field);
        const unsigned long long seq = ffcc::presents::seq();
        ffcc::presents::before_end_frame(g_frames - 1, s.j >= s.n ? "frw" : "frb");
        ffcc::fr::before_end_frame(due);   // Aurora patch 0069: the present's time (ahead) and its tag
        const long long at = ffcc::pacer::now_us();   // issued (Aurora's render thread presents it)
        aurora_end_frame();
        tm.ended = ffcc::pacer::now_us();
        ffcc::ffwd::presented();
        ffcc::fr::presented(s, due, at, seq, tm);
        ffcc::runtime::after_present();
        ffcc::panes::after_present();
        ffcc::hud::mp::after_present();
        ffcc::hud::warmup::after_present();
        ffcc::p5::post_after_present();   // status post_passes
        ffcc::p5::flare_status();         // status flare_*
        ffcc::p5::shadow_status();        // status shadow_*
        ffcc::presents::after_present();
        ffcc::shot::after_present();     // a pressed screenshot's readback, written as PNG
    }
}

bool presents_quietly() {
    // a quiet replayed field (a rollback's) presents nothing: Aurora's resim mode (patch 0029, set by
    // port_sim_step) records none of its draws, so skipping end/begin frame doesn't grow the recording
    // (without it: abort in gfx::push, mp4_field row 2,418). FFCC_P6_QUIET_PRESENT=0 presents them
    static const bool s_on = !env("FFCC_P6_QUIET_PRESENT") || std::strcmp(env("FFCC_P6_QUIET_PRESENT"), "0");
    return s_on;
}

// The game's frame boundary (its VI wait, or a flip without one: port_late_flip) in a quiet replay
void replayed_boundary() {
    // in the replay's last fields (their draws recorded) a VI wait starts the frame
    // afresh: what was recorded so far (the mispredicted run's draws before the episode, the replay's
    // clears and copies without draws) ends silently, so the frame presented after the replay is the
    // one the replay drew (measured: a 64 x 64 block of the game's top-left render-to-texture clear
    // left over the first live frame otherwise)
    // sim.h take_drawn: also when an earlier field of this frame drew (a copying one) and this
    // quiet field holds the frame's VI wait, or the recording grows over a long replay
    // and where the replay's plan restarts the frame (the live frames, or a later wanted copy, draw
    // on the target from this VI wait on, as the unrolled run did), drawn here or not
    const bool drawn = ffcc::sim::take_drawn();
    // with frame_rate on, a game frame ended in a quiet replay is never presented; the next frame's
    // stream starts from its own beginning (else the replay's frames pile into the next span's replay)
    ffcc::fr::replayed_frame_end();
    if (ffcc::sim::replay_draws() || drawn || ffcc::sim::replay_restart()) {
        const long long t0 = ffcc::pacer::now_us();
        end_live_silent();
        const long long t1 = ffcc::pacer::now_us();
        begin_game_frame("replay_restart");
        ffcc::status::count("aurora_frames", "replay_restart");
        // R4's breakdown: what a drawn replayed field's frame restart costs, end and begin apart
        ffcc::status::count("rb_replay_restart_us", "end", t1 - t0);
        ffcc::status::count("rb_replay_restart_us", "begin", ffcc::pacer::now_us() - t1);
    }
}

// The options menu is open offline (port/p5/options_menu.h): the game waits here, between two frames. A frame that draws
// nothing shows the last picture again (the present hold), under the overlays as they are now.
void menu_pause() {
    if (!ffcc::optmenu::paused()) return;
    ffcc::played::hold_begin(nullptr);   // options_menu.cpp logs it
    do {
        const uint64_t t0 = SDL_GetTicksNS();
        if (aurora_begin_frame()) {
            ffcc::panes::compose(g_frames);
            ffcc::hud::radar::compose(g_frames);
            ffcc::hud::mp::compose(g_frames);
            ffcc::hud::menus::compose(g_frames);
            ffcc::plugins::present(port_vi_fields());
            ffcc::ach::compose();
            ffcc::optmenu::compose();
            ffcc::presents::before_end_frame(g_frames - 1, "menu");
            aurora_end_frame();
            ffcc::presents::after_present();
            ffcc::shot::after_present();
            ffcc::p5::post_after_present();
        }
        ffcc::gbapads::before_pump(g_frames);   // with a controller connected a key waits there for its verdict
        ffcc::optmenu::before_pump(g_frames - 1);
        pump();
        ffcc::optmenu::after_pump();
        constexpr uint64_t kPeriod = 16'666'667ull;
        if (const uint64_t took = SDL_GetTicksNS() - t0; took < kPeriod) SDL_DelayPrecise(kPeriod - took);
    } while (ffcc::optmenu::paused());
    ffcc::played::hold_end();
}

// VIWaitForRetrace entry (W3's hook): present the frame the game drew, pump events, begin the next.
void on_vi_wait(uint32_t) {
    const bool quiet_present = presents_quietly();
    ffcc::sim::note_vi_wait();   // the replay plan's VI wait; a live frame's check (before it ends)
    if (quiet_present && ffcc::sim::quiet()) {
        replayed_boundary();
        return;
    }
    const ffcc::played::Timed timed(ffcc::played::kDraw);
    ffcc::sim::take_drawn();   // a presented frame ends what was drawn
    const ffcc::state::PresentWrites writes(ffcc::state::kPresentVi);   // FFCC_P5_DRAWONLY_LIST
    ffcc::listing::frame();
    ffcc::fr::rest_decide(ffcc::net::active() ? ffcc::net::stall_ms() : 0);   // on a machine too slow for both, this frame itself
    if (ffcc::fr::on() && !ffcc::fr::resting()) {
        const double t_in = g_frame_times ? qpc_now_us() : 0.0;
        if (g_frame_begun) {
            ffcc::panes::before_capture();
            ffcc::runtime::before_present();   // FFCC_CAPTURE_ROW: the live EFB, as without the option
            const long long l0 = ffcc::pacer::now_us();
            ffcc::fr::tag_live_end();   // its render worker times (the FR log's lw* columns)
            end_live_silent();
            ffcc::fr::live_end_times(l0, ffcc::pacer::now_us());   // the FR log's live0/live1
        }
        const double t_out = g_frame_times ? qpc_now_us() : 0.0;
        ffcc::fr::live_frame_end(g_frames - 1, false);   // slots of the old span not shown are dropped
        ffcc::shot::before_pump(g_frames - 1);   // FFCC_SCREENSHOT_PRESS (tests)
        ffcc::fullscreen::before_pump(g_frames - 1);   // FFCC_FULLSCREEN_PRESS (tests)
        ffcc::photo::before_pump(g_frames - 1);  // FFCC_PHOTO_SCRIPT (tests)
        ffcc::ffwd::before_pump(g_frames - 1);   // FFCC_FF_SCRIPT (tests)
        ffcc::gbapads::before_pump(g_frames);
        ffcc::optmenu::before_pump(g_frames - 1);
        pump();
        ffcc::optmenu::after_pump();
        menu_pause();
        ffcc::photo::frame_boundary();   // an armed photo mode records the next live frame from its start
        if (g_frame_times) {   // as below (the live frame's end; its next begin is at the retrace)
            static bool s_sized_fr = false;
            if (!s_sized_fr) {
                s_sized_fr = true;
                const AuroraWindowSize ws = aurora_get_window_size();
                std::fprintf(g_frame_times, "# window %ux%u fb %ux%u native %ux%u scale %.2f backend %d\n", ws.width,
                             ws.height, ws.fb_width, ws.fb_height, ws.native_fb_width, ws.native_fb_height, ws.scale,
                             static_cast<int>(aurora_get_backend()));
            }
            std::fprintf(g_frame_times, "%.1f,%.1f,%.1f\n", t_in, t_out, qpc_now_us());
        }
        g_in_vi_wait = true;
        ffcc::status::count("aurora_frames", "vi_wait");
        ffcc::runtime::after_present();
        return;
    }
    const double t_enter = g_frame_times ? qpc_now_us() : 0.0;
    double t_end = t_enter;
    if (g_frame_begun && ffcc::ffwd::skip_present()) {
        // fast-forward presents at most once a refresh; this frame ends silent (its GPU work and
        // its EFB copies still run, Aurora patch 0026), the next frame begins as usual
        ffcc::runtime::before_present();   // FFCC_CAPTURE_ROW: as without the key
        end_live_silent();
        if (g_frame_times) t_end = qpc_now_us();
    } else if (g_frame_begun) {
        ffcc::panes::before_capture();     // only the pane tests' planted control draws here
        ffcc::runtime::before_present();   // FFCC_CAPTURE_ROW: the EFB as drawn, before the frame ends
        ffcc::panes::compose(g_frames);    // the GBA panes, composited at present (ImGui)
        ffcc::hud::radar::compose(g_frames);   // the TV radar (tv_radar; ImGui)
        ffcc::hud::mp::compose(g_frames);      // the multiplayer HUD (hud; ImGui)
        ffcc::hud::menus::compose(g_frames);   // the menu view (menu_view; ImGui)
        ffcc::plugins::present(port_vi_fields());   // the mod plugins' overlays (ImGui)
        ffcc::hud::warmup::compose();          // nothing once the boot's hold has ended
        ffcc::ach::compose();                  // the achievements' notices (nothing unless signed in and played)
        ffcc::optmenu::compose();
        ffcc::presents::before_end_frame(g_frames - 1, "vi");   // FFCC_PRESENT_LOG
        ffcc::fr::tag_live_end();   // resting: presented at once (nothing with frame_rate off)
        aurora_end_frame();
        g_frame_begun = false;
        ffcc::fr::live_frame_end(g_frames - 1, false);   // resting: recorded still, for when it goes on again
        port_gx_det_frame(g_frames - 1);   // FFCC_GX_DET's line for the frame (nothing when unset)
        ffcc::ffwd::presented();   // a fast-forward's present (nothing when not held)
        if (g_frame_times) t_end = qpc_now_us();
    }
    ffcc::shot::before_pump(g_frames - 1);   // FFCC_SCREENSHOT_PRESS (tests)
    ffcc::fullscreen::before_pump(g_frames - 1);   // FFCC_FULLSCREEN_PRESS (tests)
    ffcc::photo::before_pump(g_frames - 1);  // FFCC_PHOTO_SCRIPT (tests)
    ffcc::ffwd::before_pump(g_frames - 1);   // FFCC_FF_SCRIPT (tests)
    ffcc::gbapads::before_pump(g_frames);   // FFCC_TEST_PADS (pad_tests' virtual pads); else nothing
    ffcc::optmenu::before_pump(g_frames - 1);
    pump();
    ffcc::optmenu::after_pump();
    menu_pause();
    ffcc::photo::frame_boundary();   // an armed photo mode records the next frame from its start
    begin_game_frame("vi_wait");   // tried again until a frame begins (status aurora_frames.begin_failed)
    if (g_frame_times) {
        static bool s_sized = false;
        if (!s_sized) {   // the first line: the window and EFB sizes Aurora resolved
            s_sized = true;
            const AuroraWindowSize ws = aurora_get_window_size();
            std::fprintf(g_frame_times, "# window %ux%u fb %ux%u native %ux%u scale %.2f backend %d\n", ws.width,
                         ws.height, ws.fb_width, ws.fb_height, ws.native_fb_width, ws.native_fb_height, ws.scale,
                         static_cast<int>(aurora_get_backend()));
        }
        std::fprintf(g_frame_times, "%.1f,%.1f,%.1f\n", t_enter, t_end, qpc_now_us());
    }
    {   // the EFB the game drew its first frame into (the resolution option's effect). A live present's
        // observer: g_present_* is never in a rollback snapshot (port/p6/state.cpp kSkip: restored and
        // not set again by a quiet replay, it made a replayed tick's digest differ from a presented one's: R6 forks)
        static bool g_present_efb = false;
        if (!g_present_efb && g_frames > 0) {
            g_present_efb = true;
            const AuroraWindowSize ws = aurora_get_window_size();
            char text[32];
            std::snprintf(text, sizeof text, "%ux%u", ws.fb_width, ws.fb_height);
            ffcc::status::set("efb_size", text);
        }
    }
    ffcc::status::count("aurora_frames", "vi_wait");
    ffcc::runtime::after_present();
    ffcc::panes::after_present();
    ffcc::hud::mp::after_present();
    ffcc::hud::warmup::after_present();
    ffcc::p5::post_after_present();   // status post_passes
    ffcc::p5::flare_status();         // status flare_*
    ffcc::p5::shadow_status();        // status shadow_*
    ffcc::presents::after_present();
    ffcc::shot::after_present();     // a pressed screenshot's readback, written as PNG
}

// photo mode (port/p5/photo.h): called inside the game's CGraphicPcs::drawEnd order once an armed
// photo mode has recorded the frame from its start. The frame is presented as its VI wait would have
// (its overlays, the present log's kind "ph_live"; with frame_rate on it ends silent and becomes the
// span's frame, as there), then each picture of the session replays it through the free camera, until
// the exit picture (the frame as drawn); then a new Aurora frame for the rest of the game's pass. No VI
// field, no game code and no virtual time pass meanwhile.
void photo_session() {
    const long long row = g_frames - 1;
    if (g_frame_begun) {
        if (ffcc::fr::on()) {
            end_live_silent();
            ffcc::fr::live_frame_end(row, false);
        } else {
            ffcc::panes::compose(g_frames);
            ffcc::hud::radar::compose(g_frames);
            ffcc::hud::mp::compose(g_frames);
            ffcc::hud::menus::compose(g_frames);
            ffcc::plugins::present(port_vi_fields());
            ffcc::presents::before_end_frame(row, "ph_live");
            aurora_end_frame();
            g_frame_begun = false;
            ffcc::presents::after_present();
            ffcc::shot::after_present();
            ffcc::p5::post_after_present();
        }
    }
    if (ffcc::photo::begin_session(row)) {
        ffcc::played::hold_begin("photo mode");
        for (;;) {
            ffcc::gbapads::before_pump(g_frames);   // with a controller connected a key waits there for its verdict
            pump();   // the session's keys, the screenshot key, closing the window (leave "exit")
            if (!ffcc::photo::tick()) break;
            if (!aurora_begin_frame()) {   // nothing to present to (a minimized window): try again
                SDL_Delay(10);
                continue;
            }
            ffcc::photo::draw();
            ffcc::photo::overlay();
            ffcc::presents::before_end_frame(row, ffcc::photo::kind());
            aurora_end_frame();
            ffcc::presents::after_present();
            ffcc::shot::after_present();
            ffcc::p5::post_after_present();
            ffcc::photo::presented();
        }
        ffcc::photo::end_session();
        ffcc::played::hold_end();
    }
    begin_game_frame("photo");   // the rest of the game's pass draws into it
}

// the game resumes after every retrace; it must find a frame open (status gx_no_frame
// no_frame_at_retrace: never, but in the controls)
void check_game_frame() {
    if (g_aurora_up && !g_leaving && !g_frame_begun) ffcc::status::count("gx_no_frame", "no_frame_at_retrace");
}

// Each virtual retrace (interrupt context): in live multiplayer the host's controllers give the GBAs
// their keys (runtime/gba_pads.h), the embedded GBAs run to the field's tick (
// port/sdk/gba.cpp; nothing without FFCC_GBA_PORTS), then the pacer waits for the field's wall time.
void on_retrace(uint32_t count) {
    ffcc::played::stepped();
    if (!ffcc::sim::on()) ffcc::gbapads::sample();   // with the sim step: sealed at the boundary (port/p6/sim.cpp)
    port_gba_field();
    if (ffcc::sim::quiet()) {   // replayed fields run back to back (no pacer, no E7 slots)
        // But never without a frame. With frame_rate on the live VI
        // wait ended the frame and left its next to the live retrace, which a replay skipped: the replayed field's GX
        // work then reached Aurora with no frame (a crash in get_render_target_layout / resolve_pass_into). The span's
        // slots a replay passes are dropped (fr::restored at the step back: the next span is held)
        static const bool s_plant = env("FFCC_FRAME_PLANT") && !std::strcmp(env("FFCC_FRAME_PLANT"), "replay_begin");
        g_in_vi_wait = false;
        if (!s_plant) begin_game_frame("replay");
        check_game_frame();
        return;
    }
    ffcc::pacer::align(count);
    if (ffcc::fr::on() && g_in_vi_wait) {   // the slots due by this field, then the next live frame
        fr_slots(count);   // each drawn, then presented at its time (the last at this field's deadline)
        ffcc::pacer::field(count);
        g_in_vi_wait = false;
        begin_game_frame("retrace");
        check_game_frame();
        return;
    }
    ffcc::fr::in_frame_retrace();   // frame_rate on, a boundary the game passed before its VI wait
    ffcc::pacer::field(count);
    begin_game_frame("retrace");   // only after a begin that failed (FFCC_FRAME_RETRY=0's control)
    check_game_frame();
}

// P3 comparison mode (FFCC_GBA_COMPARE=1): the disc's GBA client, read from the pinned disc,
// for port/sdk/gba.cpp to preload on every GBA port at power-on.
void gba_preload_client() {
    if (!port_gba_ports() || !port_gba_compare_mode()) return;
    DVDFileInfo fi{};
    if (!DVDOpen("dvd/gba/ffcc_cli.bin", &fi)) {
        ffcc::status::set("gba_preload_error", "DVDOpen(dvd/gba/ffcc_cli.bin) failed");
        return;
    }
    std::vector<uint8_t> buf((fi.length + 31u) & ~31u);
    const s32 n = DVDReadPrio(&fi, buf.data(), static_cast<s32>(buf.size()), 0, 2);
    DVDClose(&fi);
    if (n < static_cast<s32>(fi.length)) {
        ffcc::status::set("gba_preload_error", "DVDReadPrio(dvd/gba/ffcc_cli.bin) short");
        return;
    }
    port_gba_preload_client(buf.data(), fi.length);
    ffcc::status::set("gba_client_bytes", static_cast<long long>(fi.length));
}

// One empty Aurora frame (the runtime's finish uses it to let a readback complete).
const char* g_present_kind = "once";   // the present log's kind for present_once ("split" in a split)
void present_once() {
    if (ffcc::fr::on() && !ffcc::fr::resting() && !std::strcmp(g_present_kind, "split")) {   // a split frame stays silent
        if (g_frame_begun) {
            end_live_silent();
            ffcc::fr::live_frame_end(g_frames - 1, true);
        }
        begin_game_frame("split");   // the routine that split goes on drawing
        return;
    }
    if (g_frame_begun) {
        ffcc::panes::compose(g_frames);   // the panes stay up through a split frame
        ffcc::hud::radar::compose(g_frames);
        ffcc::hud::mp::compose(g_frames);
        ffcc::hud::menus::compose(g_frames);   // the menu view (menu_view)
        ffcc::hud::warmup::compose();   // the boot's pipeline hold (pipeline_warmup_hold)
        ffcc::hud::netwait::compose();  // the online session's wait for the others
        ffcc::ach::compose();           // the achievements' notices (nothing unless signed in and played)
        ffcc::optmenu::compose();
        ffcc::presents::before_end_frame(g_frames - 1, g_present_kind);
        aurora_end_frame();
        g_frame_begun = false;
        port_gx_det_frame(g_frames - 1);   // FFCC_GX_DET (nothing when unset)
    }
    // the game's split or wait goes on drawing (tried again until a frame begins); the run's end (leave's
    // readback frames) tries once, never waiting on a window that may be gone
    if (g_leaving) g_frame_begun = aurora_begin_frame();
    else begin_game_frame(g_present_kind);
    ffcc::hud::warmup::after_present();
    ffcc::presents::after_present();
    ffcc::shot::after_present();     // a pressed screenshot's readback, written as PNG
}

// the online session's wait for its peers (port/p6/net.h set_wait_hook), windowed runs only.
// The session's wait loop runs inside the game's first VI boundary, so nothing else pumps the window's
// events while it waits (or it reads "Not responding" the whole time). Here, at most
// every 15 ms: the waiting screen's numbers, the window's events (closing it ends the run as usual),
// one present, and the title "... - waiting for the other players (N s)". Status: net_wait_pumps,
// net_wait_presents, net_wait_max_gap_ms (the longest time between two pumps during the wait: the
// window's responsiveness; Windows calls a window hung after 5 s without one), net_wait_ms.
void net_wait(const char* what, unsigned waited_ms) {
    SDL_Window* win = aurora_get_window();
    if (!what) {   // the game starts
        ffcc::hud::netwait::end();
        if (win && g_nw.have_title) SDL_SetWindowTitle(win, g_nw.title.c_str());
        return;
    }
    const unsigned long long now = SDL_GetTicks();
    if (g_nw.last) g_nw.max_gap_ms = std::max<long long>(g_nw.max_gap_ms, (long long)(now - g_nw.last));
    g_nw.last = now;
    g_nw.ms = waited_ms;
    const char* seat = env("FFCC_NET_SEAT");
    const char* seats = env("FFCC_NET_SEATS");
    ffcc::hud::netwait::progress(what, waited_ms, seat ? std::atoi(seat) : 0, seats ? std::atoi(seats) : 0);
    if (win && (!g_nw.titled || now - g_nw.titled >= 1000)) {
        if (!g_nw.have_title) {
            const char* t = SDL_GetWindowTitle(win);
            g_nw.title = t ? t : "";
            g_nw.have_title = true;
        }
        g_nw.titled = now;
        const std::string tt = g_nw.title + " - waiting for " + what + " (" + std::to_string(waited_ms / 1000) + " s)";
        SDL_SetWindowTitle(win, tt.c_str());
    }
    pump();   // closing the window exits here (leave "exit")
    ++g_nw.pumps;
    present_once();
    ++g_nw.presents;
}

// the pipeline_warmup option (port/options.h; play's default on, off in every comparison
// run): Aurora pre-compiles, on its pipeline thread, every config user/pipeline_cache.db and the
// seed (FFCC_PIPELINE_SEED, play's starter) remember, and skips a draw whose pipeline is not ready
// (the pop-in). FIX3 measured a second start of play still skipping 361 draws in 15 frames (rows
// 2-114) while that queue drained. With the option on and a cache or seed loaded, the boot waits
// here, before the game's first instruction, presenting black frames and pumping the window's
// events (closing it exits as usual), until Aurora's queuedPipelines is 0; the window title shows
// what is left. Nothing of the game has run, its virtual clock does not move and the pacer anchors
// at the game's first field, so game state cannot see the hold. FFCC_PIPELINE_HOLD_MS caps it
// (default 180,000: a first start on a machine with no compiled-shader cache, FIX3's "new
// machine" case, drained at ~75 s). While it holds (port/hud/warmup.h) the window shows a
// centred panel "Preparing shaders (first start only)" with a bar and "N of M". Status:
// pipeline_hold ("off" | "none": nothing to warm | "held" | "capped" | "closed": the window was
// closed during it, the exit as usual: Dawn's compiled shaders are in user/dawn_cache.db as each
// compiles, the configs flushed), pipeline_hold_ms, pipeline_hold_configs (queued at the start of
// the hold), pipeline_hold_compiled, pipeline_hold_left, pipeline_hold_presents,
// pipeline_hold_max_gap_ms (the longest wait between two event pumps: the window's responsiveness),
// and a log line "[port] pipeline warm-up: <outcome> after S s: M queued, N compiled, ...".
// FFCC_PIPELINE_HOLD_MARK=N (checks only, tools/port/warmup_tests.py): status pipeline_hold_mark_ms,
// when N had compiled (-1: never).
void pipeline_warmup_hold() {
    AuroraPipelineStats s{};
    aurora_get_pipeline_stats(&s);
    const AuroraStats* a = aurora_get_stats();
    const uint32_t queued = a ? a->queuedPipelines : 0;
    ffcc::status::set("pipeline_hold_configs", static_cast<long long>(queued));
    if (!ffcc::options::on("pipeline_warmup")) {
        ffcc::status::set("pipeline_hold", "off");
        return;
    }
    if (!a || s.loadedConfigs == 0 || queued == 0) {
        ffcc::status::set("pipeline_hold", "none");
        ffcc::status::set("pipeline_hold_ms", 0LL);
        return;
    }
    const char* cap_env = env("FFCC_PIPELINE_HOLD_MS");
    const long long cap_ms = cap_env ? std::atoll(cap_env) : 180000LL;
    LARGE_INTEGER f, t0, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    SDL_Window* win = aurora_get_window();
    const char* old = win ? SDL_GetWindowTitle(win) : nullptr;
    const std::string title = old ? old : "";
    long long ms = 0, shown = -1000, last_pump = 0;
    bool capped = false;
    std::printf("[port] pipeline warm-up: %u pipelines to compile before the game starts\n", queued);
    std::fflush(stdout);
    g_hold = Hold{true, t0.QuadPart, f.QuadPart, 0, 0, 0, queued, queued};
    if (const char* m = env("FFCC_PIPELINE_HOLD_MARK")) g_hold.mark = std::atoll(m);
    ffcc::hud::warmup::begin(queued);
    while (a->queuedPipelines > 0) {
        QueryPerformanceCounter(&t);
        ms = (t.QuadPart - t0.QuadPart) * 1000 / f.QuadPart;
        if (ms >= cap_ms) {
            capped = true;
            break;
        }
        const uint32_t left = a->queuedPipelines;
        if (win && ms - shown >= 250) {
            shown = ms;
            const std::string tt = title + " - preparing shaders (" + std::to_string(left) + " left)";
            SDL_SetWindowTitle(win, tt.c_str());
        }
        g_hold.ms = ms;
        g_hold.left = left;
        if (g_hold.mark >= 0 && g_hold.mark_ms < 0 && static_cast<long long>(queued - std::min(left, queued)) >= g_hold.mark)
            g_hold.mark_ms = ms;
        g_hold.max_gap_ms = std::max(g_hold.max_gap_ms, ms - last_pump);
        last_pump = ms;
        ffcc::hud::warmup::progress(left, ms);
        pump();   // closing the window exits here (leave: status "closed")
        present_once();
        ++g_hold.presents;
        Sleep(15);
    }
    QueryPerformanceCounter(&t);
    g_hold.ms = (t.QuadPart - t0.QuadPart) * 1000 / f.QuadPart;
    g_hold.left = a->queuedPipelines;
    ffcc::hud::warmup::end();
    if (win) SDL_SetWindowTitle(win, title.c_str());
    hold_report(capped ? "capped" : "held");
}

std::string exe_dir() {
    char p[MAX_PATH * 2] = {};
    GetModuleFileNameA(nullptr, p, sizeof p);
    std::string s(p);
    return s.substr(0, s.find_last_of("\\/"));
}

// the texture_pack option (port/options.h), after aurora_initialize. "on" is the user dir's
// textures/GCCE01/ (play's folder; nothing is loaded when it does not exist), any other value
// a pack directory (the registry checked that it exists). Aurora loads Dolphin-format packs (its
// lib/gfx/texture_replacement.cpp: names, hashes, lookup order, DDS/PNG, mips). Blocking loads
// (Aurora patch 0021: each replacement decoded where it is first bound, so a picture at a fixed row
// never shows the original while a worker decodes): FFCC_TEXTURE_BLOCKING=0/1, default on headless
// (every run.py run; free play keeps the asynchronous loads: no hitches), as FIX2's draws_blocking.
void texture_pack_start(const std::string& user, bool headless) {
    const char* b = env("FFCC_TEXTURE_BLOCKING");
    const bool blocking = b ? std::strcmp(b, "0") != 0 : headless;
    aurora_set_texture_replacement_blocking(blocking);
    ffcc::status::set("texture_blocking", blocking ? 1LL : 0LL);
    if (!ffcc::options::on("texture_pack")) return;
    const std::string& v = ffcc::options::get("texture_pack");
    const std::string dir = v == "on" ? user + FFCC_SEP "textures" FFCC_SEP "GCCE01" : v;
    ffcc::status::set("texture_pack_dir", dir.c_str());
    const DWORD at = GetFileAttributesA(dir.c_str());
    if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) {
        ffcc::status::set("texture_pack_entries", 0LL);   // no folder: nothing loaded (and none created)
        return;
    }
    const auto group = aurora::texture::load_replacement_directory(dir);
    ffcc::status::set("texture_pack_entries", static_cast<long long>(group.registrations.size()));
    std::printf("[port] texture pack %s: %zu replacements\n", dir.c_str(), group.registrations.size());
    std::fflush(stdout);
}
// `--players N`: this PC's players (main); "" or why not
std::string local_players(int argc, char** argv) {
    const char* n = nullptr;
    bool online = false;
    for (int i = 1; i < argc; ++i) {
        online |= !std::strcmp(argv[i], "--netplay");
        if (std::strcmp(argv[i], "--players")) continue;
        if (i + 1 >= argc) return "--players needs a number: 1 to 8";
        n = argv[++i];
    }
    if (!n) return "";
    if (*n < '1' || *n > '8' || n[1]) return std::string("--players ") + n + ": want 1 to 8";
    if (online) return "--players is for players on this PC: an online game takes --seats";
    std::string ports;
    for (char p = '1'; *n > '1' && p <= *n; ++p) (ports += ports.empty() ? "" : ",") += p;
    const auto put = [](const char* name, const char* value) {
#ifdef _WIN32
        _putenv_s(name, value);
#else
        setenv(name, value, 1);
#endif
    };
    put("FFCC_GBA_PORTS", ports.c_str());
    if (*n > '4') put("FFCC_MAX_PLAYERS", "8");
    return "";
}

}  // namespace

// A frame boundary with no VI field: the game calls this (TARGET_PC) inside routines that stream
// more GX work between two retraces than one Aurora frame's fixed buffers hold (24 MiB of uniforms,
// 5 MiB of vertices): CChara::makeFurTex draws 8 x 32,768 primitives at load time. Only where the
// EFB was just copied with clear, so the next frame's first pass (cleared to the GX copy-clear
// colour and depth) starts from the same EFB. Counted per caller in "gx_frame_splits".
extern "C" void port_gx_split_frame(const char* who) {
    if (!g_aurora_up) return;
    // the split's wall time in status gx_frame_split_ms (the boot stall was these frames,
    // 1.1 s each before Aurora patch 0005 stopped reading the mapped uniform buffer back)
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    g_present_kind = "split";
    ffcc::photo::on_split();   // a frame split here is not whole (photo mode waits for the next)
    present_once();
    g_present_kind = "once";
    QueryPerformanceCounter(&t1);
    ffcc::status::count("gx_frame_split_ms", who ? who : "?", (t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart);
    ffcc::status::count("gx_frame_splits", who ? who : "?");
}

// The window was closed, and the game goes on until its save is written: nothing may hold it still (the options menu, photo mode)
extern "C" int port_closing(void) { return g_present_close_at != 0; }

extern "C" void port_seats_observe(void);   // port/p7/seats_link.cpp
extern "C" void port_npc_observe(void);     // port/p7/npc_game.cpp (FFCC_NPC_PROBE only)
extern "C" void port_mog_observe(void);     // port/p7/mog_game.cpp
extern "C" void port_fur_probe_poll(void);  // port/debug/fur_probe.cpp (FFCC_FUR_PROBE only)
extern "C" void port_dof_probe_poll(void);  // port/debug/dof_probe.cpp (FFCC_DOF_PROBE only)

// The game frames FFCC_ROWS still lets this run start (0: the next frame start ends it), -1 without FFCC_ROWS
// (port/p6/net.cpp's FFCC_NET_END_STALL plant)
extern "C" long long port_rows_left(void) { return g_rows_limit >= 0 ? g_rows_limit - g_frames : -1; }

// Called by CGraphic::Flip where it does not wait for the screen: the game frame took two fields or more (a map loading, a
// wait for the GBAs), and the console shows what it drew at once. The port ended its frame at the VI wait alone, so the next
// game frame was recorded on top of this one: twice the geometry, past Aurora's vertex buffer in a full scene (an abort on
// leaving River Belle Path, 2026-12-27). This frame ends unseen, as before (the next one was drawn over it), and the
// next starts afresh.
extern "C" void port_late_flip(void) {
    if (!g_aurora_up) return;
    ffcc::sim::note_vi_wait(false);
    if (presents_quietly() && ffcc::sim::quiet()) {
        replayed_boundary();
        ffcc::sim::keep_drawn();   // the field draws on: the next boundary, in whatever field, ends that too
        return;
    }
    if (!g_frame_begun) return;
    ffcc::sim::take_drawn();
    ffcc::fr::replayed_frame_end();   // with frame_rate on: not in the next frame's recording
    end_live_silent();
    begin_game_frame("late_flip");
    ffcc::status::count("aurora_frames", "late_flip");
}

// Called by CPad::Frame (game/src/pad.cpp, TARGET_PC) at the start of every game frame: row
// g_frames of the v1 trace (row 0 = the first call, as Dolphin counts them), the load replay's
// releases due in this frame, the virtual clock (port/runtime).
extern "C" void port_frame_hook(void) {
    if (g_rows_limit >= 0 && g_frames >= g_rows_limit) leave("rows", 0);
    ffcc::debug::heartbeat();   // FFCC_WATCHDOG
    const long long row = g_frames++;
    if (g_aurora_up) pipeline_row(row);
    ffcc::pacer::logic_frame(row);
    ffcc::fr::logic_frame(row, port_vi_fields());   // the span this frame's picture starts
    ffcc::debug::sampler_row(row);
    if (!ffcc::runtime::frame(row)) leave("trace", 0);
    ffcc::ach::frame(row);   // the achievements' conditions on the state the row shows (nothing when off)
    ffcc::ffwd::logic_frame(row);   // the frames run while held (and FFCC_FF_PLANT's control)
    port_seats_observe();   // players 1-8's seats (max_players 8 only; port/p7/seats_link.cpp)
    port_npc_observe();     // the talk observer (reads only; nothing unless FFCC_NPC_PROBE)
    port_mog_frame_end();   // Mog in multiplayer, a tap the last frame left (port/p7/mog.h)
    port_mog_observe();     // Mog in multiplayer's observer (mog_multiplayer only)
    port_fur_probe_poll();  // Mog's fur texture read back (FFCC_FUR_PROBE only)
    port_dof_probe_poll();  // the depth of field's copies read back (FFCC_DOF_PROBE only)
}

int main(int argc, char** argv) {
    // FFCC_RUN_JOURNAL only: this run's switches, first (a run that fails at its flags counts too)
    journal_run(argc, argv);
    // port/test_window.h: a check's window (FFCC_TEST_WINDOW) never takes focus or covers the
    // user's screen; before any window, the launcher's too
    ffcc::testwin::install();
    // `--launcher` (the launcher's window), `--joincode-selftest`, `--router-check [PORT]`
    // (port/online/launcher_ui.h): nothing of the game runs
    if (const int r = launcher_entry(argc, argv); r >= 0) {
        std::fflush(nullptr);
        std::_Exit(r);
    }
    // `--ra-hash DISC`: the disc's RetroAchievements hash (rc_hash's GameCube hash), nothing else run
    if (const int r = ffcc::ach::hash_entry(argc, argv); r >= 0) {
        std::fflush(nullptr);
        std::_Exit(r);
    }
    // `ffcc.exe --options`: the options registry as JSON (port/options.h), nothing else run
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--options")) {
            ffcc::options::print_registry();
            std::_Exit(0);
        }
        // the rotations (port/p5/frame_rate.cpp, a quick spin): planted matrices
        if (!std::strcmp(argv[i], "--fr-rot-selftest")) {
            const int r = ffcc::fr::rot_selftest();
            std::fflush(nullptr);
            std::_Exit(r);
        }
        // the rate rule: auto capped at 120, display uncapped, 60 and 120 on any display
        if (!std::strcmp(argv[i], "--fr-rate-selftest")) {
            const int r = ffcc::fr::rate_selftest();
            std::fflush(nullptr);
            std::_Exit(r);
        }
        // port/p6/saves.h: the online saves' unit tests on a card, nothing of the game run
        if (!std::strcmp(argv[i], "--saves-selftest") && i + 1 < argc) {
            const int r = ffcc::saves::selftest(argv[i + 1], i + 2 < argc ? argv[i + 2] : nullptr);
            std::fflush(nullptr);
            std::_Exit(r);
        }
    }
    if (const char* at = env("FFCC_EXIT_AT"); at && !std::strcmp(at, "arena")) leave("arena", 0);
    ffcc::debug::install();
    ffcc::debug::sampler_start();   // FFCC_SAMPLE (a profiling aid; off by default)
    ffcc::debug::set_crash_hook(on_crash);
    port_sdk_set_exit_hook(on_fatal);
    port_sdk_set_reset_hook(on_reset);
    ffcc::status::set("refused_disc", 0LL);
    std::string user = env("FFCC_USER_DIR") ? env("FFCC_USER_DIR") : exe_dir() + FFCC_SEP "user";
    CreateDirectoryA(user.c_str(), nullptr);
    // `--option NAME=VALUE` (the launcher's plan, or typed) sets the option's env var, and
    // `--mods DIR` FFCC_MODS (port/p7/mods.h), before the online flags: 5-8 seats still force max_players=8
    if (const std::string bad = ffcc::options::apply_args(argc, argv); !bad.empty()) {
        std::fprintf(stderr, "[port] %s\n", bad.c_str());
        ffcc::status::set("option_error", bad.c_str());
        leave("option_error", 6);
    }
    for (int i = 1; i + 1 < argc; ++i)
        if (!std::strcmp(argv[i], "--mods")) {
#ifdef _WIN32
            _putenv_s("FFCC_MODS", argv[i + 1]);
#else
            setenv("FFCC_MODS", argv[i + 1], 1);
#endif
        }
    // `--players N` (the launcher's Play page, or typed): N players on this PC, a GBA each on ports 1..N, as
    // tools/port/play.py's --players does; 1 is single player. Before the options: 5-8 set max_players=8
    if (const std::string bad = local_players(argc, argv); !bad.empty()) {
        std::fprintf(stderr, "[port] %s\n", bad.c_str());
        ffcc::status::set("option_error", bad.c_str());
        leave("option_error", 6);
    }
    // the online flags (--netplay ...; port/p6/netcli.h) become net.cpp's FFCC_NET_* before anything reads
    // them; before the options too, since 5-8 seats set max_players=8 (FFCC_MAX_PLAYERS)
    if (const std::string bad = ffcc::netcli::apply(argc, argv, user, exe_dir()); !bad.empty()) {
        std::fprintf(stderr, "[netplay] %s\n", bad.c_str());
        ffcc::status::set("net_error", bad.c_str());
        leave("net_flags", 8);
    }
    if (env("FFCC_NET")) ffcc::droid::online();
    // the options (port/options.h): every option off unless its env var names a value; each
    // reported in status "options" as the run has it; a bad value ends the run before the game
    if (const std::string bad = ffcc::options::init(); !bad.empty()) {
        std::fprintf(stderr, "[port] %s\n", bad.c_str());
        ffcc::status::set("option_error", bad.c_str());
        leave("option_error", 6);
    }
    ffcc::players::init();   // max_players (4 unless the option says 8)
    ffcc::mog::init();       // mog_multiplayer (off unless named)
    if (const char* r = env("FFCC_ROWS")) g_rows_limit = std::atoll(r);

    {   // a visit's return left pending by a crash goes home now (its own confirmed saves only);
        // `--saves-recover` does only this; `--visit-home` also brings a long visit home
        // without a session (its last confirmed gains)
        for (int i = 1; i < argc; ++i)
            if (!std::strcmp(argv[i], "--visit-home")) {
#ifdef _WIN32
                _putenv_s("FFCC_NET_VISIT_HOME", "1");
#else
                setenv("FFCC_NET_VISIT_HOME", "1", 1);
#endif
            }
        const std::string online = env("FFCC_NET_ONLINE_DIR") ? env("FFCC_NET_ONLINE_DIR") : user + FFCC_SEP "online";
        const std::string r = ffcc::saves::recover(online);
        if (!r.empty()) {
            std::fprintf(stderr, "[netplay] %s\n", r.c_str());
            ffcc::status::set("net_visit_recovered", r.c_str());
        }
        for (int i = 1; i < argc; ++i)
            if (!std::strcmp(argv[i], "--saves-recover")) {
                std::fflush(nullptr);
                std::_Exit(0);
            }
    }
    const char* disc = env("FFCC_DISC") ? env("FFCC_DISC") : env("FFCC_ISO");
    const std::string why = disc ? check_disc(disc, user) : std::string("no disc: set FFCC_DISC or FFCC_ISO");
    if (!why.empty()) {
        std::fprintf(stderr, "[port] refusing the disc %s: %s\n", disc ? disc : "(none)", why.c_str());
        ffcc::status::set("refused_disc", 1LL);
        ffcc::status::set("disc_why", why.c_str());
        leave("refused_disc", 3);
    }
    std::printf("[port] disc %s: the pinned USA disc\n", disc);
    ffcc::gbapads::pre_aurora();     // FFCC_TEST_PADS only: SDL's joystick subsystem for the virtual pads

    AuroraConfig config{};
    config.appName = "ffcc";
    config.userPath = user.c_str();
    config.cachePath = user.c_str();
    config.desiredBackend = backend_of(env("FFCC_BACKEND"));
#ifdef __linux__
    // Linux: a CPU Vulkan adapter (Mesa's llvmpipe: all WSL offers) is taken when nothing
    // else is; FFCC_ALLOW_CPU_ADAPTER=0 refuses it as Windows does
    config.allowCpuAdapter = !(env("FFCC_ALLOW_CPU_ADAPTER") && !std::strcmp(env("FFCC_ALLOW_CPU_ADAPTER"), "0"));
#else
    // Windows refuses a CPU adapter unless FFCC_ALLOW_CPU_ADAPTER=1 (the Windows package under Wine
    // in a VM or WSL, where the only Vulkan device is Mesa's llvmpipe: tests only)
    config.allowCpuAdapter = env("FFCC_ALLOW_CPU_ADAPTER") && !std::strcmp(env("FFCC_ALLOW_CPU_ADAPTER"), "1");
#endif
    config.logCallback = &aurora_log;
    config.logLevel = env("FFCC_AURORA_LOG") ? LOG_DEBUG : LOG_INFO;
    config.mem1Size = kMem1Size;
    config.mem1Base = g_mem1;
    config.mem2Size = ARAM_DEFAULT_SIZE;
    // Aurora's GX command processor runs on the game's thread (GX_PROCESSING_INLINE), each command
    // processed when the game issues it. The stream carries addresses for indexed
    // arrays, indexed matrix loads, textures and palettes, and the processor reads the bytes behind them
    // when it processes the command: on Aurora's FIFO thread (upstream's default) that was however far
    // the thread had fallen behind, so a run under load drew data the game had written after the draw
    // (shadow_tests' canopy, two variants from byte-equal streams; tools/port/det_tests.py). Inline, a
    // GX fault is also reported in the game function that drew. FFCC_GX_PROCESSING=thread: the FIFO
    // thread again (the determinism check's control); =inline as before. Status gx_processing.
    {
        const char* gp = env("FFCC_GX_PROCESSING");
        const bool thread = gp && !std::strcmp(gp, "thread");
        config.gxProcessingMode = thread ? GX_PROCESSING_THREAD : GX_PROCESSING_INLINE;
        ffcc::status::set("gx_processing", thread ? "thread" : "inline");
    }
    const char* headless = env("FFCC_HEADLESS");
    const bool in_window = !(headless && !std::strcmp(headless, "1"));
    config.surface.type = in_window ? AURORA_SURFACE_SDL_MANAGED : AURORA_SURFACE_HEADLESS;
    config.surface.width = 640;
    config.surface.height = 448;
    // FFCC_WINDOW=WxH (a measurement aid): the window's size; Aurora's EFB follows the
    // window's pixel size, so this is also the internal resolution. FFCC_VSYNC=1: present on vsync.
    // Unset, in a window: the primary display's work area (port/window_size.h), as play.py picks.
    config.windowPosX = config.windowPosY = -1;
    ffcc::winkeep::Kept kept;   // p5/window_keep.h: the window as the player left it
    if (const char* w = env("FFCC_WINDOW")) {
        unsigned ww = 0, wh = 0;
        if (std::sscanf(w, "%ux%u", &ww, &wh) == 2 && ww && wh) {
            config.windowWidth = config.surface.width = ww;
            config.windowHeight = config.surface.height = wh;
        }
    } else if (ffcc::winsize::Window d; in_window && ffcc::winsize::default_window(d)) {
        if (!ffcc::testwin::on() || env("FFCC_WINDOW_KEEP")) kept = ffcc::winkeep::load(user.c_str(), d.w, d.h);
        if (kept.placed) d = {kept.w, kept.h, kept.x, kept.y};
        config.windowWidth = config.surface.width = static_cast<uint32_t>(d.w);
        config.windowHeight = config.surface.height = static_cast<uint32_t>(d.h);
        if (d.x >= 0 && d.y >= 0) {
            config.windowPosX = d.x;
            config.windowPosY = d.y;
        }
        std::printf("[port] window %dx%d: %s\n", d.w, d.h, kept.placed ? "as it was left" : "the display's work area");
    }
    // FFCC_WINDOW_POS=X,Y (tools/port/play.py's default window): the client area's top-left in
    // desktop pixels; else as above, or SDL places it
    if (const char* p = env("FFCC_WINDOW_POS")) {
        int x = -1, y = -1;
        if (std::sscanf(p, "%d,%d", &x, &y) == 2 && x >= 0 && y >= 0) {
            config.windowPosX = x;
            config.windowPosY = y;
        }
    }
    // FFCC_TEST_WINDOW=offscreen (port/test_window.h): outside every monitor instead
    if (int x = 0, y = 0; ffcc::testwin::offscreen_pos(int(config.surface.width), int(config.surface.height), x, y)) {
        config.windowPosX = x;
        config.windowPosY = y;
    }
    if (const char* v = env("FFCC_VSYNC"); v && !std::strcmp(v, "1")) config.vsync = true;
    // FFCC_FULLSCREEN=1 (tools/port/play.py --fullscreen): Aurora's startFullscreen (SDL's desktop
    // fullscreen, so the EFB follows the display's size); ignored headless
    if (const char* fs = env("FFCC_FULLSCREEN"); fs ? !std::strcmp(fs, "1") : kept.fullscreen) config.startFullscreen = true;
    if (const char* ft = env("FFCC_FRAME_TIMES")) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_qpc_us = 1e6 / static_cast<double>(f.QuadPart);
        g_frame_times = std::fopen(ft, "w");
    }
    // the texture_dump option (port/options.h; FFCC_TEXTURE_DUMP=on) is Aurora's
    // allowTextureDumps: every texture without a replacement written once as an RGBA8 DDS named by
    // Dolphin's convention (never with `_m`) to <user>/texture_dumps/. texture_pack: after
    // aurora_initialize (texture_pack_start).
    if (ffcc::options::on("texture_dump")) {
        config.allowTextureDumps = true;
        ffcc::status::set("texture_dump", 1LL);
    }
    ffcc::panes::configure(config);   // on with a GBA port (FFCC_GBA_PANES), ImGui headless too
    ffcc::hud::radar::configure(config);   // the TV radar (tv_radar), ImGui headless too
    ffcc::hud::mp::configure(config);      // the multiplayer HUD (hud), ImGui headless too
    ffcc::hud::menus::configure(config);   // the menu view (menu_view), ImGui headless too
    ffcc::plugins::configure(config);      // with mods on, ImGui headless too (plugins' overlays)
    ffcc::hud::warmup::configure(config);  // the warm-up hold's panel's font (windowed, pipeline_warmup on)
    ffcc::optmenu::configure(config);      // the options during the game (options_menu)
    ffcc::cmdreq::init();             // direct command buttons (direct_commands)
    // the planted control (Aurora patch 0015), before Aurora builds any shader: a TEV register
    // first written by a colour op is not loaded from GXSetTevColor again, as upstream did (its
    // alpha reads 0: the full-screen shadow's strength, every ground shadow gone)
    if (const char* p = env("FFCC_PLANT"); p && !std::strcmp(p, "tev_noload")) {
        aurora_set_tev_color_write_noload(true);
        ffcc::status::set("plant_tev_noload", 1LL);
    }
    // the planted controls of the GX fidelity fixes (Aurora patches 0016-0018, aurora/gx_plant.h),
    // set before Aurora builds any shader: FFCC_PLANT=spot_clamp (patch 0016: the spot light's
    // attenuation clamped after the division again), FFCC_PLANT=pixel_center_half (patch 0017:
    // pixel centres at 1/2 instead of the console's 7/12), FFCC_PLANT=ind_needs_texmap (patch 0018:
    // a TEV stage with a disabled texture map gets no indirect coordinate again)
    if (const char* p = env("FFCC_PLANT")) {
        unsigned flags = 0;
        if (!std::strcmp(p, "spot_clamp")) flags = AURORA_GX_PLANT_SPOT_CLAMP;
        if (!std::strcmp(p, "pixel_center_half")) flags = AURORA_GX_PLANT_PIXEL_CENTER_HALF;
        if (!std::strcmp(p, "ind_needs_texmap")) flags = AURORA_GX_PLANT_IND_NEEDS_TEXMAP;
        // Aurora patch 0063: GXInvalidateTexAll a no-op and TLUT loads keyed by
        // object again, upstream's: a texture or palette the CPU rewrote in place stays as first uploaded
        if (!std::strcmp(p, "tex_stale")) flags = AURORA_GX_PLANT_TEX_STALE;
        // Aurora patch 0073: GX_SP_SHARP's angle term undivided again: Mushroom Forest burnt out to white
        if (!std::strcmp(p, "spot_sharp")) flags = AURORA_GX_PLANT_SPOT_SHARP;
        if (flags) {
            aurora_set_gx_plant(flags);
            ffcc::status::set("gx_plant", static_cast<long long>(flags));
        }
    }
    // FFCC_PIPELINE_SEED=DIR: Aurora's resourcesPath, where it looks for the pipeline-config
    // seed initial_pipeline_cache.db (merged into user/pipeline_cache.db at every start, then
    // pre-compiled in the background in first-use order); else the exe's dir, as before
    if (const char* sd = env("FFCC_PIPELINE_SEED")) config.resourcesPath = sd;
    // the msaa option (port/options.h): Aurora's multisampled EFB (WebGPU allows 1 or 4
    // samples); resolved before every EFB copy and readback. Status "msaa": samples.
    config.msaa = ffcc::options::get("msaa") == "4x" ? 4 : 1;
    ffcc::status::set("msaa", static_cast<long long>(config.msaa));
    // the lighting option (port/p5/lighting.h, Aurora patch 0050): per-vertex (the console's)
    // or per-pixel GX lighting, handed to Aurora before it builds any shader. Status "lighting".
    ffcc::p5::lighting_configure();
    aurora_initialize(argc, argv, &config);
    aurora_set_os_time_callback(&virtual_time, nullptr);
    if (!(headless && !std::strcmp(headless, "1"))) ffcc::testwin::report(aurora_get_window());   // the status keys
    texture_pack_start(user, headless && !std::strcmp(headless, "1"));   // (port/options.h)
    apply_sampling();
    apply_aspect();
    apply_resolution();
    // the post-processing pass (port/p5/post.h, Aurora patch 0045): fxaa, sharpen,
    // color_space, gamma, crt, at the present's resample, before the port's ImGui overlays
    ffcc::p5::post_configure();
    // lens-flare occlusion (port/p5/flare.h, Aurora patch 0046): lens_flare
    ffcc::p5::flare_configure();
    // the shadow_resolution option (port/p5/shadow.h, Aurora patch 0062): the game's
    // GXCreateFrameBuffer passes (the full-screen shadow map's 480x480) rendered at N times their size
    ffcc::p5::shadow_configure();
    // The present hold (Aurora patch 0013): the game waits two retraces per picture and each wait
    // ends an Aurora frame, so without it every second present showed the EFB the frame start
    // cleared (the window's flicker). FFCC_PRESENT_HOLD=0 turns it off (present_tests' control).
    {
        const char* hold = env("FFCC_PRESENT_HOLD");
        const bool on = !hold || std::strcmp(hold, "0") != 0;
        aurora_set_present_hold(on);
        ffcc::status::set("present_hold", on ? 1LL : 0LL);
    }
    // the planted control (Aurora patch 0014): GXSetChanAmbColor/MatColor(GX_COLOR0 or GX_ALPHA0)
    // write the whole register again, as upstream did (the characters' ambient light zeroed)
    if (const char* p = env("FFCC_PLANT"); p && !std::strcmp(p, "chan_whole")) {
        aurora_set_chan_color_whole(true);
        ffcc::status::set("plant_chan_whole", 1LL);
    }
    if (!aurora_dvd_open(disc)) {
        std::fprintf(stderr, "[port] aurora_dvd_open(%s) failed\n", disc);
        leave("crash", 5);
    }
    // port/p7/mods.h: loose-file overrides, only with FFCC_MODS set. A comparison run (a
    // trace or load reference) refuses mods with files unless FFCC_MODS_COMPARE=1 (Q-b: the overlay's
    // own checks, tools/p7/mods_tests.py); an empty mods folder changes nothing and is allowed.
    if (const std::string why = ffcc::mods::init(); !why.empty()) {
        ffcc::status::set("mods_error", why.c_str());
        leave("mods_error", 7);
    }
    if ((ffcc::mods::files() || ffcc::mods::plugins()) && (env("FFCC_TRACE_REF") || env("FFCC_LOAD_REPLAY")) &&
        !env("FFCC_MODS_COMPARE")) {   // plugins as files (port/p7/plugins.h)
        ffcc::status::set("mods_error", ffcc::mods::plugins() ? "plugins in a comparison run" : "mods in a comparison run");
        leave("mods_error", 7);
    }
    port_sdk_init();                 // this thread is the game's main thread
    port_aurora_bridge_install();    // DVD completions + VIInit into the SDK layer (W6: Aurora patches 0003/0004)
    gba_preload_client();            // P3 comparison mode only
    ffcc::hud::menus::load_art();    // the single-player menu's art from the disc (native only)
    // the real-time pacer: on in free play only (a window, no pad/load replay, no trace
    // comparison); FFCC_PACER=0/1 overrides. It only waits, at each virtual retrace.
    ffcc::pacer::init(!(headless && !std::strcmp(headless, "1")) && !env("FFCC_PAD_REPLAY") && !env("FFCC_LOAD_REPLAY") &&
                      !env("FFCC_TRACE_REF"));
    // the frame_rate option (`auto`: the display's refresh capped at 120, `display` uncapped;
    // headless both stay off unless FFCC_FR_DISPLAY_HZ names a rate)
    {
        const bool hl = headless && !std::strcmp(headless, "1");
        float hz = 0.0f;
        if (!hl) {
            if (SDL_Window* w = aurora_get_window()) {
                if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(w))) hz = m->refresh_rate;
            }
        }
        ffcc::fr::init(hl, hz);
        ffcc::ffwd::init(hl, hz);   // the fast-forward key (fast_forward, _pad, _speed); presents <= hz
        ffcc::droid::start(aurora_get_window(), hz);
    }
    port_vi_set_hooks(&on_vi_wait, &on_retrace);
    ffcc::debug::register_dump("mem1", g_mem1, kMem1Size);
    ffcc::runtime::init(user);       // card, pad/load replay, RTC, capture (port/runtime/runtime.h)
    ffcc::gbapads::init(headless && !std::strcmp(headless, "1"));   // host controllers -> the GBAs' keys; the keyboard
    ffcc::optmenu::init(user, disc, &apply_option);
    ffcc::hud::buttons::init();      // the button pictures in the texts: which device each player uses
    ffcc::presents::init();          // FFCC_PRESENT_LOG (port/present_log.h)
    ffcc::shot::init(user);          // the screenshot key (screenshot_key; PNG to <user>/screenshots/)
    ffcc::winkeep::start(aurora_get_window(), kept);
    ffcc::fullscreen::init(headless && !std::strcmp(headless, "1"));   // F11, after the screenshot key's own choice
    ffcc::photo::init(headless && !std::strcmp(headless, "1"));   // photo mode (photo_mode's key)
    ffcc::photo::set_session_hook(&photo_session);
    port_gx_det_init(!ffcc::fr::on());   // FFCC_GX_DET, the stream's per-frame hash (port/debug/gx_det.cpp)
    ffcc::rb::init();                // the census / probe (port/p6/rb.h; nothing unless FFCC_RB_* is set)
    ffcc::state::init();             // the section table + snapshot ring (the probe, FFCC_RB_SNAP/SELFTEST)
    ffcc::sim::init();               // the game as a coroutine of the sim step (FFCC_SIM_STEP; the probe)
    ffcc::net::init();               // a netplay session as the sim step's driver (port/p6/net.h; FFCC_NET only)
    // the session's wait for the others pumps the window and shows the waiting screen;
    // FFCC_NET_WAIT_PUMP=0 is the control (the window then hangs while it waits: "Not responding")
    if (ffcc::net::active() && !(headless && !std::strcmp(headless, "1")) &&
        !(env("FFCC_NET_WAIT_PUMP") && !std::strcmp(env("FFCC_NET_WAIT_PUMP"), "0")))
        ffcc::net::set_wait_hook(&net_wait);
    // a spectator's session ends cleanly when the players leave (exit 0, exit_reason session_over)
    ffcc::net::set_end_hook([](const char* reason) { leave(reason, 0); });
    // RetroAchievements (casual mode) only for a player who signed in on the launcher, only played
    // (the pacer's free play, no check's cloaked window, no row bound: a harness, TAS, corpus run or play.py --smoke
    // has the test server only); online each seat its own, on confirmed ticks only, never a spectator;
    // port/achievements/ach_port.h
    std::string not_played = headless && !std::strcmp(headless, "1") ? " FFCC_HEADLESS" : "";
    for (const char* k : {"FFCC_PAD_REPLAY", "FFCC_LOAD_REPLAY", "FFCC_TRACE_REF", "FFCC_TEST_WINDOW", "FFCC_ROWS"})
        if (env(k)) not_played += std::string(" ") + k;
    const bool played = not_played.empty();
    ffcc::status::set("played", played ? "yes" : ("no:" + not_played).c_str());
    ffcc::ach::start(played, ffcc::net::active(), ffcc::net::spectator(), disc);
    ffcc::listing::start(user);
    ffcc::played::start(played);     // the log's facts about the machine and the run (port/debug/played_log.h)
    ffcc::playrec::start(start_card(user));   // a playtest build's recording of the inputs (port/debug/play_record.h)
    g_aurora_up = true;
    pump();
    begin_game_frame("boot");
    ffcc::sim::set_step_back_hook(&ffcc::fr::restored);   // a restore holds frame_rate's next span
    ffcc::runtime::draws_blocking_early();   // headless draws block from the game's first draw
    pipeline_warmup_hold();          // pipeline_warmup on (play): the warm-up drains first

    OSInit();
    g_argc = argc;
    g_argv = argv;
    ffcc_game_main(argc, argv);
    leave("exit", 0);
}
