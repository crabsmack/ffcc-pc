// port/compat/linux/debug.cpp: port/debug/debug.h on Linux (tools/linux/inwsl.py compiles it in
// place of port/debug/debug.cpp, which is Windows': SEH, dbghelp, PDBs).
//
// - Crash: SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGABRT handlers on an alternate signal stack. The report
//   goes to stderr (write(2)) and FFCC_CRASH_JSON with the same fields as Windows'; the frames are
//   backtrace(3)'s (the unwinder steps through the signal frame) as module + offset, no names (the
//   ELF carries no PDB: symbolize offline with llvm-symbolizer against the exe and its map). Then
//   the crash hook (the status flush) and the signal again with its default action.
// - Null reads (FFCC_NULL_READS=log, the default): a SIGSEGV that READS [0, kNullLimit) from the
//   exe's own code, the page-fault error code saying read (REG_ERR bit 1 clear, bit 4 clear): the
//   address register (x64mem.h) is moved onto a read-only zero region and the trap flag set; the
//   SIGTRAP after the one instruction puts it back. The same rules as Windows' handler (writes and
//   execute faults crash; forms without an address register crash). Sites logged once, counted,
//   listed in FFCC_NULL_JSON at exit.
// - The watchdog (FFCC_WATCHDOG): no stack walk of the game thread on Linux; it reports and exits 4.
#if defined(__linux__)
#include "../../debug/debug.h"

#include <windows.h>   // port/compat/linux/win: ffcc_lite_dispatch_access_violation

#include <dlfcn.h>
#if defined(__ANDROID__)
#include "bionic_backtrace.h"
#else
#include <execinfo.h>
#endif
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../debug/textbuf.h"
#include "../../debug/x64mem.h"
#include "arm64_load.h"

extern "C" char __ehdr_start;
extern "C" char etext;   // the end of the exe's code (the linker's)

namespace ffcc::debug {

int* volatile g_plant_null_ptr = nullptr;
volatile int g_plant_sink = 0;

namespace {
void (*g_crash_hook)() = nullptr;
NullMode g_mode = NullMode::Log;
bool g_plant_null = false;
char g_crash_json[1024];
char g_null_json[1024];
bool g_installed = false;
pid_t g_main_tid = 0;
uintptr_t g_exe_lo = 0, g_exe_hi = 0;
constexpr size_t kZeroBytes = kNullLimit + 0x10000;
uint8_t* g_zero = nullptr;
char g_build[41] = "none";   // the linker's id of this very program: which map or file of ours names a report's functions

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}
void err_write(const char* s, size_t n) {
    while (n) {
        const ssize_t w = write(2, s, n);
        if (w <= 0) return;
        s += w;
        n -= size_t(w);
    }
}
bool file_write(const char* path, const char* s, size_t n) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    const bool ok = std::fwrite(s, 1, n, f) == n;
    std::fclose(f);
    return ok;
}

struct Frame {
    uint64_t addr;
    char module[64];
    uint64_t module_offset;
};

void describe(uint64_t addr, Frame* f) {
    std::memset(f, 0, sizeof *f);
    f->addr = addr;
    Dl_info di{};
    if (addr >= g_exe_lo && addr < g_exe_hi) {
        std::snprintf(f->module, sizeof f->module, "ffcc");
        f->module_offset = addr - g_exe_lo;
    } else if (dladdr(reinterpret_cast<void*>(addr), &di) && di.dli_fname) {
        const char* b = std::strrchr(di.dli_fname, '/');
        std::snprintf(f->module, sizeof f->module, "%s", b ? b + 1 : di.dli_fname);
        f->module_offset = addr - uintptr_t(di.dli_fbase);
    }
}
void frame_text(TextBuf& t, const Frame& f, int i) {
    t.printf("  #%d %016llx ?  %s+0x%llx\n", i, (unsigned long long)f.addr, f.module[0] ? f.module : "?",
             (unsigned long long)f.module_offset);
}
void frame_json(TextBuf& t, const Frame& f) {
    t.printf("{\"function\": null, \"file\": null, \"line\": null, \"addr\": \"0x%llx\", \"module\": ", (unsigned long long)f.addr);
    t.str(f.module, true);
    t.printf(", \"offset\": \"0x%llx\"}", (unsigned long long)f.module_offset);
}
int walk_here(Frame* frames, int max, int skip) {
    void* buf[80];
    const int n = backtrace(buf, max + skip < 80 ? max + skip : 80);
    int k = 0;
    for (int i = skip; i < n && k < max; ++i) describe(uint64_t(buf[i]), &frames[k++]);
    return k;
}

