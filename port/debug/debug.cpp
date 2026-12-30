// port/debug: crash report and null-read log-and-continue (see debug.h).
//
// Design (measured basis: the K4 prototype):
// - All symbol work (dbghelp: StackWalk64, SymFromAddr, SymGetLineFromAddr64) runs on one
//   reporter thread made at install(), on its own stack. A faulting thread only copies its
//   CONTEXT and EXCEPTION_RECORD into a static request and waits. That makes the report work
//   after a stack overflow (a few KiB left) and on a fiber's small stack, and serializes dbghelp
//   (it is not thread-safe).
// - Crash: SetUnhandledExceptionFilter (+ SIGABRT). The report goes to stderr (WriteFile, no CRT
//   stream lock) and to FFCC_CRASH_JSON. A frame's "function"/"file"/"line" come only from a
//   PDB: without one they are null (the control), and the module + offset remain.
// - Null reads (FFCC_NULL_READS=log, the default): a first vectored handler takes access
//   violations that READ [0, kNullLimit). It finds the instruction's address register
//   (x64mem.h), adds the base of a read-only zero region to it, sets the trap flag and lets the
//   instruction run once: it reads 0 with its own semantics. The single-step trap puts the
//   register back (unless the instruction overwrote it). A write during that step (read-modify-
//   write) or any write to the null page crashes, as do forms without an address register.
//   Each site (faulting pc) is logged once to stderr with its function and two callers, counted,
//   and listed in FFCC_NULL_JSON at exit.
#include "debug.h"

#include <windows.h>
#include <dbghelp.h>
#include <psapi.h>   // QueryWorkingSetEx (kernel32's K32 export, PSAPI_VERSION 2)

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "textbuf.h"
#include "x64mem.h"

namespace ffcc::debug {

int* volatile g_plant_null_ptr = nullptr;
volatile int g_plant_sink = 0;

namespace {
void (*g_crash_hook)() = nullptr;
void start_watchdog();   // FFCC_WATCHDOG (below), from install()

// ------------------------------------------------------------------------------------------------
// environment
// ------------------------------------------------------------------------------------------------
const char* env(const char* name) {
    static char store[8][1024];
    static int next = 0;
    char* b = store[next++ & 7];
    const DWORD k = GetEnvironmentVariableA(name, b, 1024);
    return (k > 0 && k < 1024) ? b : nullptr;
}

NullMode g_mode = NullMode::Log;
bool g_plant_null = false;
char g_crash_json[1024];
char g_null_json[1024];
bool g_installed = false;
DWORD g_main_tid = 0;   // the thread install() ran on: the game's (its fibers run there)

// ------------------------------------------------------------------------------------------------
// output without CRT stream locks
// ------------------------------------------------------------------------------------------------
void err_write(const char* s, size_t n) {
    DWORD w = 0;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), s, DWORD(n), &w, nullptr);
}

bool file_write(const char* path, const char* s, size_t n) {
    HANDLE h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    const BOOL ok = WriteFile(h, s, DWORD(n), &w, nullptr);
    CloseHandle(h);
    return ok && w == n;
}

// ------------------------------------------------------------------------------------------------
// symbols (reporter thread only)
// ------------------------------------------------------------------------------------------------
struct Frame {
    uint64_t addr;
    bool named;  // function/file/line from a PDB
    char function[256];
    char file[260];
    unsigned line;
    char module[64];
    uint64_t module_offset;
    char exported[128];  // export-table name (system DLLs without symbols), never a PDB name
};

bool g_sym_ready = false;

void sym_init() {
    if (g_sym_ready) return;
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS |
                  SYMOPT_NO_PROMPTS | SYMOPT_IGNORE_NT_SYMPATH);
    // Search the exe's own directory only (plus the PDB path recorded in the image): never a
    // symbol server, so a report never waits on the network.
    char dir[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, dir, MAX_PATH);
    if (char* slash = std::strrchr(dir, '\\')) *slash = 0;
    SymInitialize(proc, dir, TRUE);
    g_sym_ready = true;
}

void symbolize(uint64_t addr, bool is_return, Frame* f) {
    std::memset(f, 0, sizeof(*f));
    f->addr = addr;
    HANDLE proc = GetCurrentProcess();
    // A return address points after the call; look up the call itself for the right line.
    const uint64_t look = is_return ? addr - 1 : addr;
    alignas(SYMBOL_INFO) char symbuf[sizeof(SYMBOL_INFO) + 256];
    auto* sym = reinterpret_cast<SYMBOL_INFO*>(symbuf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    DWORD64 disp = 0;
    const bool have_sym = SymFromAddr(proc, look, &disp, sym) != FALSE;
    IMAGEHLP_MODULE64 mi{};
    mi.SizeOfStruct = sizeof(mi);
    const bool have_mod = SymGetModuleInfo64(proc, look, &mi) != FALSE;
    if (have_mod) {
        std::snprintf(f->module, sizeof(f->module), "%s", mi.ModuleName);
        f->module_offset = addr - mi.BaseOfImage;
    }
    const bool pdb = have_mod && (mi.SymType == SymPdb || mi.SymType == SymDia);
    if (have_sym && pdb) {
        f->named = true;
        std::snprintf(f->function, sizeof(f->function), "%s", sym->Name);
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD ldisp = 0;
        if (SymGetLineFromAddr64(proc, look, &ldisp, &line)) {
            std::snprintf(f->file, sizeof(f->file), "%s", line.FileName);
            f->line = line.LineNumber;
        }
    } else if (have_sym) {
        std::snprintf(f->exported, sizeof(f->exported), "%s", sym->Name);
    }
}

int walk(const CONTEXT& start, HANDLE thread, Frame* frames, int max, bool* truncated) {
    sym_init();
    HANDLE proc = GetCurrentProcess();
    CONTEXT ctx = start;
    STACKFRAME64 sf{};
    sf.AddrPC.Offset = ctx.Rip;
    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Rbp;
    sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Rsp;
    sf.AddrStack.Mode = AddrModeFlat;
    int n = 0;
    *truncated = false;
    for (int guard = 0; guard < 100000; ++guard) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, thread, &sf, &ctx, nullptr, SymFunctionTableAccess64,
                         SymGetModuleBase64, nullptr) ||
            sf.AddrPC.Offset == 0)
            break;
        if (n == max) {
            *truncated = true;
            break;
        }
        symbolize(sf.AddrPC.Offset, n > 0, &frames[n]);
        ++n;
    }
    return n;
}

