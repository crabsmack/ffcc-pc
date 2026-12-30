// os_thread.cpp: the Dolphin SDK's single-core priority scheduler on cooperative fibers.
//
// The run queues, wait queues, suspend counts, effective priorities and the "who runs next" rule
// follow the SDK's own OSThread.c (decompiled in the pinned FFCC-Decomp, src/os/OSThread.c):
// 32 run queues (0 = highest), FIFO within a priority, wait queues ordered by priority (FIFO
// within one), OSWakeupThread readies every waiter, and every call that readies a thread of
// higher priority than the running one switches to it before returning (SelectThread(0) via
// __OSReschedule). What differs is only how a switch happens (a fiber switch instead of
// OSSaveContext/OSLoadContext) and when "interrupts" arrive: at defined points only (README).
#include "internal.h"

#include <algorithm>
#include <cstring>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace port_sdk {

port_sdk_stats g_stats{};
int64_t g_now = 0;
int64_t g_epoch = 0;
int64_t g_field_ticks = 675675;  // 40.5 MHz / 59.94 Hz = 40,500,000 * 1001 / 60,000
int64_t g_next_field = 675675;

namespace {

struct Rec {
    OSThread* thread = nullptr;
    Fiber* fiber = nullptr;
    void* (*func)(void*) = nullptr;
    void* param = nullptr;
    BOOL irq_enabled = TRUE;  // MSR[EE] is per-thread state on the PowerPC (saved in its context)
    bool is_main = false;
};

bool s_inited = false;
thread_local bool t_game_thread = false;

OSThreadQueue RunQueue[32];
OSThreadQueue ActiveQueue;
OSThread DefaultThread;
OSThread IdleThread;
u32 RunQueueBits = 0;
int RunQueueHint = 0;
s32 Reschedule = 0;
OSThread* Current = nullptr;
int s_irq_depth = 0;
BOOL s_irq_enabled = TRUE;

std::unordered_map<OSThread*, Rec*> s_recs;  // looked up by key only, never iterated
Rec* s_exec = nullptr;                        // the record whose fiber is executing
std::vector<Rec*> s_zombies;                  // terminated while running; reaped after the switch
size_t s_stack_reserve = 1u << 20;
uint32_t s_deadlock_limit = 36000;
port_sched_trace_fn s_trace = nullptr;

void DefaultSwitchThreadCallback(OSThread*, OSThread*) {}
OSSwitchThreadCallback SwitchThreadCallback = DefaultSwitchThreadCallback;

inline int cntlzw(u32 x) { return x == 0 ? 32 : __builtin_clz(x); }

// ---- the SDK's queue macros, as functions ------------------------------------------------------
void enqueue(OSThreadQueue* q, OSThread* t) {
    OSThread* prev = q->tail;
    if (prev == nullptr) q->head = t; else prev->link.next = t;
    t->link.prev = prev;
    t->link.next = nullptr;
    q->tail = t;
}

void dequeue(OSThreadQueue* q, OSThread* t) {
    OSThread* next = t->link.next;
    OSThread* prev = t->link.prev;
    if (next == nullptr) q->tail = prev; else next->link.prev = prev;
    if (prev == nullptr) q->head = next; else prev->link.next = next;
}

void enqueue_prio(OSThreadQueue* q, OSThread* t) {
    OSThread* next;
    for (next = q->head; next && next->priority <= t->priority; next = next->link.next) {}
    if (next == nullptr) {
        enqueue(q, t);
    } else {
        t->link.next = next;
        OSThread* prev = next->link.prev;
        next->link.prev = t;
        t->link.prev = prev;
        if (prev == nullptr) q->head = t; else prev->link.next = t;
    }
}

void dequeue_head(OSThreadQueue* q, OSThread* t) {
    OSThread* next = t->link.next;
    if (next == nullptr) q->tail = nullptr; else next->link.prev = nullptr;
    q->head = next;
}

void active_enqueue(OSThread* t) {
    OSThread* prev = ActiveQueue.tail;
    if (prev == nullptr) ActiveQueue.head = t; else prev->linkActive.next = t;
    t->linkActive.prev = prev;
    t->linkActive.next = nullptr;
    ActiveQueue.tail = t;
}

// Unlink by walking the list, so a struct the game memset while still listed can't corrupt it.
bool active_remove(OSThread* t) {
    OSThread* prev = nullptr;
    for (OSThread* a = ActiveQueue.head; a; prev = a, a = a->linkActive.next) {
        if (a != t) continue;
        OSThread* next = a->linkActive.next;
        if (prev) prev->linkActive.next = next; else ActiveQueue.head = next;
        if (next) next->linkActive.prev = prev; else ActiveQueue.tail = prev;
        return true;
    }
    return false;
}

bool is_active(OSThread* t) {
    if (t->state == 0) return false;
    for (OSThread* a = ActiveQueue.head; a; a = a->linkActive.next)
        if (a == t) return true;
    return false;
}

void SetRun(OSThread* t) {
    t->queue = &RunQueue[t->priority];
    enqueue(t->queue, t);
    RunQueueBits |= 1u << (OS_PRIORITY_MAX - t->priority);
    RunQueueHint = 1;
}

void UnsetRun(OSThread* t) {
    OSThreadQueue* q = t->queue;
    dequeue(q, t);
    if (!q->head) RunQueueBits &= ~(1u << (OS_PRIORITY_MAX - t->priority));
    t->queue = nullptr;
}

OSThread* SetEffectivePriority(OSThread* t, s32 priority) {
    switch (t->state) {
    case OS_THREAD_STATE_READY:
        UnsetRun(t);
        t->priority = priority;
        SetRun(t);
        break;
    case OS_THREAD_STATE_WAITING:
        dequeue(t->queue, t);
        t->priority = priority;
        enqueue_prio(t->queue, t);
        if (t->mutex) return t->mutex->thread;
        break;
    case OS_THREAD_STATE_RUNNING:
        RunQueueHint = 1;
        t->priority = priority;
        break;
    }
    return nullptr;
}

Rec* rec_of(OSThread* t) {
    auto it = s_recs.find(t);
    if (it == s_recs.end()) die(PORT_EXIT_MISUSE, "OS: thread %p was never created", (void*)t);
    return it->second;
}

void set_current(OSThread* t) {
    SwitchThreadCallback(Current, t);
    if (s_trace) s_trace(Current, t);
    Current = t;
}

void reap() {
    for (Rec* r : s_zombies) {
        if (r == s_exec) continue;  // cannot happen: a zombie never runs again
        if (!r->is_main) fiber_delete(r->fiber);
        r->fiber = nullptr;
    }
    s_zombies.clear();
}

void switched_in(Rec* self) {
    s_exec = self;
    s_irq_enabled = self->irq_enabled;
    reap();
}

// A terminated thread's fiber: deleted now, or after the switch away if it is the running one.
void retire_fiber(Rec* r) {
    if (r == s_exec) {
        s_zombies.push_back(r);
    } else {
        if (!r->is_main) fiber_delete(r->fiber);
        r->fiber = nullptr;
    }
}

void run_thread(OSThread* next) {
    Rec* to = rec_of(next);
    if (to == s_exec) return;
    if (to->fiber == nullptr) die(PORT_EXIT_MISUSE, "OS: thread %p has no fiber", (void*)next);
    Rec* self = s_exec;
    self->irq_enabled = s_irq_enabled;
    s_exec = to;
    g_stats.switches++;
    fiber_switch(self->fiber, to->fiber);
    switched_in(self);
}

void fiber_entry(void* arg) {
    Rec* self = static_cast<Rec*>(arg);
    switched_in(self);
    void* ret = self->func(self->param);
    OSExitThread(ret);
    die(PORT_EXIT_MISUSE, "OSExitThread returned (scheduler disabled at thread exit?)");
}

// Every thread blocked: the "hardware" moves time to the next event and fires it, until a
// handler readies a thread. Runs on the blocked thread's fiber, as the SDK's idle loop runs on
// its IdleContext.
void idle_loop() {
    set_current(nullptr);
    uint32_t steps = 0;
    while (RunQueueBits == 0) {
        int64_t t = g_next_field;
        int64_t fire;
        if (alarm_next(&fire) && fire < t) t = fire;
        if (t < g_now) t = g_now;
        g_stats.idle_steps++;
        port_vtime_advance(t - g_now);  // fires the event(s) at t; no reschedule (idle)
        if (s_deadlock_limit && ++steps >= s_deadlock_limit)
            die(PORT_EXIT_DEADLOCK, "OS: deadlock: every thread blocked for %u idle steps (vtime %lld)",
                steps, (long long)g_now);
    }
}

OSThread* SelectThread(int yield) {
    if (Reschedule > 0) return nullptr;
    if (s_irq_depth > 0) return nullptr;
    OSThread* cur = Current;
    if (cur && cur->state == OS_THREAD_STATE_RUNNING) {
        if (yield == 0 && cur->priority <= cntlzw(RunQueueBits)) return nullptr;
        cur->state = OS_THREAD_STATE_READY;
        SetRun(cur);
    }
    if (RunQueueBits == 0) idle_loop();
    RunQueueHint = 0;
    int priority = cntlzw(RunQueueBits);
    OSThreadQueue* q = &RunQueue[priority];
    OSThread* next = q->head;
    dequeue_head(q, next);
    if (!q->head) RunQueueBits &= ~(1u << (OS_PRIORITY_MAX - priority));
    next->queue = nullptr;
    next->state = OS_THREAD_STATE_RUNNING;
    set_current(next);
    run_thread(next);
    return next;
}

void init_thread_fields(OSThread* t, OSPriority priority, u16 attr) {
    t->attr = attr & 1u;
    t->base = priority;
    t->priority = priority;
    t->val = reinterpret_cast<void*>(intptr_t(-1));
    t->mutex = nullptr;
    OSInitThreadQueue(&t->queueJoin);
    t->queueMutex.head = t->queueMutex.tail = nullptr;
    t->error = 0;
    t->specific[0] = t->specific[1] = nullptr;
}

} // namespace

