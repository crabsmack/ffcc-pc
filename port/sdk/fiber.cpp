// fiber.cpp: the context switch under the scheduler. Windows fibers (SwitchToFiber): the OS saves
// the non-volatile registers, the x64 SEH/unwind chain and the TEB stack limits, so debuggers,
// crash stack walks and C++ exceptions work across switches. Elsewhere: ucontext (compiled
// for the recorded Linux build, N1(e); not run in P1).
#include "internal.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

// The Linux build takes the Windows path too: port/compat/linux/win32_lite.cpp gives the
// fiber calls (a System V register switch) and the park below has a System V copy. the sim step
// (on by default) parks fibers; the ucontext path further down can't.
#if defined(_WIN32) || defined(__linux__)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#if defined(__aarch64__)
#include "../compat/linux/arm64_switch.h"
#endif

// Rollback: the park (the gba_park_switch, port/gba/native/runtime.cpp, the same
// routine under its own name): the leaving fiber pushes every callee-saved register (rbx, rbp, rdi,
// rsi, r12-r15, xmm6-15, MXCSR, the x87 control word) on its own stack, stores its stack pointer in
// *slot and calls SwitchToFiber on its side stack; resumed, it takes its stack pointer from *slot
// again. So a parked fiber is exactly [*slot, stack top), and a restore is a copy plus the slot.
// x64 Windows ABI: slot in rcx, the fiber to switch to in rdx, SwitchToFiber in r8, side top in r9.
extern "C" void port_rb_park_switch(uint64_t* slot, void* to, void(WINAPI* sw)(void*), void* side_top);
#if defined(__aarch64__)
FFCC_ARM64_PARK("port_rb_park_switch");   // the Android build
#elif defined(__linux__)
// System V: callee-saved rbx, rbp, r12-r15, MXCSR, the x87 control word; slot in rdi, the fiber in
// rsi, SwitchToFiber in rdx, the side stack's top in rcx (as port/gba/native/runtime.cpp's park)
__asm__(".text\n"
        ".globl port_rb_park_switch\n"
        ".p2align 4\n"
        "port_rb_park_switch:\n"
        "  pushq %rbp\n  pushq %rbx\n  pushq %r12\n  pushq %r13\n  pushq %r14\n  pushq %r15\n"
        "  subq $8, %rsp\n"
        "  stmxcsr (%rsp)\n  fnstcw 4(%rsp)\n"
        "  movq %rsp, (%rdi)\n"
        "  movq %rdi, %rbx\n"
        "  movq %rsi, %rdi\n"
        "  movq %rcx, %rsp\n"
        "  callq *%rdx\n"
        "  movq (%rbx), %rsp\n"
        "  ldmxcsr (%rsp)\n  fldcw 4(%rsp)\n"
        "  addq $8, %rsp\n"
        "  popq %r15\n  popq %r14\n  popq %r13\n  popq %r12\n  popq %rbx\n  popq %rbp\n"
        "  retq\n");