void frame_text(TextBuf& t, const Frame& f, int i) {
    if (f.named) {
        t.printf("  #%d %016llx %s", i, (unsigned long long)f.addr, f.function);
        if (f.file[0]) t.printf("  %s:%u", f.file, f.line);
    } else {
        t.printf("  #%d %016llx ?  %s+0x%llx%s%s", i, (unsigned long long)f.addr, f.module[0] ? f.module : "?",
                 (unsigned long long)f.module_offset, f.exported[0] ? "  export " : "", f.exported);
    }
    t.raw("\n");
}

void frame_json(TextBuf& t, const Frame& f) {
    t.raw("{\"function\": ");
    t.str(f.named ? f.function : nullptr);
    t.raw(", \"file\": ");
    t.str(f.named && f.file[0] ? f.file : nullptr);
    t.raw(", \"line\": ");
    if (f.named && f.line) t.printf("%u", f.line); else t.raw("null");
    t.printf(", \"addr\": \"0x%llx\", \"module\": ", (unsigned long long)f.addr);
    t.str(f.module, true);
    t.printf(", \"offset\": \"0x%llx\"", (unsigned long long)f.module_offset);
    if (f.exported[0]) {
        t.raw(", \"export\": ");
        t.str(f.exported);
    }
    t.raw("}");
}

// ------------------------------------------------------------------------------------------------
// null-read sites
// ------------------------------------------------------------------------------------------------
constexpr int kMaxSites = 512;
constexpr int kSiteFrames = 4;

struct Site {
    uint64_t pc;
    uint64_t first_addr;
    long long count;
    bool decoded;
    bool approx;  // the moved register was also a data operand: flags/result may be skewed
    char form[64];
    uint8_t bytes[16];
    int nframes;
    Frame frames[kSiteFrames];
};

Site g_sites[kMaxSites];
int g_nsites = 0;
volatile long long g_null_reads = 0;
CRITICAL_SECTION g_sites_lock;
uint8_t* g_zero = nullptr;  // read-only zero region, kNullLimit + 64 KiB
// The exe image: only faults in game/port code (this module) are null reads to continue. A DLL
// (a driver, Dawn, SDL, the OS) may probe memory under its own __try; its faults pass untouched.
uintptr_t g_exe_lo = 0, g_exe_hi = 0;
constexpr size_t kZeroBytes = kNullLimit + 0x10000;

struct Step {
    bool pending;
    int reg;
    uint64_t orig, moved, fault_addr, pc;
};
thread_local Step t_step;
thread_local CONTEXT t_saved;  // the context at the null read, for a report if the step faults

const char* reg_name(int r) {
    static const char* n[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    return (r >= 0 && r < 16) ? n[r] : "-";
}

// ------------------------------------------------------------------------------------------------
// the reporter thread
// ------------------------------------------------------------------------------------------------
enum class Req { None, Crash, Site, Walk };

struct Request {
    Req kind;
    CONTEXT ctx;
    EXCEPTION_RECORD rec;
    DWORD tid;
    bool fiber;
    const char* note;
    int skip, max;
    // results
    int nframes;
    bool truncated;
    Frame frames[64];
};

alignas(16) Request g_req;
CRITICAL_SECTION g_req_lock;
HANDLE g_req_event, g_done_event;
DWORD g_reporter_tid = 0;
char g_report[1 << 18];
char g_report_json[1 << 18];
char g_note[256];

const char* exception_name(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: return "EXCEPTION_ACCESS_VIOLATION";
        case EXCEPTION_STACK_OVERFLOW: return "EXCEPTION_STACK_OVERFLOW";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "EXCEPTION_ILLEGAL_INSTRUCTION";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
        case EXCEPTION_PRIV_INSTRUCTION: return "EXCEPTION_PRIV_INSTRUCTION";
        case EXCEPTION_IN_PAGE_ERROR: return "EXCEPTION_IN_PAGE_ERROR";
        case EXCEPTION_BREAKPOINT: return "EXCEPTION_BREAKPOINT";
        case EXCEPTION_DATATYPE_MISALIGNMENT: return "EXCEPTION_DATATYPE_MISALIGNMENT";
        case 0xC0000409: return "STATUS_STACK_BUFFER_OVERRUN";
        case 0x40000015: return "STATUS_FATAL_APP_EXIT (abort)";
        case 0xE06D7363: return "C++ exception (unhandled)";
    }
    return "exception";
}

void write_null_json_locked();