// ---- internals shared with the other files ---------------------------------------------------
void ensure_init() {
    if (!s_inited) port_sdk_init();
}

void check_game_thread(const char* fn) {
    if (!t_game_thread) die(PORT_EXIT_MISUSE, "%s called from a host thread that is not the game's", fn);
}

bool in_interrupt() { return s_irq_depth > 0; }

IrqScope::IrqScope() {
    ++s_irq_depth;
    saved_enabled = s_irq_enabled;
    s_irq_enabled = FALSE;
    ++Reschedule;
}

IrqScope::~IrqScope() {
    --Reschedule;
    s_irq_enabled = saved_enabled;
    --s_irq_depth;
}

s32 effective_priority(OSThread* t) {
    s32 priority = t->base;
    for (OSMutex* m = t->queueMutex.head; m; m = m->link.next) {
        OSThread* blocked = m->queue.head;
        if (blocked && blocked->priority < priority) priority = blocked->priority;
    }
    return priority;
}

void update_priority(OSThread* t) {
    while (t) {
        if (t->suspend > 0) break;
        s32 priority = effective_priority(t);
        if (t->priority == priority) break;
        t = SetEffectivePriority(t, priority);
    }
}

void promote_thread(OSThread* t, s32 priority) {
    while (t) {
        if (t->suspend > 0 || t->priority <= priority) break;
        t = SetEffectivePriority(t, priority);
    }
}