#else
__asm__(".text\n"
        ".globl port_rb_park_switch\n"
        ".p2align 4\n"
        "port_rb_park_switch:\n"
        "  pushq %rbp\n  pushq %rbx\n  pushq %rdi\n  pushq %rsi\n"
        "  pushq %r12\n  pushq %r13\n  pushq %r14\n  pushq %r15\n"
        "  subq $168, %rsp\n"
        "  movaps %xmm6, 0(%rsp)\n  movaps %xmm7, 16(%rsp)\n  movaps %xmm8, 32(%rsp)\n"
        "  movaps %xmm9, 48(%rsp)\n  movaps %xmm10, 64(%rsp)\n  movaps %xmm11, 80(%rsp)\n"
        "  movaps %xmm12, 96(%rsp)\n  movaps %xmm13, 112(%rsp)\n  movaps %xmm14, 128(%rsp)\n"
        "  movaps %xmm15, 144(%rsp)\n"
        "  stmxcsr 160(%rsp)\n  fnstcw 164(%rsp)\n"
        "  movq %rsp, (%rcx)\n"
        "  movq %rcx, %rbx\n"
        "  movq %rdx, %rcx\n"
        "  movq %r9, %rsp\n"
        "  subq $32, %rsp\n"
        "  callq *%r8\n"
        "  movq (%rbx), %rsp\n"
        "  ldmxcsr 160(%rsp)\n  fldcw 164(%rsp)\n"
        "  movaps 0(%rsp), %xmm6\n  movaps 16(%rsp), %xmm7\n  movaps 32(%rsp), %xmm8\n"
        "  movaps 48(%rsp), %xmm9\n  movaps 64(%rsp), %xmm10\n  movaps 80(%rsp), %xmm11\n"
        "  movaps 96(%rsp), %xmm12\n  movaps 112(%rsp), %xmm13\n  movaps 128(%rsp), %xmm14\n"
        "  movaps 144(%rsp), %xmm15\n"
        "  addq $168, %rsp\n"
        "  popq %r15\n  popq %r14\n  popq %r13\n  popq %r12\n"
        "  popq %rsi\n  popq %rdi\n  popq %rbx\n  popq %rbp\n"
        "  retq\n");
#endif

namespace port_sdk {

struct Fiber {
    void* handle;
    bool converted;  // the host thread's own fiber: never deleted
    void (*entry)(void*);
    void* arg;
    // the park mode (port_fiber_set_park_mode): the slot, the stack's top, run yet, an id
    uint64_t park_sp = 0;
    uintptr_t stack_top = 0;
    bool started = false;
    uint64_t id = 0;
    size_t commit = 0, reserve = 0;
    alignas(16) uint8_t side_stack[8192];
};

namespace {
bool s_park = false;
std::vector<Fiber*> s_live;        // creation order
uint64_t s_churn = 0, s_next_fid = 1;
Fiber* s_cur = nullptr;            // the running SDK fiber (park mode bookkeeping)
Fiber* s_parked_from = nullptr;    // the fiber that called port_fiber_park_to last
// ended fibers a rollback's snapshot may still name (port_fiber_rb_trim frees them); kept from the first save on
std::vector<Fiber*> s_dead;
bool s_keep_dead = false;

void live_add(Fiber* f) {
    f->id = s_next_fid++;
    s_live.push_back(f);
    ++s_churn;
}
void live_remove(Fiber* f) {
    for (size_t i = 0; i < s_live.size(); ++i)
        if (s_live[i] == f) {
            s_live.erase(s_live.begin() + long(i));
            break;
        }
    ++s_churn;
}
uintptr_t teb_stack_base() { return (uintptr_t) reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase; }
}  // namespace

static void WINAPI fiber_proc(void* p) {
    Fiber* f = static_cast<Fiber*>(p);
    f->stack_top = teb_stack_base();
    f->started = true;
    s_cur = f;
    f->entry(f->arg);
    die(PORT_EXIT_MISUSE, "fiber entry returned");  // the entry ends in OSExitThread
}

Fiber* fiber_convert_current() {
    Fiber* f = new Fiber{};
    f->converted = true;
    if (IsThreadAFiber()) {
        f->handle = GetCurrentFiber();
    } else {
        f->handle = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
        if (f->handle == nullptr) die(PORT_EXIT_MISUSE, "ConvertThreadToFiberEx failed (%lu)", GetLastError());
    }
    f->stack_top = teb_stack_base();
    f->started = true;
    s_cur = f;
    live_add(f);
    return f;
}

Fiber* fiber_create(size_t reserve, void (*entry)(void*), void* arg) {
    Fiber* f = new Fiber{};
    f->entry = entry;
    f->arg = arg;
    f->commit = reserve < 0x10000 ? reserve : 0x10000;
    f->reserve = reserve;
    f->handle = CreateFiberEx(f->commit, reserve, FIBER_FLAG_FLOAT_SWITCH, fiber_proc, f);
    if (f->handle == nullptr) die(PORT_EXIT_MISUSE, "CreateFiberEx(%zu) failed (%lu)", reserve, GetLastError());
    live_add(f);
    return f;
}

void fiber_switch(Fiber* from, Fiber* to) {
    if (!s_park || !from) {
        s_cur = to;
        SwitchToFiber(to->handle);
        s_cur = from;
        return;
    }
    s_cur = to;
    port_rb_park_switch(&from->park_sp, to->handle, &SwitchToFiber, from->side_stack + sizeof from->side_stack);
    s_cur = from;
}

void fiber_delete(Fiber* f) {
    if (!f) return;
    live_remove(f);
    if (s_keep_dead && !f->converted) {
        s_dead.push_back(f);
        return;
    }
    if (!f->converted) DeleteFiber(f->handle);
    delete f;
}

// The soft reset: no snapshot from before it can be restored (its thread records are gone).
void fiber_free_dead() {
    for (Fiber* f : s_dead) {
        DeleteFiber(f->handle);
        delete f;
    }
    s_dead.clear();
}

} // namespace port_sdk