void do_crash_report(Request& r) {
    HANDLE thread = OpenThread(THREAD_ALL_ACCESS, FALSE, r.tid);
    r.nframes = walk(r.ctx, thread ? thread : GetCurrentThread(), r.frames, 64, &r.truncated);
    if (thread) CloseHandle(thread);
    const EXCEPTION_RECORD& e = r.rec;
    const bool av = e.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e.NumberParameters >= 2;
    const char* access = !av ? nullptr
                             : e.ExceptionInformation[0] == 0 ? "read"
                             : e.ExceptionInformation[0] == 1 ? "write"
                             : e.ExceptionInformation[0] == 8 ? "execute" : "access";
    const uint64_t addr = av ? e.ExceptionInformation[1] : 0;

    TextBuf t(g_report, sizeof(g_report));
    t.printf("CRASH: exception 0x%08lx %s at %p", e.ExceptionCode, exception_name(e.ExceptionCode), e.ExceptionAddress);
    if (av) t.printf(" (%s of address 0x%llx%s)", access, (unsigned long long)addr, addr < kNullLimit ? ", null page" : "");
    t.printf("%s\n", r.fiber ? " on a fiber" : "");
    if (r.note && *r.note) t.printf("note: %s\n", r.note);
    t.raw("call chain:\n");
    for (int i = 0; i < r.nframes; ++i) frame_text(t, r.frames[i], i);
    if (r.truncated) t.raw("  ... (truncated at 64 frames)\n");
    // A crash on another thread (Aurora's FIFO worker, a host callback): also where the game's own
    // thread is (its current fiber), suspended for the walk. W13: the FIFO overflow at boot.
    static Frame game_frames[48];
    int ngame = -1;
    bool game_trunc = false;
    if (g_main_tid && r.tid != g_main_tid) {
        if (HANDLE mt = OpenThread(THREAD_ALL_ACCESS, FALSE, g_main_tid)) {
            if (SuspendThread(mt) != (DWORD)-1) {
                alignas(16) static CONTEXT mctx;
                mctx = {};
                mctx.ContextFlags = CONTEXT_FULL;
                if (GetThreadContext(mt, &mctx)) ngame = walk(mctx, mt, game_frames, 48, &game_trunc);
                ResumeThread(mt);
            }
            CloseHandle(mt);
        }
        if (ngame >= 0) {
            t.printf("game thread %lu at:\n", g_main_tid);
            for (int i = 0; i < ngame; ++i) frame_text(t, game_frames[i], i);
        }
    }
    err_write(t.p, t.n);

    if (g_crash_json[0]) {
        TextBuf j(g_report_json, sizeof(g_report_json));
        j.printf("{\"exception\": \"0x%08lx\", \"name\": ", e.ExceptionCode);
        j.str(exception_name(e.ExceptionCode));
        j.printf(", \"pc\": \"0x%llx\", \"access\": ", (unsigned long long)(uintptr_t)e.ExceptionAddress);
        j.str(access);
        if (av) j.printf(", \"address\": \"0x%llx\", \"null_page\": %s", (unsigned long long)addr, addr < kNullLimit ? "true" : "false");
        else j.raw(", \"address\": null, \"null_page\": false");
        j.printf(", \"thread_id\": %lu, \"fiber\": %s, \"null_reads_mode\": \"%s\", \"note\": ", r.tid,
                 r.fiber ? "true" : "false", g_mode == NullMode::Log ? "log" : "crash");
        j.str(r.note, true);
        j.printf(", \"truncated\": %s, \"frames\": [", r.truncated ? "true" : "false");
        for (int i = 0; i < r.nframes; ++i) {
            if (i) j.raw(", ");
            frame_json(j, r.frames[i]);
        }
        j.raw("]");
        if (ngame >= 0) {
            j.raw(", \"game_thread_frames\": [");
            for (int i = 0; i < ngame; ++i) {
                if (i) j.raw(", ");
                frame_json(j, game_frames[i]);
            }
            j.raw("]");
        }
        j.raw("}\n");
        file_write(g_crash_json, j.p, j.n);
    }
    write_null_json_locked();
}

DWORD WINAPI reporter_main(void*) {
    for (;;) {
        WaitForSingleObject(g_req_event, INFINITE);
        Request& r = g_req;
        switch (r.kind) {
            case Req::Crash:
                do_crash_report(r);
                break;
            case Req::Site:
            case Req::Walk: {
                HANDLE thread = OpenThread(THREAD_ALL_ACCESS, FALSE, r.tid);
                r.nframes = walk(r.ctx, thread ? thread : GetCurrentThread(), r.frames, r.max, &r.truncated);
                if (thread) CloseHandle(thread);
                break;
            }
            case Req::None:
                break;
        }
        r.kind = Req::None;
        SetEvent(g_done_event);
    }
}

// Caller holds g_req_lock and has filled g_req.
void call_reporter(DWORD timeout_ms) {
    ResetEvent(g_done_event);
    SetEvent(g_req_event);
    WaitForSingleObject(g_done_event, timeout_ms);
}

void crash_report(EXCEPTION_POINTERS* ep, const char* note) {
    if (GetCurrentThreadId() == g_reporter_tid) {
        static const char msg[] = "CRASH: in the crash reporter itself\n";
        err_write(msg, sizeof(msg) - 1);
        return;
    }
    EnterCriticalSection(&g_req_lock);
    g_req.kind = Req::Crash;
    std::memcpy(&g_req.ctx, ep->ContextRecord, sizeof(CONTEXT));
    std::memcpy(&g_req.rec, ep->ExceptionRecord, sizeof(EXCEPTION_RECORD));
    g_req.tid = GetCurrentThreadId();
    g_req.fiber = IsThreadAFiber() != FALSE;
    g_req.note = note;
    call_reporter(60000);
    if (g_crash_hook) g_crash_hook();   // e.g. the port's status flush (after the report, same thread)
    LeaveCriticalSection(&g_req_lock);
}