// --- null-read sites
constexpr int kMaxSites = 512;
constexpr int kSiteFrames = 4;
struct Site {
    uint64_t pc, first_addr;
    long long count;
    bool decoded, approx;
    char form[64];
    uint8_t bytes[16];
    int nframes;
    Frame frames[kSiteFrames];
};
Site g_sites[kMaxSites];
int g_nsites = 0;
std::atomic<long long> g_null_reads{0};
std::atomic_flag g_sites_lock = ATOMIC_FLAG_INIT;
char g_note[256];

// --- the machine context, by processor: the program counter, and what a fault was doing
#if defined(__aarch64__)
uint64_t pc_of(const ucontext_t* uc) { return uc->uc_mcontext.pc; }
struct Access {
    bool exec, write;
};
Access access_of(const ucontext_t* uc, uint64_t addr) {
    if (pc_of(uc) == addr) return {true, false};
    // the kernel says it for every instruction (libc's memset clears with DC ZVA; newer ones have SET and CPY): the ESR record of
    // the signal frame, WnR of a data abort. An emulator may leave the record out: then the instruction is decoded
    const auto* p = reinterpret_cast<const uint8_t*>(uc->uc_mcontext.__reserved);
    for (auto* h = reinterpret_cast<const _aarch64_ctx*>(p); h->magic && h->size; p += h->size, h = reinterpret_cast<const _aarch64_ctx*>(p))
        if (h->magic == ESR_MAGIC) {
            const uint64_t esr = reinterpret_cast<const esr_context*>(h)->esr;
            if ((esr >> 26 & 63) == 0x24) return {false, (esr >> 6 & 1) != 0};
        }
    return {false, arm64_mem(*reinterpret_cast<const uint32_t*>(pc_of(uc))).store};
}
fpsimd_context* vectors_of(ucontext_t* uc) {
    auto* p = reinterpret_cast<uint8_t*>(uc->uc_mcontext.__reserved);
    for (auto* h = reinterpret_cast<_aarch64_ctx*>(p); h->magic && h->size;
         p += h->size, h = reinterpret_cast<_aarch64_ctx*>(p))
        if (h->magic == FPSIMD_MAGIC) return reinterpret_cast<fpsimd_context*>(h);
    return nullptr;
}
// The null read as a load of zeros: its targets cleared, its writeback done, the next instruction next. False: not a form this
// does (a load of one vector lane, a prefetch, no vector state in the frame).
bool finish_load_as_zero(ucontext_t* uc, const Arm64Mem& m) {
    if (!m.load) return false;
    auto reg = [uc](int r) -> __u64* { return r == 31 ? &uc->uc_mcontext.sp : &uc->uc_mcontext.regs[r]; };
    if (m.vec) {
        fpsimd_context* v = vectors_of(uc);
        if (!v) return false;
        for (int r : m.rt)
            if (r >= 0) v->vregs[r] = 0;
    }
    if (m.base >= 0) *reg(m.base) += m.add_reg >= 0 ? uc->uc_mcontext.regs[m.add_reg] : __u64(m.add);
    if (!m.vec)
        for (int r : m.rt)
            if (r >= 0 && r != 31) uc->uc_mcontext.regs[r] = 0;   // 31 is xzr here
    uc->uc_mcontext.pc += 4;
    return true;
}
#else
uint64_t pc_of(const ucontext_t* uc) { return uint64_t(uc->uc_mcontext.gregs[REG_RIP]); }
struct Access {
    bool exec, write;
};
Access access_of(const ucontext_t* uc, uint64_t) {
    const uint64_t err = uint64_t(uc->uc_mcontext.gregs[REG_ERR]);
    return {(err & 16) != 0, (err & 2) != 0};
}
// x64mem's register numbering (encoding order) -> ucontext gregs
const int kGreg[16] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                       REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
const char* reg_name(int r) {
    static const char* n[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    return (r >= 0 && r < 16) ? n[r] : "-";
}
#endif

struct Step {
    bool pending;
    int reg;
    uint64_t orig, moved, fault_addr, pc;
};
thread_local Step t_step;

void write_null_json_now() {
    if (!g_null_json[0]) return;
    static char buf[1 << 18];
    TextBuf j(buf, sizeof buf);
    int decoded = 0;
    for (int i = 0; i < g_nsites; ++i) decoded += g_sites[i].decoded;
    j.printf("{\"mode\": \"%s\", \"limit\": \"0x%llx\", \"sites\": %d, \"reads\": %lld, \"null_reads\": [",
             g_mode == NullMode::Log ? "log" : "crash", (unsigned long long)kNullLimit, decoded, (long long)g_null_reads.load());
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
            j.printf("{\"function\": null, \"file\": null, \"line\": null, \"addr\": \"0x%llx\", \"pc\": \"0x%llx\", "
                     "\"count\": %lld, \"approx\": %s, \"form\": ",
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

const char* sig_name(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGBUS: return "SIGBUS";
        case SIGILL: return "SIGILL";
        case SIGFPE: return "SIGFPE";
        case SIGABRT: return "SIGABRT (abort)";
        case SIGTRAP: return "SIGTRAP";
    }
    return "signal";
}

std::atomic<int> g_crashing{0};
char g_report[1 << 16];
char g_report_json[1 << 16];

void crash(int sig, siginfo_t* si, ucontext_t* uc, const char* note) {
    if (g_crashing.exchange(1)) _exit(4);   // a fault inside the report
    // a fault inside malloc or the loader can leave a lock that the report below needs: its first line goes out now,
    // and the alarm ends the process if the report is stuck
    char head[96];
    const int hn = std::snprintf(head, sizeof head, "[crash] signal %d: writing the report\n", sig);
    err_write(head, size_t(hn));
    sigset_t al;
    sigemptyset(&al);
    sigaddset(&al, SIGALRM);
    signal(SIGALRM, SIG_DFL);
    pthread_sigmask(SIG_UNBLOCK, &al, nullptr);
    alarm(20);
    const uint64_t pc = uc ? pc_of(uc) : 0;
    const bool mem = sig == SIGSEGV || sig == SIGBUS;
    const uint64_t addr = mem && si ? uint64_t(uintptr_t(si->si_addr)) : 0;
    const Access acc = mem && uc ? access_of(uc, addr) : Access{false, false};
    const char* access = !mem ? nullptr : acc.exec ? "execute" : acc.write ? "write" : "read";
    static Frame frames[64];
    const int n = walk_here(frames, 64, 0);
    TextBuf t(g_report, sizeof g_report);
    t.printf("CRASH: signal %d %s at 0x%llx", sig, sig_name(sig), (unsigned long long)pc);
    if (mem) t.printf(" (%s of address 0x%llx%s)", access, (unsigned long long)addr, addr < kNullLimit ? ", null page" : "");
    t.raw("\n");
    if (note && *note) t.printf("note: %s\n", note);
    t.printf("program: build id %s\n", g_build);
    t.raw("call chain (backtrace(3), this handler first):\n");
    for (int i = 0; i < n; ++i) frame_text(t, frames[i], i);
    err_write(t.p, t.n);
    if (g_crash_json[0]) {
        TextBuf j(g_report_json, sizeof g_report_json);
        j.printf("{\"exception\": \"signal %d\", \"name\": ", sig);
        j.str(sig_name(sig));
        j.printf(", \"pc\": \"0x%llx\", \"access\": ", (unsigned long long)pc);
        j.str(access);
        if (mem) j.printf(", \"address\": \"0x%llx\", \"null_page\": %s", (unsigned long long)addr, addr < kNullLimit ? "true" : "false");
        else j.raw(", \"address\": null, \"null_page\": false");
        j.printf(", \"thread_id\": %ld, \"fiber\": false, \"null_reads_mode\": \"%s\", \"note\": ", long(syscall(SYS_gettid)),
                 g_mode == NullMode::Log ? "log" : "crash");
        j.str(note, true);
        j.raw(", \"truncated\": false, \"frames\": [");
        for (int i = 0; i < n; ++i) {
            if (i) j.raw(", ");
            frame_json(j, frames[i]);
        }
        j.raw("]}\n");
        file_write(g_crash_json, j.p, j.n);
    }
    write_null_json_now();
    if (g_crash_hook) g_crash_hook();
    signal(sig, SIG_DFL);
    raise(sig);
    _exit(128 + sig);
}

void on_trap(int sig, siginfo_t* si, void* vuc) {
    auto* uc = static_cast<ucontext_t*>(vuc);
#if defined(__aarch64__)
    crash(sig, si, uc, nullptr);   // no single step here
#else
    greg_t* g = uc->uc_mcontext.gregs;
    Step& st = t_step;
    if (!st.pending) {
        crash(sig, si, uc, nullptr);
        return;
    }
    st.pending = false;
    if (uint64_t(g[REG_RIP]) < kNullLimit) {
        std::snprintf(g_note, sizeof g_note, "a call/jump through the 0 read from null address 0x%llx at %016llx",
                      (unsigned long long)st.fault_addr, (unsigned long long)st.pc);
        crash(SIGSEGV, si, uc, g_note);
        return;
    }
    greg_t& r = g[kGreg[st.reg]];
    if (uint64_t(r) == st.moved) r = greg_t(st.orig);
    else if (uint64_t(r) == (st.moved & 0xFFFFFFFFull)) r = greg_t(st.orig & 0xFFFFFFFFull);
    g[REG_EFL] &= ~greg_t(0x100);
#endif
}

void on_fault(int sig, siginfo_t* si, void* vuc) {
    auto* uc = static_cast<ucontext_t*>(vuc);
    const uint64_t pc = pc_of(uc);
    const uint64_t addr = uint64_t(uintptr_t(si->si_addr));
#if !defined(__aarch64__)
    greg_t* g = uc->uc_mcontext.gregs;
    Step& st = t_step;
    if (st.pending) {   // a fault of the redirected instruction: report it against the original one
        st.pending = false;
        if (addr >= uintptr_t(g_zero) && addr < uintptr_t(g_zero) + kZeroBytes)
            std::snprintf(g_note, sizeof g_note, "the instruction at the null read also writes there (read-modify-write through null)");
        g[kGreg[st.reg]] = greg_t(st.orig);
        g[REG_RIP] = greg_t(st.pc);
        crash(sig, si, uc, g_note);
        return;
    }
#endif
    const Access acc = access_of(uc, addr);
    // the Win32 subset's vectored handlers first (the ARAM write faults: port/p6/state.cpp)
    if (sig == SIGSEGV &&
        ffcc_lite_dispatch_access_violation(uintptr_t(pc), acc.exec ? 8 : acc.write ? 1 : 0, uintptr_t(addr)) ==
            EXCEPTION_CONTINUE_EXECUTION)
        return;
    if (sig != SIGSEGV || addr >= kNullLimit || pc < g_exe_lo || pc >= g_exe_hi) {
        crash(sig, si, uc, g_note[0] ? g_note : nullptr);
        return;
    }
    if (acc.exec || acc.write) {
        crash(sig, si, uc, acc.exec ? "execution at a null address (a call through a null function pointer)"
                                      : "a write through null is always a crash (FFCC_NULL_READS logs reads only)");
        return;
    }
    if (g_mode != NullMode::Log) {
        crash(sig, si, uc, nullptr);
        return;
    }
    const auto* ip = reinterpret_cast<const uint8_t*>(pc);
#if defined(__aarch64__)
    const Arm64Mem m = arm64_mem(*reinterpret_cast<const uint32_t*>(pc));
    const bool can = m.load;
    char form[64];
    std::snprintf(form, sizeof form, "%s%s to %c%d", m.load ? "load" : "not a load this handler knows", m.base >= 0 ? " with writeback" : "",
                  m.vec ? 'v' : 'x', m.rt[0]);
#else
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
    const bool can = reg >= 0;
    char form[64];
    if (can) std::snprintf(form, sizeof form, "map %d op %02x, moved %s", m.map, m.opcode, reg_name(reg));
    else std::snprintf(form, sizeof form, "%s", how == Locate::Ok ? "address register unusable" : locate_name(how));
#endif
    while (g_sites_lock.test_and_set(std::memory_order_acquire)) {}
    Site* s = nullptr;
    bool added = false;
    for (int i = 0; i < g_nsites; ++i)
        if (g_sites[i].pc == pc) s = &g_sites[i];
    if (!s && g_nsites < kMaxSites) {
        s = &g_sites[g_nsites++];
        std::memset(s, 0, sizeof *s);
        s->pc = pc;
        added = true;
    }
    if (s) {
        ++s->count;
        if (added) {
            s->first_addr = addr;
            std::memcpy(s->bytes, ip, sizeof s->bytes);
            s->decoded = can;
#if !defined(__aarch64__)
            if (can) s->approx = !pure_load(m) && m.reg == reg;
#endif
            std::snprintf(s->form, sizeof s->form, "%s", form);
            s->nframes = walk_here(s->frames, kSiteFrames, 2);
            char buf[1024];
            TextBuf t(buf, sizeof buf);
            if (can)
                t.printf("null read of 0x%llx at %016llx, continued with 0 (FFCC_NULL_READS=log, %s%s):\n",
                         (unsigned long long)addr, (unsigned long long)pc, s->form, s->approx ? ", approximate" : "");
            else
                t.printf("null read of 0x%llx at %016llx in a form the handler can't continue (%s): crashing\n",
                         (unsigned long long)addr, (unsigned long long)pc, s->form);
            for (int i = 0; i < s->nframes; ++i) frame_text(t, s->frames[i], i);
            err_write(t.p, t.n);
        }
    }
    g_sites_lock.clear(std::memory_order_release);
    if (!can) {
        std::snprintf(g_note, sizeof g_note, "null read in a form log mode can't continue: %s", form);
        crash(sig, si, uc, g_note);
        return;
    }
    ++g_null_reads;
#if defined(__aarch64__)
    if (!finish_load_as_zero(uc, m)) crash(sig, si, uc, "no vector registers in the signal frame");
#else
    st.pending = true;
    st.reg = reg;
    st.orig = uint64_t(g[kGreg[reg]]);
    st.moved = st.orig + delta;
    st.fault_addr = addr;
    st.pc = pc;
    g[kGreg[reg]] = greg_t(st.moved);
    g[REG_EFL] |= greg_t(0x100);   // trap after this one instruction
#endif
}

void on_abort(int sig, siginfo_t* si, void* vuc) {
    crash(sig, si, static_cast<ucontext_t*>(vuc), "abort() (std::terminate, assert, or an explicit abort)");
}

void read_build() {
    const auto* e = reinterpret_cast<const ElfW(Ehdr)*>(&__ehdr_start);
    const auto* p = reinterpret_cast<const ElfW(Phdr)*>(&__ehdr_start + e->e_phoff);
    for (int i = 0; i < e->e_phnum; ++i) {
        if (p[i].p_type != PT_NOTE) continue;
        const char* at = &__ehdr_start + (p[i].p_vaddr - p[0].p_vaddr + (p[0].p_type == PT_PHDR ? p[0].p_offset : 0));
        for (const char* end = at + p[i].p_memsz; at + sizeof(ElfW(Nhdr)) <= end;) {
            const auto* n = reinterpret_cast<const ElfW(Nhdr)*>(at);
            const char* name = at + sizeof *n;
            const auto* id = reinterpret_cast<const unsigned char*>(name + ((n->n_namesz + 3) & ~3u));
            if (n->n_type == NT_GNU_BUILD_ID && n->n_namesz == 4 && !std::memcmp(name, "GNU", 4)) {
                for (unsigned k = 0; k < n->n_descsz && k < 20; ++k) std::snprintf(g_build + 2 * k, 3, "%02x", id[k]);
                return;
            }
            at = reinterpret_cast<const char*>(id) + ((n->n_descsz + 3) & ~3u);
        }
    }
}

void copy_env(const char* name, char* dst, size_t cap) {
    const char* v = env(name);
    std::snprintf(dst, cap, "%s", v ? v : "");
}
void at_exit_handler() { write_null_json(); }
}  // namespace

static void start_watchdog();   // FFCC_WATCHDOG (below)

void install() {
    if (g_installed) return;
    g_installed = true;
    g_main_tid = pid_t(syscall(SYS_gettid));
    const char* mode = env("FFCC_NULL_READS");
    g_mode = (mode && std::strcmp(mode, "crash") == 0) ? NullMode::Crash : NullMode::Log;
    const char* plant = env("FFCC_PLANT");
    g_plant_null = plant && std::strcmp(plant, "null") == 0;
    copy_env("FFCC_CRASH_JSON", g_crash_json, sizeof g_crash_json);
    copy_env("FFCC_NULL_JSON", g_null_json, sizeof g_null_json);
    void* z = mmap(nullptr, kZeroBytes, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_zero = z == MAP_FAILED ? nullptr : static_cast<uint8_t*>(z);
    g_exe_lo = uintptr_t(&__ehdr_start);
    g_exe_hi = uintptr_t(&etext);
    read_build();
    thread_init();
    struct sigaction sa{};
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = on_fault;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGFPE, &sa, nullptr);
    sa.sa_sigaction = on_trap;
    sigaction(SIGTRAP, &sa, nullptr);
    sa.sa_sigaction = on_abort;
    sigaction(SIGABRT, &sa, nullptr);
    backtrace(reinterpret_cast<void**>(g_report), 1);   // loads libgcc's unwinder now, not in a handler
    std::atexit(at_exit_handler);
    start_watchdog();
}

// an alternate signal stack per thread that runs game code: the crash path after a stack overflow
void thread_init() {
    static thread_local bool done = false;
    if (done) return;
    done = true;
    const size_t sz = 256 * 1024;
    void* p = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return;
    stack_t ss{};
    ss.ss_sp = p;
    ss.ss_size = sz;
    sigaltstack(&ss, nullptr);
}

void set_crash_hook(void (*hook)()) { g_crash_hook = hook; }
NullMode null_mode() { return g_mode; }
bool plant_null() { return g_plant_null; }
int null_read_sites() { return g_nsites; }
long long null_read_count() { return g_null_reads.load(); }

void write_null_json() {
    if (!g_installed) return;
    while (g_sites_lock.test_and_set(std::memory_order_acquire)) {}
    write_null_json_now();
    g_sites_lock.clear(std::memory_order_release);
}

size_t stack_json(char* buf, size_t cap, int skip, int max_frames) {
    TextBuf j(buf, cap);
    static Frame frames[64];
    const int n = walk_here(frames, max_frames > 64 ? 64 : max_frames, skip + 1);
    j.raw("[");
    for (int i = 0; i < n; ++i) {
        if (i) j.raw(", ");
        frame_json(j, frames[i]);
    }
    j.raw("]");
    return j.n;
}

namespace {
std::atomic<long> g_heartbeat{0};

// The process's bytes read + written so far (/proc/self/io's rchar + wchar), the watchdog's second sign of life.
unsigned long long io_bytes() {
    unsigned long long sum = 0;
    // io: procfs, a few lines: small reads are fine (tools/port/lowio_scan.py)
    if (FILE* f = std::fopen("/proc/self/io", "r")) {
        char line[128];
        unsigned long long v = 0;
        while (std::fgets(line, sizeof line, f))
            if (std::sscanf(line, "rchar: %llu", &v) == 1 || std::sscanf(line, "wchar: %llu", &v) == 1) sum += v;
        std::fclose(f);
    }
    return sum;
}

// The process's major page faults so far (/proc/self/stat's majflt, field 12): the third sign of life, as
// port/debug/debug.cpp's hard faults: a page read in by a fault is in no process's rchar.
unsigned long long major_faults() {
    unsigned long long v = 0;
    // io: procfs, one line: a small read is fine (tools/port/lowio_scan.py)
    if (FILE* f = std::fopen("/proc/self/stat", "r")) {
        char line[1024];
        if (std::fgets(line, sizeof line, f)) {
            // after "pid (comm) ": state ppid pgrp session tty_nr tpgid flags minflt cminflt majflt
            if (const char* p = std::strrchr(line, ')')) {
                char st = 0;
                long long skip[7];
                std::sscanf(p + 1, " %c %lld %lld %lld %lld %lld %lld %lld %lld %llu", &st, &skip[0], &skip[1], &skip[2],
                            &skip[3], &skip[4], &skip[5], &skip[6], &skip[6], &v);
            }
        }
        std::fclose(f);
    }
    return v;
}

// The game thread in uninterruptible sleep ('D': a disk request or a page-in), as port/debug/debug.cpp's disk_wait
// starved, not hung
bool game_thread_on_disk() {
    char path[64];
    std::snprintf(path, sizeof path, "/proc/self/task/%d/stat", int(g_main_tid));
    bool d = false;
    // io: procfs, one line: a small read is fine (tools/port/lowio_scan.py)
    if (FILE* f = std::fopen(path, "r")) {
        char line[512];
        if (std::fgets(line, sizeof line, f))
            if (const char* p = std::strrchr(line, ')')) d = p[1] == ' ' && p[2] == 'D';
        std::fclose(f);
    }
    return d;
}

// Read before the thread starts: the main thread sets the options' variables meanwhile, and getenv beside a setenv
// can read a freed table (it crashed a session's start on Linux, 2026-12-24).
struct WatchdogSettings {
    long limit, cap_s;
    bool faults_off, disk_off;
};
WatchdogSettings g_watchdog;

void* watchdog_main(void*) {
    const long limit = g_watchdog.limit;
    // as port/debug/debug.cpp's: no progress (a row, alive()) for `limit` s while the process still reads
    // or writes 1 MiB a minute, or faults 6 pages a minute in, is a starved process, not a hung one: another window
    const unsigned long long io_min = (1ull << 20) * (unsigned long long)limit / 60 + 1;
    const unsigned long long faults_min = g_watchdog.faults_off ? ~0ull : 6ull * (unsigned long long)limit / 60 + 1;
    const long cap_s = g_watchdog.cap_s;
    const bool disk_off = g_watchdog.disk_off;
    long last = g_heartbeat.load();
    timespec since, row;
    clock_gettime(CLOCK_MONOTONIC, &since);
    row = since;
    unsigned long long io_mark = io_bytes(), fault_mark = major_faults();
    for (;;) {
        usleep(250000);
        const long now = g_heartbeat.load();
        timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (now != last) {
            last = now;
            since = row = t;
            io_mark = io_bytes();
            fault_mark = major_faults();
            continue;
        }
        if (t.tv_sec - since.tv_sec < limit) continue;
        const unsigned long long io = io_bytes(), faults = major_faults();
        if (io - io_mark >= io_min || faults - fault_mark >= faults_min) {
            char n[224];
            const int k = std::snprintf(n, sizeof n, "WATCHDOG: no trace row for %ld s, but %llu KiB read or written in "
                                        "the last %ld s (%llu pages faulted in): waiting\n", long(t.tv_sec - row.tv_sec),
                                        (io - io_mark) >> 10, limit, faults - fault_mark);
            err_write(n, size_t(k));
            since = t;
            io_mark = io;
            fault_mark = faults;
            continue;
        }
        if (!disk_off && game_thread_on_disk() && t.tv_sec - row.tv_sec < cap_s) {
            char n[160];
            const int k = std::snprintf(n, sizeof n, "WATCHDOG: no trace row for %ld s, but the game thread waits on the "
                                        "disk (state D): waiting\n", long(t.tv_sec - row.tv_sec));
            err_write(n, size_t(k));
            since = t;
            io_mark = io;
            fault_mark = faults;
            continue;
        }
        char b[256];
        const int k = std::snprintf(b, sizeof b, "WATCHDOG: no trace row for %ld s (heartbeat %ld); game thread %d "
                                    "(no stack walk on Linux)\n", long(t.tv_sec - row.tv_sec), now, int(g_main_tid));
        err_write(b, size_t(k));
        if (g_crash_hook) g_crash_hook();
        write_null_json();
        _exit(4);
    }
    return nullptr;
}
}  // namespace

// FFCC_WATCHDOG from install() (before the first row too)
static void start_watchdog() {
    if (const char* s = env("FFCC_WATCHDOG")) {
        const long sec = std::strtol(s, nullptr, 10);
        if (sec > 0) {
            const char* fz = env("FFCC_WATCHDOG_FAULTS");     // =0: page-ins not counted (the control)
            const char* cs = env("FFCC_WATCHDOG_CAP_S");      // the most a game thread on the disk is waited for (an hour)
            const char* dw = env("FFCC_WATCHDOG_DISKWAIT");   // =0: the control
            g_watchdog = {sec, cs ? std::strtol(cs, nullptr, 10) : 3600, fz && !std::strcmp(fz, "0"), dw && !std::strcmp(dw, "0")};
            pthread_t th;
            pthread_create(&th, nullptr, watchdog_main, nullptr);
            pthread_detach(th);
        }
    }
}

void heartbeat() { ++g_heartbeat; }
static void (*g_alive_hook)() = nullptr;
void set_alive_hook(void (*hook)()) { g_alive_hook = hook; }
void alive() {
    ++g_heartbeat;
    if (g_alive_hook) g_alive_hook();
}

// host counters, as port/debug/debug.cpp's (debug.h)
HostCounters host_counters() {
    HostCounters c;
    timespec t{};
    if (clock_gettime(CLOCK_REALTIME, &t) == 0) c.wall_ms = (unsigned long long)t.tv_sec * 1000ull + t.tv_nsec / 1000000;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0)
        c.thread_cpu_ms = (unsigned long long)t.tv_sec * 1000ull + t.tv_nsec / 1000000;
    rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) c.proc_faults = (unsigned long long)ru.ru_minflt + ru.ru_majflt;
    c.proc_io = io_bytes();
    // io: procfs, one line: a small read is fine (tools/port/lowio_scan.py)
    if (FILE* f = std::fopen("/proc/stat", "r")) {
        char line[256];
        unsigned long long v[8] = {};
        if (std::fgets(line, sizeof line, f) &&
            std::sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5],
                        &v[6], &v[7]) >= 4) {
            const unsigned long long hz = (unsigned long long)sysconf(_SC_CLK_TCK);
            unsigned long long total = 0;
            for (unsigned long long x : v) total += x;
            const unsigned long long idle = v[3] + v[4];   // idle + iowait
            if (hz) c.sys_total_ms = total * 1000ull / hz, c.sys_busy_ms = (total - idle) * 1000ull / hz;
        }
        std::fclose(f);
    }
    return c;
}