void reschedule() {
    if (RunQueueHint != 0) SelectThread(0);
}

} // namespace port_sdk

using namespace port_sdk;

// ---- the port API --------------------------------------------------------------------------
extern "C" {

void port_sdk_init(void) {
    if (s_inited) return;
    s_inited = true;
    t_game_thread = true;
    for (auto& q : RunQueue) OSInitThreadQueue(&q);
    OSInitThreadQueue(&ActiveQueue);
    std::memset(&DefaultThread, 0, sizeof DefaultThread);
    init_thread_fields(&DefaultThread, 16, 1);
    DefaultThread.state = OS_THREAD_STATE_RUNNING;
    DefaultThread.suspend = 0;
    Rec* r = new Rec;
    r->thread = &DefaultThread;
    r->fiber = fiber_convert_current();
    r->is_main = true;
    s_recs[&DefaultThread] = r;
    s_exec = r;
    active_enqueue(&DefaultThread);
    Current = &DefaultThread;
    g_stats.threads_created = 1;
    g_next_field = g_field_ticks;
}

}  // extern "C"

namespace {
std::vector<Rec*> s_reboot_old;   // the threads of the run before the soft reset
void (*s_reboot_entry)(void) = nullptr;

void reboot_fiber(void* arg) {
    Rec* self = static_cast<Rec*>(arg);
    s_exec = self;
    s_irq_enabled = TRUE;
    for (Rec* o : s_reboot_old) {
        fiber_delete(o->fiber);   // never the running one; a converted host fiber is only forgotten
        delete o;
    }
    s_reboot_old.clear();
    fiber_free_dead();   // no snapshot from before the reset is restored
    s_reboot_entry();
    die(PORT_EXIT_MISUSE, "the soft reset's entry returned");
}
}  // namespace