LONG WINAPI unhandled_filter(EXCEPTION_POINTERS* ep) {
    crash_report(ep, g_note[0] ? g_note : nullptr);
    return EXCEPTION_EXECUTE_HANDLER;  // the process ends with the exception code
}

void on_sigabrt(int) {
    CONTEXT ctx{};
    RtlCaptureContext(&ctx);
    EXCEPTION_RECORD rec{};
    rec.ExceptionCode = 0x40000015;
    rec.ExceptionAddress = reinterpret_cast<void*>(ctx.Rip);
    EXCEPTION_POINTERS ep{&rec, &ctx};
    crash_report(&ep, "abort() (std::terminate, assert, or an explicit abort)");
    _exit(3);
}

// ------------------------------------------------------------------------------------------------
// the null-read handler
// ------------------------------------------------------------------------------------------------
Site* find_or_add_site(uint64_t pc, bool* added) {
    for (int i = 0; i < g_nsites; ++i)
        if (g_sites[i].pc == pc) {
            *added = false;
            return &g_sites[i];
        }
    if (g_nsites == kMaxSites) return nullptr;
    *added = true;
    Site* s = &g_sites[g_nsites++];
    std::memset(s, 0, sizeof(*s));
    s->pc = pc;
    return s;
}

void symbolize_site(Site* s, const CONTEXT& ctx) {
    EnterCriticalSection(&g_req_lock);
    g_req.kind = Req::Site;
    g_req.ctx = ctx;
    g_req.tid = GetCurrentThreadId();
    g_req.max = kSiteFrames;
    call_reporter(30000);
    s->nframes = g_req.nframes;
    std::memcpy(s->frames, g_req.frames, sizeof(Frame) * size_t(s->nframes));
    LeaveCriticalSection(&g_req_lock);
}

void log_site(const Site* s, bool continued) {
    char buf[4096];
    TextBuf t(buf, sizeof(buf));
    if (continued)
        t.printf("null read of 0x%llx at %016llx, continued with 0 (FFCC_NULL_READS=log, %s%s):\n",
                 (unsigned long long)s->first_addr, (unsigned long long)s->pc, s->form, s->approx ? ", approximate" : "");
    else
        t.printf("null read of 0x%llx at %016llx in a form the handler can't continue (%s): crashing\n",
                 (unsigned long long)s->first_addr, (unsigned long long)s->pc, s->form);
    for (int i = 0; i < s->nframes; ++i) frame_text(t, s->frames[i], i);
    err_write(t.p, t.n);
}