extern "C" {
void port_fiber_set_park_mode(int on) { port_sdk::s_park = on != 0; }
int port_fiber_park_mode(void) { return port_sdk::s_park ? 1 : 0; }
size_t port_fiber_count(void) { return port_sdk::s_live.size(); }
int port_fiber_info(size_t i, uint64_t** park_slot, uintptr_t* stack_top, int* started, uint64_t* id) {
    if (i >= port_sdk::s_live.size()) return 0;
    port_sdk::Fiber* f = port_sdk::s_live[i];
    *park_slot = &f->park_sp;
    *stack_top = f->stack_top;
    *started = f->started ? 1 : 0;
    *id = f->id;
    return 1;
}
uint64_t port_fiber_churn(void) { return port_sdk::s_churn; }

// the fibers in a rollback's snapshot (port_sdk.h).
void* port_fiber_rb_ptr(size_t i) { return i < port_sdk::s_live.size() ? port_sdk::s_live[i] : nullptr; }
uint64_t port_fiber_rb_next_id(void) { return port_sdk::s_next_fid; }
size_t port_fiber_rb_dead(void) { return port_sdk::s_dead.size(); }
void port_fiber_rb_trim(void* const* keep, size_t n) {
    using namespace port_sdk;
    s_keep_dead = true;
    size_t left = 0;
    for (Fiber* f : s_dead) {
        if (std::find(keep, keep + n, static_cast<void*>(f)) != keep + n) {
            s_dead[left++] = f;
            continue;
        }
        DeleteFiber(f->handle);
        delete f;
    }
    s_dead.resize(left);
}
int port_fiber_rb_can_restore(void* const* fibers, const uint64_t* ids, const int* started, size_t n) {
    using namespace port_sdk;
    for (size_t i = 0; i < n; ++i) {
        Fiber* f = static_cast<Fiber*>(fibers[i]);   // looked up by address before it is read
        if (std::find(s_live.begin(), s_live.end(), f) == s_live.end() && std::find(s_dead.begin(), s_dead.end(), f) == s_dead.end())
            return 0;
        if (f->id != ids[i] || (started[i] && !f->started)) return 0;
        if (f->started && !started[i] && (f->converted || f->handle == GetCurrentFiber())) return 0;
    }
    return 1;
}
int port_fiber_rb_restore(void* const* fibers, const int* started, size_t n, uint64_t next_id) {
    using namespace port_sdk;
    int changed = 0;
    std::vector<Fiber*> live;
    for (size_t i = 0; i < n; ++i) {
        Fiber* f = static_cast<Fiber*>(fibers[i]);
        const auto d = std::find(s_dead.begin(), s_dead.end(), f);
        if (d != s_dead.end()) s_dead.erase(d), ++changed;   // ended since: it is parked again where it was
        if (f->started && !started[i]) {                     // first ran since: a new one that has not
            DeleteFiber(f->handle);
            f->handle = CreateFiberEx(f->commit, f->reserve, FIBER_FLAG_FLOAT_SWITCH, fiber_proc, f);
            if (f->handle == nullptr) die(PORT_EXIT_MISUSE, "CreateFiberEx(%zu) failed (%lu)", f->reserve, GetLastError());
            f->started = false;
            f->park_sp = 0;
            f->stack_top = 0;
            ++changed;
        }
        live.push_back(f);
    }
    for (Fiber* f : s_live)
        if (std::find(live.begin(), live.end(), f) == live.end()) s_dead.push_back(f), ++changed;   // created since
    s_live.swap(live);
    s_next_fid = next_id;
    return changed;
}
void port_fiber_park_to(void* to) {
    port_sdk::Fiber* from = port_sdk::s_cur;
    port_sdk::s_parked_from = from;
    port_rb_park_switch(&from->park_sp, to, &SwitchToFiber, from->side_stack + sizeof from->side_stack);
    port_sdk::s_cur = from;
}
void* port_fiber_handle_of_current(void) { return port_sdk::s_parked_from ? port_sdk::s_parked_from->handle : nullptr; }
uint64_t port_fiber_running_id(void) { return port_sdk::s_cur ? port_sdk::s_cur->id : 0; }
}