extern "C" {

// OSResetSystem's restart in-process: what the reboot leaves of the SDK's state. The
// hardware's completions and alarms are dropped (irq_reset waits for the host's DVD worker
// first), the VI's SDK state goes back to VIInit's, and the scheduler is made new with one thread,
// the default thread, on a fresh fiber that runs `entry` (port/main.cpp: MEM1, the game's image,
// OSInit, the game's main). Every other thread's fiber is deleted from there, the caller's
// included: this never returns. Virtual time and the field count go on (the hardware's).
void port_sdk_soft_reset(void (*entry)(void)) {
    PORT_ENTER("port_sdk_soft_reset");
    const uint32_t irqs = irq_reset();
    const uint32_t alarms = alarm_reset();
    vi_reset();
    reset_switch_reboot();
    logf("port_sdk_soft_reset: %u threads, %u alarms and %u host completions dropped (vtime %lld, field %u)",
         unsigned(s_recs.size()), alarms, irqs, (long long)g_now, g_fields);
    for (auto& kv : s_recs) s_reboot_old.push_back(kv.second);
    for (Rec* z : s_zombies)
        if (std::find(s_reboot_old.begin(), s_reboot_old.end(), z) == s_reboot_old.end()) s_reboot_old.push_back(z);
    s_recs.clear();
    s_zombies.clear();
    for (auto& q : RunQueue) OSInitThreadQueue(&q);
    OSInitThreadQueue(&ActiveQueue);
    RunQueueBits = 0;
    RunQueueHint = 0;
    Reschedule = 0;
    s_irq_depth = 0;
    SwitchThreadCallback = DefaultSwitchThreadCallback;
    std::memset(&IdleThread, 0, sizeof IdleThread);
    std::memset(&DefaultThread, 0, sizeof DefaultThread);
    init_thread_fields(&DefaultThread, 16, 1);
    DefaultThread.state = OS_THREAD_STATE_RUNNING;
    DefaultThread.suspend = 0;
    Rec* r = new Rec;
    r->thread = &DefaultThread;
    r->is_main = true;
    // the host main thread's stack was the exe's (1 MiB); the game's main gets 8 MiB here
    r->fiber = fiber_create(size_t(8) << 20, &reboot_fiber, r);
    s_recs[&DefaultThread] = r;
    active_enqueue(&DefaultThread);
    Current = &DefaultThread;
    s_reboot_entry = entry;
    Rec* self = s_exec;
    s_exec = r;
    g_stats.switches++;
    fiber_switch(self ? self->fiber : nullptr, r->fiber);
    die(PORT_EXIT_MISUSE, "port_sdk_soft_reset: switched back to a thread of the reset run");
}

// the records in a rollback's snapshot: (key, record, its bytes) per thread, then the zombies.
size_t port_os_rb_threads_save(uint8_t* out, size_t n) {
    static_assert(std::is_trivially_copyable_v<Rec>);
    const size_t one = 2 * sizeof(void*) + sizeof(Rec);
    const uint64_t head[2] = {s_recs.size(), s_zombies.size()};
    const size_t need = sizeof head + s_recs.size() * one + s_zombies.size() * sizeof(Rec*);
    if (!out || n < need) return need;
    std::memcpy(out, head, sizeof head), out += sizeof head;
    for (const auto& kv : s_recs) {
        std::memcpy(out, &kv.first, sizeof(void*)), out += sizeof(void*);
        std::memcpy(out, &kv.second, sizeof(void*)), out += sizeof(void*);
        std::memcpy(out, kv.second, sizeof(Rec)), out += sizeof(Rec);
    }
    if (!s_zombies.empty()) std::memcpy(out, s_zombies.data(), s_zombies.size() * sizeof(Rec*));
    return need;
}

void port_os_rb_threads_restore(const uint8_t* p, size_t n) {
    uint64_t head[2];
    if (n < sizeof head) die(PORT_EXIT_MISUSE, "port_os_rb_threads_restore: %zu bytes", n);
    std::memcpy(head, p, sizeof head), p += sizeof head;
    std::unordered_map<OSThread*, Rec*> was;
    for (uint64_t i = 0; i < head[0]; ++i) {
        OSThread* key;
        Rec* r;
        std::memcpy(&key, p, sizeof key), p += sizeof key;
        std::memcpy(&r, p, sizeof r), p += sizeof r;
        std::memcpy(static_cast<void*>(r), p, sizeof(Rec)), p += sizeof(Rec);
        was[key] = r;
    }
    for (const auto& kv : s_recs)   // a thread first created since: its record goes with it
        if (!was.count(kv.first)) delete kv.second;
    s_recs.swap(was);
    s_zombies.resize(size_t(head[1]));
    if (head[1]) std::memcpy(s_zombies.data(), p, size_t(head[1]) * sizeof(Rec*));
}

// A synchronous SDK call that sleeps on the console until its hardware is done (the card's
// __CARDSync): the calling thread sleeps until VI field boundary `field` has been handled, other
// threads run meanwhile. One sleeper at a time (the game's card calls are on one thread).
namespace {
OSThreadQueue s_field_sleepers{nullptr, nullptr};
OSAlarm s_field_alarm;
void wake_field_sleepers(OSAlarm*, OSContext*) { OSWakeupThread(&s_field_sleepers); }
}  // namespace

void port_sleep_until_field(uint32_t field) {
    PORT_ENTER("port_sleep_until_field");
    if (field <= g_fields) return;
    // boundary k happens at g_next_field + (k - g_fields - 1) fields; an alarm at the same tick
    // fires before the boundary (port_vtime_advance), so one tick after
    const int64_t t = g_next_field + int64_t(field - g_fields - 1) * g_field_ticks + 1;
    OSCreateAlarm(&s_field_alarm);
    BOOL e = OSDisableInterrupts();
    OSSetAbsAlarm(&s_field_alarm, g_epoch + t, wake_field_sleepers);
    while (g_fields < field) OSSleepThread(&s_field_sleepers);
    OSRestoreInterrupts(e);
}

void port_sdk_set_stack_size(size_t reserve_bytes) {
    s_stack_reserve = reserve_bytes < 0x10000 ? 0x10000 : reserve_bytes;
}

void port_sdk_set_deadlock_limit(uint32_t idle_steps) { s_deadlock_limit = idle_steps; }
void port_sched_set_trace(port_sched_trace_fn fn) { s_trace = fn; }
port_sdk_stats port_sdk_stats_get(void) {
    port_sdk_stats s = g_stats;
    s.irq_unsolicited = irq_unsolicited();
    return s;
}

int64_t port_virtual_ticks(void) { return g_epoch + g_now; }
int port_in_interrupt(void) { return s_irq_depth > 0 ? 1 : 0; }
int64_t port_vtime_since_boot(void) { return g_now; }
int64_t port_vtime_next_field(void) { return g_next_field; }
int64_t port_vi_field_ticks(void) { return g_field_ticks; }
void port_vtime_set_epoch(int64_t ticks) { g_epoch = ticks; }

void port_vi_set_field_ticks(int64_t ticks) {
    if (ticks <= 0) return;
    g_next_field = g_next_field - g_field_ticks + ticks;
    g_field_ticks = ticks;
}

// Moves time forward to g_now + ticks, firing every event due on the way in time order (an alarm
// before a field boundary at the same tick). From a thread (not idle, not a handler), after
// each event the threads it readied that outrank the caller run (then the caller continues).
void port_vtime_advance(int64_t ticks) {
    PORT_ENTER("port_vtime_advance");
    if (s_irq_depth > 0) die(PORT_EXIT_MISUSE, "port_vtime_advance inside an interrupt handler");
    int64_t target = g_now + (ticks > 0 ? ticks : 0);
    for (;;) {
        int64_t fire;
        bool alarm = alarm_next(&fire);
        if (alarm && fire <= target && fire <= g_next_field) {
            if (fire > g_now) g_now = fire;
            alarm_fire_head();
        } else if (g_next_field <= target) {
            g_now = g_next_field;
            g_next_field += g_field_ticks;
            vi_field_boundary();
        } else {
            break;
        }
        // as on the console: a thread the interrupt readied that outranks the caller runs now,
        // at the event's time, not after the whole advance (RedSound's threads, priority
        // 3-4, wake on the 5 ms AX interrupt during a load-replay stall of the main thread)
        if (Current != nullptr) reschedule();
    }
    g_now = target;
    if (Current != nullptr) reschedule();  // Current is null only inside the idle loop
}

// A thread spinning on a condition only another thread can change (JoyBus::Destroy's
// `while (m_threadRunningMask) {}`): on the console the spin lasts until the next interrupt
// readies that thread; here time jumps to the next event, it fires, and a higher-priority thread
// it readied runs. The spinner keeps its place (the SDK has no time slicing).
void port_spin_wait(void) {
    PORT_ENTER("port_spin_wait");
    int64_t t = g_next_field;
    int64_t fire;
    if (alarm_next(&fire) && fire < t) t = fire;
    port_vtime_advance(t > g_now ? t - g_now : 0);
}

// ---- OSThread.h ------------------------------------------------------------------------------
void OSInitThreadQueue(OSThreadQueue* queue) { queue->head = queue->tail = nullptr; }

OSThread* OSGetCurrentThread(void) {
    ensure_init();
    return Current;
}

BOOL OSIsThreadSuspended(OSThread* thread) { return thread->suspend > 0 ? TRUE : FALSE; }

BOOL OSIsThreadTerminated(OSThread* thread) {
    return (thread->state == OS_THREAD_STATE_MORIBUND || thread->state == 0) ? TRUE : FALSE;
}

s32 OSDisableScheduler(void) {
    BOOL e = OSDisableInterrupts();
    s32 count = Reschedule++;
    OSRestoreInterrupts(e);
    return count;
}

s32 OSEnableScheduler(void) {
    BOOL e = OSDisableInterrupts();
    s32 count = Reschedule--;
    OSRestoreInterrupts(e);
    return count;
}

void OSYieldThread(void) {
    PORT_ENTER("OSYieldThread");
    BOOL e = OSDisableInterrupts();
    SelectThread(1);
    OSRestoreInterrupts(e);
}

BOOL OSCreateThread(OSThread* thread, void* (*func)(void*), void* param, void* stack, u32 stackSize,
                    OSPriority priority, u16 attr) {
    PORT_ENTER("OSCreateThread");
    if (priority < OS_PRIORITY_MIN || priority > OS_PRIORITY_MAX) return FALSE;
    Rec* r;
    auto it = s_recs.find(thread);
    if (it != s_recs.end()) {
        r = it->second;
        if (r == s_exec || r->is_main) die(PORT_EXIT_MISUSE, "OSCreateThread on the running thread %p", (void*)thread);
        if (r->fiber) fiber_delete(r->fiber);
        r->fiber = nullptr;
    } else {
        r = new Rec;
        r->thread = thread;
        s_recs[thread] = r;
    }
    if (active_remove(thread)) logf("OSCreateThread(): thread %p is still active", (void*)thread);
    thread->state = OS_THREAD_STATE_READY;
    init_thread_fields(thread, priority, attr);
    thread->suspend = 1;
    thread->queue = nullptr;
    // The game's stack buffer: recorded (and its end marked, as the SDK does), not run on.
    thread->stackBase = static_cast<u8*>(stack);
    thread->stackEnd = static_cast<u8*>(stack) - stackSize;
    if (stack && stackSize >= sizeof(u32)) {
        u32 magic = kStackMagic;
        std::memcpy(thread->stackEnd, &magic, sizeof magic);
    }
    r->func = func;
    r->param = param;
    r->irq_enabled = TRUE;
    r->fiber = fiber_create(s_stack_reserve, fiber_entry, r);
    g_stats.threads_created++;
    if (stackSize > g_stats.max_game_stack) g_stats.max_game_stack = stackSize;
    if (g_stats.min_game_stack == 0 || stackSize < g_stats.min_game_stack) g_stats.min_game_stack = stackSize;
    BOOL e = OSDisableInterrupts();
    active_enqueue(thread);
    OSRestoreInterrupts(e);
    return TRUE;
}

void OSExitThread(void* val) {
    PORT_ENTER("OSExitThread");
    BOOL e = OSDisableInterrupts();
    OSThread* cur = Current;
    if (cur == nullptr || cur->state != OS_THREAD_STATE_RUNNING)
        die(PORT_EXIT_MISUSE, "OSExitThread(): current thread is not running");
    if (cur->attr & 1) {
        active_remove(cur);
        cur->state = 0;
    } else {
        cur->state = OS_THREAD_STATE_MORIBUND;
        cur->val = val;
    }
    retire_fiber(rec_of(cur));
    unlock_all_mutex(cur);
    OSWakeupThread(&cur->queueJoin);
    RunQueueHint = 1;
    if (RunQueueHint != 0) SelectThread(0);
    OSRestoreInterrupts(e);
}

void OSCancelThread(OSThread* thread) {
    PORT_ENTER("OSCancelThread");
    BOOL e = OSDisableInterrupts();
    switch (thread->state) {
    case OS_THREAD_STATE_READY:
        if (thread->suspend <= 0) UnsetRun(thread);
        break;
    case OS_THREAD_STATE_RUNNING:
        RunQueueHint = 1;
        break;
    case OS_THREAD_STATE_WAITING:
        dequeue(thread->queue, thread);
        thread->queue = nullptr;
        if (thread->suspend <= 0 && thread->mutex) update_priority(thread->mutex->thread);
        break;
    default:
        OSRestoreInterrupts(e);
        return;
    }
    if (thread->attr & 1) {
        active_remove(thread);
        thread->state = 0;
    } else {
        thread->state = OS_THREAD_STATE_MORIBUND;
    }
    retire_fiber(rec_of(thread));
    unlock_all_mutex(thread);
    OSWakeupThread(&thread->queueJoin);
    reschedule();
    OSRestoreInterrupts(e);
}

BOOL OSJoinThread(OSThread* thread, void** val) {
    PORT_ENTER("OSJoinThread");
    BOOL e = OSDisableInterrupts();
    if (!(thread->attr & 1) && thread->state != OS_THREAD_STATE_MORIBUND && thread->queueJoin.head == nullptr) {
        OSSleepThread(&thread->queueJoin);
        if (!is_active(thread)) {
            OSRestoreInterrupts(e);
            return FALSE;
        }
    }
    if (thread->state == OS_THREAD_STATE_MORIBUND) {
        if (val) *val = thread->val;
        active_remove(thread);
        thread->state = 0;
        OSRestoreInterrupts(e);
        return TRUE;
    }
    OSRestoreInterrupts(e);
    return FALSE;
}

void OSDetachThread(OSThread* thread) {
    PORT_ENTER("OSDetachThread");
    BOOL e = OSDisableInterrupts();
    thread->attr |= 1;
    if (thread->state == OS_THREAD_STATE_MORIBUND) {
        active_remove(thread);
        thread->state = 0;
    }
    OSWakeupThread(&thread->queueJoin);
    OSRestoreInterrupts(e);
}

s32 OSResumeThread(OSThread* thread) {
    PORT_ENTER("OSResumeThread");
    BOOL e = OSDisableInterrupts();
    s32 suspendCount = thread->suspend--;
    if (thread->suspend < 0) {
        thread->suspend = 0;
    } else if (thread->suspend == 0) {
        switch (thread->state) {
        case OS_THREAD_STATE_READY:
            thread->priority = effective_priority(thread);
            SetRun(thread);
            break;
        case OS_THREAD_STATE_WAITING:
            dequeue(thread->queue, thread);
            thread->priority = effective_priority(thread);
            enqueue_prio(thread->queue, thread);
            if (thread->mutex) update_priority(thread->mutex->thread);
            break;
        }
        reschedule();
    }
    OSRestoreInterrupts(e);
    return suspendCount;
}

s32 OSSuspendThread(OSThread* thread) {
    PORT_ENTER("OSSuspendThread");
    BOOL e = OSDisableInterrupts();
    s32 suspendCount = thread->suspend++;
    if (suspendCount == 0) {
        switch (thread->state) {
        case OS_THREAD_STATE_RUNNING:
            RunQueueHint = 1;
            thread->state = OS_THREAD_STATE_READY;
            break;
        case OS_THREAD_STATE_READY:
            UnsetRun(thread);
            break;
        case OS_THREAD_STATE_WAITING:
            dequeue(thread->queue, thread);
            thread->priority = 32;
            enqueue(thread->queue, thread);
            if (thread->mutex) update_priority(thread->mutex->thread);
            break;
        }
        reschedule();
    }
    OSRestoreInterrupts(e);
    return suspendCount;
}

void OSSleepThread(OSThreadQueue* queue) {
    PORT_ENTER("OSSleepThread");
    if (s_irq_depth > 0) die(PORT_EXIT_MISUSE, "OSSleepThread inside an interrupt handler");
    BOOL e = OSDisableInterrupts();
    OSThread* cur = Current;
    if (cur == nullptr || cur->state != OS_THREAD_STATE_RUNNING || cur->suspend > 0)
        die(PORT_EXIT_MISUSE, "OSSleepThread(): current thread is not running");
    cur->state = OS_THREAD_STATE_WAITING;
    cur->queue = queue;
    enqueue_prio(queue, cur);
    RunQueueHint = 1;
    reschedule();
    OSRestoreInterrupts(e);
}

void OSWakeupThread(OSThreadQueue* queue) {
    PORT_ENTER("OSWakeupThread");
    BOOL e = OSDisableInterrupts();
    while (queue->head) {
        OSThread* t = queue->head;
        dequeue_head(queue, t);
        t->state = OS_THREAD_STATE_READY;
        if (t->suspend <= 0) SetRun(t);
    }
    reschedule();
    OSRestoreInterrupts(e);
}

BOOL OSSetThreadPriority(OSThread* thread, OSPriority priority) {
    PORT_ENTER("OSSetThreadPriority");
    if (priority < OS_PRIORITY_MIN || priority > OS_PRIORITY_MAX) return FALSE;
    BOOL e = OSDisableInterrupts();
    if (thread->base != priority) {
        thread->base = priority;
        update_priority(thread);
        reschedule();
    }
    OSRestoreInterrupts(e);
    return TRUE;
}

s32 OSGetThreadPriority(OSThread* thread) { return thread->base; }

OSThread* OSSetIdleFunction(OSIdleFunction idleFunction, void* param, void* stack, u32 stackSize) {
    if (idleFunction) {
        if (IdleThread.state == 0) {
            OSCreateThread(&IdleThread, reinterpret_cast<void* (*)(void*)>(idleFunction), param, stack, stackSize,
                           OS_PRIORITY_MAX, 1);
            OSResumeThread(&IdleThread);
            return &IdleThread;
        }
    } else if (IdleThread.state != 0) {
        OSCancelThread(&IdleThread);
    }
    return nullptr;
}

OSThread* OSGetIdleFunction(void) { return IdleThread.state != 0 ? &IdleThread : nullptr; }

s32 OSCheckActiveThreads(void) {
    s32 n = 0;
    for (OSThread* a = ActiveQueue.head; a; a = a->linkActive.next) ++n;
    return n;
}

void OSClearStack(u8) {}  // the game's stack buffers are not run on (README)

void OSSetThreadSpecific(s32 index, void* ptr) {
    if (Current && index >= 0 && index < OS_THREAD_SPECIFIC_MAX) Current->specific[index] = ptr;
}

void* OSGetThreadSpecific(s32 index) {
    if (Current && index >= 0 && index < OS_THREAD_SPECIFIC_MAX) return Current->specific[index];
    return nullptr;
}

OSSwitchThreadCallback OSSetSwitchThreadCallback(OSSwitchThreadCallback callback) {
    BOOL e = OSDisableInterrupts();
    OSSwitchThreadCallback prev = SwitchThreadCallback;
    SwitchThreadCallback = callback ? callback : DefaultSwitchThreadCallback;
    OSRestoreInterrupts(e);
    return prev == DefaultSwitchThreadCallback ? nullptr : prev;
}

// ---- OSInterrupt.h: a per-thread flag, nothing else (interrupts arrive only at the
// defined delivery points, so a disabled section can never be interrupted anyway) ------------
BOOL OSDisableInterrupts(void) {
    BOOL prev = s_irq_enabled;
    s_irq_enabled = FALSE;
    return prev;
}

BOOL OSEnableInterrupts(void) {
    BOOL prev = s_irq_enabled;
    s_irq_enabled = TRUE;
    return prev;
}

BOOL OSRestoreInterrupts(BOOL level) {
    BOOL prev = s_irq_enabled;
    s_irq_enabled = level ? TRUE : FALSE;
    return prev;
}

} // extern "C"