LONG CALLBACK null_handler(EXCEPTION_POINTERS* ep) {
    EXCEPTION_RECORD* e = ep->ExceptionRecord;
    CONTEXT* c = ep->ContextRecord;
    DWORD64* regs = &c->Rax;  // Rax..R15 are contiguous in CONTEXT, in encoding order
    Step& st = t_step;

    if (e->ExceptionCode == EXCEPTION_SINGLE_STEP) {
        if (!st.pending) return EXCEPTION_CONTINUE_SEARCH;
        st.pending = false;
        if (c->Rip < kNullLimit) {
            // The instruction was a call/jump through the 0 it read (a null vtable or function
            // pointer): nothing sensible to continue with. Turn it into the execute fault it is
            // about to be, reported from the call site.
            std::snprintf(g_note, sizeof(g_note), "a call/jump through the 0 read from null address 0x%llx at %016llx",
                          (unsigned long long)st.fault_addr, (unsigned long long)st.pc);
            *c = t_saved;
            e->ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
            e->NumberParameters = 2;
            e->ExceptionInformation[0] = 8;
            e->ExceptionInformation[1] = 0;
            e->ExceptionAddress = reinterpret_cast<void*>(st.pc);
            return EXCEPTION_CONTINUE_SEARCH;
        }
        DWORD64& r = regs[st.reg];
        if (r == st.moved) r = st.orig;                                  // not written by the insn
        else if (r == (st.moved & 0xFFFFFFFFull)) r = st.orig & 0xFFFFFFFFull;  // 32-bit op, not a result
        c->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (st.pending) {
        // A second exception while the redirected instruction runs: a write (read-modify-write
        // through null), a call/jump to the 0 it read, or a fault of its own. Report it against
        // the original instruction and context.
        st.pending = false;
        const bool av = e->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e->NumberParameters >= 2;
        const uint64_t a = av ? e->ExceptionInformation[1] : 0;
        if (av && a >= uintptr_t(g_zero) && a < uintptr_t(g_zero) + kZeroBytes) {
            e->ExceptionInformation[1] = a - uintptr_t(g_zero);
            e->ExceptionAddress = reinterpret_cast<void*>(st.pc);
            *c = t_saved;
            std::snprintf(g_note, sizeof(g_note), "the instruction at the null read also writes there (read-modify-write through null)");
        } else if (av && e->ExceptionInformation[0] == 8) {
            std::snprintf(g_note, sizeof(g_note), "a call/jump through the 0 read from null address 0x%llx at %016llx",
                          (unsigned long long)st.fault_addr, (unsigned long long)st.pc);
            e->ExceptionAddress = reinterpret_cast<void*>(st.pc);
            *c = t_saved;  // report from the call site, not from address 0
        } else {
            regs[st.reg] = (regs[st.reg] == st.moved) ? st.orig : regs[st.reg];
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (e->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || e->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t access = e->ExceptionInformation[0], addr = e->ExceptionInformation[1];
    if (addr >= kNullLimit || c->Rip < g_exe_lo || c->Rip >= g_exe_hi) return EXCEPTION_CONTINUE_SEARCH;
    if (access != 0) {
        std::snprintf(g_note, sizeof(g_note), "%s", access == 8 ? "execution at a null address (a call through a null function pointer)"
                                                    : "a write through null is always a crash (FFCC_NULL_READS logs reads only)");
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (g_mode != NullMode::Log) return EXCEPTION_CONTINUE_SEARCH;

    const uint8_t* ip = reinterpret_cast<const uint8_t*>(c->Rip);
    MemOperand m;
    const Locate how = locate_mem_operand(ip, &m);
    int reg = -1;
    uint64_t delta = 0;
    if (how == Locate::Ok) {
        if (m.base >= 0) {
            reg = m.base;
            delta = uintptr_t(g_zero);
        } else if (m.index >= 0 && uintptr_t(g_zero) % uintptr_t(m.scale) == 0) {
            reg = m.index;
            delta = uintptr_t(g_zero) / uintptr_t(m.scale);
        }
        if (m.addr32 && uintptr_t(g_zero) + kZeroBytes > 0xFFFFFFFFull) reg = -1;
    }

    EnterCriticalSection(&g_sites_lock);
    bool added = false;
    Site* s = find_or_add_site(c->Rip, &added);
    if (s) {
        ++s->count;
        if (added) {
            s->first_addr = addr;
            std::memcpy(s->bytes, ip, sizeof(s->bytes));
            s->decoded = reg >= 0;
            if (reg >= 0) {
                s->approx = !pure_load(m) && m.reg == reg;
                std::snprintf(s->form, sizeof(s->form), "map %d op %02x, moved %s", m.map, m.opcode, reg_name(reg));
            } else {
                std::snprintf(s->form, sizeof(s->form), "%s", how == Locate::Ok ? "address register unusable" : locate_name(how));
            }
            symbolize_site(s, *c);
            log_site(s, reg >= 0);
        }
    }
    LeaveCriticalSection(&g_sites_lock);
    if (reg < 0) {
        std::snprintf(g_note, sizeof(g_note), "null read in a form log mode can't continue: %s", s ? s->form : locate_name(how));
        return EXCEPTION_CONTINUE_SEARCH;
    }
    InterlockedIncrement64(&g_null_reads);
    t_saved = *c;
    st.pending = true;
    st.reg = reg;
    st.orig = regs[reg];
    st.moved = regs[reg] + delta;
    st.fault_addr = addr;
    st.pc = c->Rip;
    regs[reg] = st.moved;
    c->EFlags |= 0x100u;  // trap after this one instruction
    return EXCEPTION_CONTINUE_EXECUTION;
}

void write_null_json_locked() {
    if (!g_null_json[0]) return;
    static char buf[1 << 18];
    TextBuf j(buf, sizeof(buf));
    int decoded = 0;
    for (int i = 0; i < g_nsites; ++i) decoded += g_sites[i].decoded;
    j.printf("{\"mode\": \"%s\", \"limit\": \"0x%llx\", \"sites\": %d, \"reads\": %lld, \"null_reads\": [",
             g_mode == NullMode::Log ? "log" : "crash", (unsigned long long)kNullLimit, decoded, (long long)g_null_reads);
    bool first = true;
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1) {
            j.raw("], \"undecoded\": [");
            first = true;
        }
        for (int i = 0; i < g_nsites; ++i) {
            const Site& s = g_sites[i];
            if (s.decoded != (pass == 0)) continue;
            if (!first) j.raw(", ");
            first = false;
            const Frame* f = s.nframes ? &s.frames[0] : nullptr;
            j.raw("{\"function\": ");
            j.str(f && f->named ? f->function : nullptr);
            j.raw(", \"file\": ");
            j.str(f && f->named && f->file[0] ? f->file : nullptr);
            j.raw(", \"line\": ");
            if (f && f->named && f->line) j.printf("%u", f->line); else j.raw("null");
            j.printf(", \"addr\": \"0x%llx\", \"pc\": \"0x%llx\", \"count\": %lld, \"approx\": %s, \"form\": ",
                     (unsigned long long)s.first_addr, (unsigned long long)s.pc, s.count, s.approx ? "true" : "false");
            j.str(s.form);
            j.raw(", \"bytes\": \"");
            for (uint8_t b : s.bytes) j.printf("%02x", b);
            j.raw("\", \"chain\": [");
            for (int k = 0; k < s.nframes; ++k) {
                if (k) j.raw(", ");
                frame_json(j, s.frames[k]);
            }
            j.raw("]}");
        }
    }
    j.raw("]}\n");
    file_write(g_null_json, j.p, j.n);
}

void at_exit_handler() { write_null_json(); }

void copy_env(const char* name, char* dst, size_t cap) {
    const char* v = env(name);
    std::snprintf(dst, cap, "%s", v ? v : "");
}

}  // namespace

void install() {
    if (g_installed) return;
    g_installed = true;
    g_main_tid = GetCurrentThreadId();
    const char* mode = env("FFCC_NULL_READS");
    g_mode = (mode && std::strcmp(mode, "crash") == 0) ? NullMode::Crash : NullMode::Log;
    const char* plant = env("FFCC_PLANT");
    g_plant_null = plant && std::strcmp(plant, "null") == 0;
    copy_env("FFCC_CRASH_JSON", g_crash_json, sizeof(g_crash_json));
    copy_env("FFCC_NULL_JSON", g_null_json, sizeof(g_null_json));

    InitializeCriticalSection(&g_req_lock);
    InitializeCriticalSection(&g_sites_lock);
    g_req_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_done_event = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    CreateThread(nullptr, 1 << 20, reporter_main, nullptr, 0, &g_reporter_tid);

    g_zero = static_cast<uint8_t*>(VirtualAlloc(nullptr, kZeroBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READONLY));
    const auto* image = reinterpret_cast<const uint8_t*>(GetModuleHandleA(nullptr));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + reinterpret_cast<const IMAGE_DOS_HEADER*>(image)->e_lfanew);
    g_exe_lo = uintptr_t(image);
    g_exe_hi = g_exe_lo + nt->OptionalHeader.SizeOfImage;
    AddVectoredExceptionHandler(1, null_handler);
    SetUnhandledExceptionFilter(unhandled_filter);
    std::signal(SIGABRT, on_sigabrt);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    std::atexit(at_exit_handler);
    thread_init();
    start_watchdog();
}

void thread_init() {
    ULONG guarantee = 32 * 1024;
    SetThreadStackGuarantee(&guarantee);
}

void set_crash_hook(void (*hook)()) { g_crash_hook = hook; }

namespace {
volatile LONG g_heartbeat = 0;

// The process's bytes read + written so far (the watchdog's second sign of life).
unsigned long long io_bytes() {
    IO_COUNTERS c{};
    return GetProcessIoCounters(GetCurrentProcess(), &c) ? c.ReadTransferCount + c.WriteTransferCount : 0;
}

// The process's hard page faults so far (NtQuerySystemInformation's SystemProcessInformation, HardFaultCount): the
// watchdog's third sign of life. A hard fault's read is paging I/O, which GetProcessIoCounters
// does not count, and the tools run the game at low I/O and memory priority (tools/repo.py): under a normal-priority
// writer a thread faulting on a code page or a mapped file waits minutes with nothing counted (measured: four seats'
// game threads at one non-resident page of the GPU driver's shader compiler for 3.5 min, 1-2 faults a second, 0.3 s
// of CPU a minute). 0 when it can't be read (then only rows and I/O count, as before).
unsigned long long hard_faults() {
    using Query = LONG(WINAPI*)(ULONG, void*, ULONG, ULONG*);
    static const Query query =
        reinterpret_cast<Query>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation")));
    if (!query) return 0;
    ULONG size = 1u << 21;
    for (int tries = 0; tries < 4; ++tries) {
        auto* buf = static_cast<uint8_t*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!buf) return 0;
        ULONG got = 0;
        const LONG st = query(5 /* SystemProcessInformation */, buf, size, &got);
        if (st == LONG(0xC0000004)) {   // STATUS_INFO_LENGTH_MISMATCH: a bigger buffer
            VirtualFree(buf, 0, MEM_RELEASE);
            size = (got > size ? got : size) * 2;
            continue;
        }
        unsigned long long out = 0;
        if (st >= 0) {
            // x64 SYSTEM_PROCESS_INFORMATION: NextEntryOffset +0, HardFaultCount +16, UniqueProcessId +80
            const ULONG_PTR me = GetCurrentProcessId();
            for (size_t at = 0; at + 88 <= got;) {
                ULONG next = 0, hard = 0;
                ULONG_PTR pid = 0;
                std::memcpy(&next, buf + at, 4);
                std::memcpy(&hard, buf + at + 16, 4);
                std::memcpy(&pid, buf + at + 80, sizeof pid);
                if (pid == me) {
                    out = hard;
                    break;
                }
                if (!next) break;
                at += next;
            }
        }
        VirtualFree(buf, 0, MEM_RELEASE);
        return out;
    }
    return 0;
}

// What the game thread waits on the disk in, now, or nullptr: a synchronous file call (its
// RIP in the ntdll stub of NtReadFile, NtWriteFile, NtFlushBuffersFile, a directory query, an open) or a page-in (its
// RIP's or its stack top's page not resident). A request still pending is counted by no I/O counter until it ends;
// measured: a seat's game thread 6 minutes in one NtReadFile of the D3D shader cache (D3DSCache.dll) under a
// normal-priority writer, 148 KiB counted, and the watchdog ended it as hung. A lock wait (NtLockFile, a mutex) is
// not the disk: it stays a hang.
const char* disk_wait(bool pageins) {
    struct Stub {
        const char* name;
        uintptr_t at;
    };
    static Stub stubs[] = {{"NtReadFile", 0}, {"NtWriteFile", 0}, {"NtFlushBuffersFile", 0}, {"NtQueryDirectoryFile", 0},
                           {"NtQueryDirectoryFileEx", 0}, {"NtCreateFile", 0}, {"NtOpenFile", 0},
                           {"NtQueryInformationFile", 0}, {"NtSetInformationFile", 0}, {"NtReadFileScatter", 0},
                           {"NtWriteFileGather", 0}};
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        const HMODULE nt = GetModuleHandleA("ntdll.dll");
        for (Stub& s : stubs) s.at = nt ? uintptr_t(reinterpret_cast<void*>(GetProcAddress(nt, s.name))) : 0;
    }
    HANDLE mt = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, g_main_tid);
    if (!mt) return nullptr;
    alignas(16) static CONTEXT ctx;
    ctx = {};
    ctx.ContextFlags = CONTEXT_CONTROL;
    bool got = false;
    if (SuspendThread(mt) != (DWORD)-1) {
        got = GetThreadContext(mt, &ctx) != 0;
        ResumeThread(mt);
    }
    CloseHandle(mt);
    if (!got) return nullptr;
    for (const Stub& s : stubs)   // the stubs are 0x20 bytes: mov r10,rcx; mov eax,N; test; jne; syscall; ret
        if (s.at && ctx.Rip >= s.at && ctx.Rip < s.at + 0x20) return s.name;
    if (pageins) {
        PSAPI_WORKING_SET_EX_INFORMATION w[2] = {};
        w[0].VirtualAddress = reinterpret_cast<void*>(ctx.Rip & ~uintptr_t(0xFFF));
        w[1].VirtualAddress = reinterpret_cast<void*>(ctx.Rsp & ~uintptr_t(0xFFF));
        if (QueryWorkingSetEx(GetCurrentProcess(), w, sizeof w)) {
            if (!w[0].VirtualAttributes.Valid) return "a page-in of its code";
            if (!w[1].VirtualAttributes.Valid) return "a page-in of its stack";
        }
    }
    return nullptr;
}