#else  // POSIX
#include <ucontext.h>

namespace port_sdk {

struct Fiber {
    ucontext_t ctx;
    void* stack;
    bool converted;
    void (*entry)(void*);
    void* arg;
};

static void fiber_tramp(unsigned hi, unsigned lo) {
    Fiber* f = reinterpret_cast<Fiber*>((static_cast<uintptr_t>(hi) << 32) | lo);
    f->entry(f->arg);
    die(PORT_EXIT_MISUSE, "fiber entry returned");
}

Fiber* fiber_convert_current() {
    Fiber* f = new Fiber{};
    f->converted = true;
    return f;
}

Fiber* fiber_create(size_t reserve, void (*entry)(void*), void* arg) {
    Fiber* f = new Fiber{};
    f->entry = entry;
    f->arg = arg;
    f->stack = std::malloc(reserve);
    getcontext(&f->ctx);
    f->ctx.uc_stack.ss_sp = f->stack;
    f->ctx.uc_stack.ss_size = reserve;
    f->ctx.uc_link = nullptr;
    uintptr_t p = reinterpret_cast<uintptr_t>(f);
    makecontext(&f->ctx, reinterpret_cast<void (*)()>(fiber_tramp), 2, unsigned(p >> 32), unsigned(p));
    return f;
}

void fiber_switch(Fiber* from, Fiber* to) { swapcontext(&from->ctx, &to->ctx); }

void fiber_delete(Fiber* f) {
    if (!f) return;
    std::free(f->stack);
    delete f;
}
void fiber_free_dead() {}

} // namespace port_sdk

// the park mode is Windows-only (the probe is an early measurement): inert here.
extern "C" {
void port_fiber_set_park_mode(int) {}
int port_fiber_park_mode(void) { return 0; }
size_t port_fiber_count(void) { return 0; }
int port_fiber_info(size_t, uint64_t**, uintptr_t*, int*, uint64_t*) { return 0; }
uint64_t port_fiber_churn(void) { return 0; }
void* port_fiber_rb_ptr(size_t) { return nullptr; }
uint64_t port_fiber_rb_next_id(void) { return 0; }
size_t port_fiber_rb_dead(void) { return 0; }
void port_fiber_rb_trim(void* const*, size_t) {}
int port_fiber_rb_can_restore(void* const*, const uint64_t*, const int*, size_t) { return 0; }
int port_fiber_rb_restore(void* const*, const int*, size_t, uint64_t) { return 0; }
void port_fiber_park_to(void*) {}
void* port_fiber_handle_of_current(void) { return nullptr; }
uint64_t port_fiber_running_id(void) { return 0; }
}
#endif