HostMemory host_memory() {
    HostMemory m;
    // io: procfs, a few lines: small reads are fine (tools/port/lowio_scan.py)
    if (FILE* f = std::fopen("/proc/meminfo", "r")) {
        char line[128];
        unsigned long long v = 0, total = 0, committed = 0, limit = 0;
        while (std::fgets(line, sizeof line, f)) {
            if (std::sscanf(line, "MemTotal: %llu", &v) == 1) total = v;
            else if (std::sscanf(line, "MemAvailable: %llu", &v) == 1) m.avail_mb = v >> 10;
            else if (std::sscanf(line, "Committed_AS: %llu", &v) == 1) committed = v;
            else if (std::sscanf(line, "CommitLimit: %llu", &v) == 1) limit = v;
        }
        std::fclose(f);
        m.commit_mb = committed >> 10;
        m.commit_limit_mb = limit >> 10;
        if (total) m.load_pct = unsigned(100 - (m.avail_mb << 10) * 100 / total);
    }
    m.hard_faults = major_faults();
    return m;
}

// the sampling profiler (port/debug/sampler.cpp: thread suspension and dbghelp) is Windows'
void sampler_start() {
    if (env("FFCC_SAMPLE")) err_write("[port] FFCC_SAMPLE: the sampler is Windows-only\n", 49);
}
void sampler_row(long long) {}
void sampler_finish() {}

}  // namespace ffcc::debug
#endif