// The game thread waits for a shader pipeline another thread compiles (Aurora's find_pipeline_impl, by its symbol; a
// build without its PDB says no): with three 4-seat sessions starting at once a compile took over 200 s (R7,
// 2026-12-21: 11 pages faulted in over the window, 13 wanted), and the watchdog ended the seat. The compile runs on
// another thread, so what the game thread waits on says nothing of the disk. Such a wait has its own limit.
bool pipeline_wait() {
    static Frame frames[16];
    HANDLE mt = OpenThread(THREAD_ALL_ACCESS, FALSE, g_main_tid);
    if (!mt) return false;
    int n = 0;
    if (SuspendThread(mt) != (DWORD)-1) {
        alignas(16) static CONTEXT ctx;
        ctx = {};
        ctx.ContextFlags = CONTEXT_FULL;
        bool trunc = false;
        n = GetThreadContext(mt, &ctx) ? walk(ctx, mt, frames, 16, &trunc) : 0;
        ResumeThread(mt);
    }
    CloseHandle(mt);
    for (int i = 0; i < n; ++i)
        if (frames[i].named && std::strstr(frames[i].function, "find_pipeline_impl")) return true;
    return false;
}

DWORD WINAPI watchdog_main(void* arg) {
    const DWORD limit_ms = DWORD(reinterpret_cast<uintptr_t>(arg)) * 1000;
    // No progress for limit_ms, but the process still read or wrote at least 1 MiB a minute meanwhile: another window
    // (tools/childwait.py's rule). The tools run the game at low I/O priority, which a
    // normal-priority writer elsewhere rations to ~6-20 requests a second: a starved disc read or the exit's card
    // drain (measured a 253 s drain under load) is slow, not hung. The same for page-ins:
    // at least kFaultsPerMin hard faults a minute is a process paging its code or a mapped file in, starved, not
    // hung. A hang that reads, writes and faults nothing is caught at limit_ms as before.
    // Progress is a trace row or the netplay wait's loop (alive()); the watchdog runs from install():
    // a seat that froze before its first row (the 4-seat session) was watched by nothing but the harness's
    // 600 s bound.
    constexpr unsigned long long kFaultsPerMin = 6;
    const unsigned long long io_min = (1ull << 20) * limit_ms / 60000 + 1;
    // FFCC_WATCHDOG_FAULTS=0: page-ins not counted (run_selftest's control)
    const char* fz = env("FFCC_WATCHDOG_FAULTS");
    const unsigned long long faults_min = fz && !std::strcmp(fz, "0") ? ~0ull : kFaultsPerMin * limit_ms / 60000 + 1;
    // the most a game thread waiting on the disk is waited for, from its last row (childwait's cap, an hour)
    const char* cs = env("FFCC_WATCHDOG_CAP_S");
    const DWORD cap_ms = DWORD((cs ? std::strtoul(cs, nullptr, 10) : 3600ul) * 1000ul);
    const char* dw = env("FFCC_WATCHDOG_DISKWAIT");   // =0: a game thread on the disk not waited for (the control)
    const bool disk_off = dw && !std::strcmp(dw, "0");
    // the most a pipeline compile is waited for, from the last row; =0: not waited for (the control)
    const char* ps = env("FFCC_WATCHDOG_COMPILE_S");
    const DWORD compile_ms = DWORD((ps ? std::strtoul(ps, nullptr, 10) : 900ul) * 1000ul);
    LONG last = g_heartbeat;
    DWORD since = GetTickCount(), row_tick = since;   // since: the window's start; row_tick: the last progress's time
    unsigned long long io_mark = io_bytes(), fault_mark = 0;
    bool fault_marked = false;   // taken once a window is 1 s old (a whole-system query: not at every row)
    for (;;) {
        Sleep(250);
        const LONG now = g_heartbeat;
        if (now != last) {
            last = now;
            since = row_tick = GetTickCount();
            io_mark = io_bytes();
            fault_marked = false;
            continue;
        }
        if (!fault_marked && GetTickCount() - since >= 1000) fault_mark = hard_faults(), fault_marked = true;
        if (GetTickCount() - since < limit_ms) continue;
        const unsigned long long io = io_bytes(), faults = hard_faults();
        if (io - io_mark >= io_min || (fault_marked && faults - fault_mark >= faults_min)) {
            static char note[200];
            TextBuf t(note, sizeof(note));
            t.printf("WATCHDOG: no trace row for %lu s, but %llu KiB read or written in the last %lu s (%llu pages "
                     "faulted in): waiting\n",
                     (unsigned long)((GetTickCount() - row_tick) / 1000), (io - io_mark) >> 10,
                     (unsigned long)(limit_ms / 1000), fault_marked ? faults - fault_mark : 0ull);
            err_write(t.p, t.n);
            since = GetTickCount();
            io_mark = io;
            fault_mark = faults;
            continue;
        }
        // the game thread inside a disk request or a page-in: starved, not hung (up to cap_ms since the last row)
        if (const char* on = disk_off ? nullptr : disk_wait(faults_min != ~0ull); on && GetTickCount() - row_tick < cap_ms) {
            static char note[200];
            TextBuf t(note, sizeof(note));
            t.printf("WATCHDOG: no trace row for %lu s, but the game thread waits on the disk (%s): waiting\n",
                     (unsigned long)((GetTickCount() - row_tick) / 1000), on);
            err_write(t.p, t.n);
            since = GetTickCount();
            io_mark = io;
            fault_mark = faults;
            continue;
        }
        // the game thread waiting for a shader compile: starved, not hung, up to compile_ms since the last row
        if (GetTickCount() - row_tick < compile_ms && pipeline_wait()) {
            static char note[200];
            TextBuf t(note, sizeof(note));
            t.printf("WATCHDOG: no trace row for %lu s, but the game thread waits for a pipeline compile: waiting\n",
                     (unsigned long)((GetTickCount() - row_tick) / 1000));
            err_write(t.p, t.n);
            since = GetTickCount();
            io_mark = io;
            fault_mark = faults;
            continue;
        }
        static char buf[1 << 16];
        static Frame frames[48];
        for (int sample = 0; sample < 3; ++sample) {
            TextBuf t(buf, sizeof(buf));
            t.printf("WATCHDOG: no trace row for %lu s (heartbeat %ld; %llu KiB read or written, %llu pages faulted in); "
                     "game thread %lu, sample %d:\n",
                     (unsigned long)((GetTickCount() - row_tick) / 1000), (long)now, (io - io_mark) >> 10,
                     fault_marked ? faults - fault_mark : 0ull, g_main_tid, sample);
            if (HANDLE mt = OpenThread(THREAD_ALL_ACCESS, FALSE, g_main_tid)) {
                if (SuspendThread(mt) != (DWORD)-1) {
                    alignas(16) static CONTEXT ctx;
                    ctx = {};
                    ctx.ContextFlags = CONTEXT_FULL;
                    bool trunc = false;
                    const int n = GetThreadContext(mt, &ctx) ? walk(ctx, mt, frames, 48, &trunc) : 0;
                    ResumeThread(mt);
                    for (int i = 0; i < n; ++i) frame_text(t, frames[i], i);
                }
                CloseHandle(mt);
            }
            err_write(t.p, t.n);
            Sleep(500);
        }
        if (g_crash_hook) g_crash_hook();
        write_null_json();
        _exit(4);
    }
}

void start_watchdog() {
    if (const char* s = env("FFCC_WATCHDOG")) {
        const long sec = std::strtol(s, nullptr, 10);
        if (sec > 0) CreateThread(nullptr, 1 << 20, watchdog_main, reinterpret_cast<void*>(uintptr_t(sec)), 0, nullptr);
    }
}
}  // namespace

void heartbeat() { InterlockedIncrement(&g_heartbeat); }
static void (*g_alive_hook)() = nullptr;
void set_alive_hook(void (*hook)()) { g_alive_hook = hook; }
void alive() {
    InterlockedIncrement(&g_heartbeat);
    if (g_alive_hook) g_alive_hook();
}

// host counters, read at every pump of a netplay session (debug.h)
HostCounters host_counters() {
    auto ms = [](const FILETIME& f) { return ((unsigned long long)f.dwHighDateTime << 32 | f.dwLowDateTime) / 10000ull; };
    HostCounters c;
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    c.wall_ms = ms(now) - 11644473600000ull;   // 1601 -> 1970
    FILETIME cr{}, ex{}, k{}, u{};
    if (GetThreadTimes(GetCurrentThread(), &cr, &ex, &k, &u)) c.thread_cpu_ms = ms(k) + ms(u);
    PROCESS_MEMORY_COUNTERS pm{};
    pm.cb = sizeof pm;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof pm)) c.proc_faults = pm.PageFaultCount;
    c.proc_io = io_bytes();
    FILETIME idle{}, sk{}, su{};
    if (GetSystemTimes(&idle, &sk, &su)) {   // kernel time includes idle time
        c.sys_total_ms = ms(sk) + ms(su);
        c.sys_busy_ms = c.sys_total_ms - ms(idle);
    }
    return c;
}

HostMemory host_memory() {
    HostMemory m;
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms)) {
        m.avail_mb = ms.ullAvailPhys >> 20;
        m.load_pct = ms.dwMemoryLoad;
        m.commit_mb = (ms.ullTotalPageFile - ms.ullAvailPageFile) >> 20;
        m.commit_limit_mb = ms.ullTotalPageFile >> 20;
    }
    m.hard_faults = hard_faults();
    return m;
}

NullMode null_mode() { return g_mode; }
bool plant_null() { return g_plant_null; }
int null_read_sites() { return g_nsites; }
long long null_read_count() { return g_null_reads; }

void write_null_json() {
    if (!g_installed) return;
    EnterCriticalSection(&g_sites_lock);
    write_null_json_locked();
    LeaveCriticalSection(&g_sites_lock);
}

size_t stack_json(char* buf, size_t cap, int skip, int max_frames) {
    TextBuf j(buf, cap);
    if (!g_installed) {
        j.raw("[]");
        return j.n;
    }
    CONTEXT ctx{};
    RtlCaptureContext(&ctx);
    EnterCriticalSection(&g_req_lock);
    g_req.kind = Req::Walk;
    g_req.ctx = ctx;
    g_req.tid = GetCurrentThreadId();
    g_req.max = max_frames + skip + 1 > 64 ? 64 : max_frames + skip + 1;
    call_reporter(30000);
    j.raw("[");
    bool first = true;
    for (int i = skip + 1; i < g_req.nframes; ++i) {  // +1: this function
        if (!first) j.raw(", ");
        first = false;
        frame_json(j, g_req.frames[i]);
    }
    j.raw("]");
    LeaveCriticalSection(&g_req_lock);
    return j.n;
}

}  // namespace ffcc::debug
