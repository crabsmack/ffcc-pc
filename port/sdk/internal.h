// internal.h: shared state of the port's SDK layer (port/sdk/). Not for the game.
#pragma once

#include <dolphin/os.h>
#include <dolphin/vi.h>

#include <cstdarg>
#include <cstddef>
#include <cstdint>

#include "port_sdk.h"

namespace port_sdk {

// ---- fibers (fiber.cpp): Windows fibers; ucontext elsewhere -----------------------------------
struct Fiber;
Fiber* fiber_convert_current();                                   // the calling host thread
Fiber* fiber_create(size_t reserve, void (*entry)(void*), void* arg);
void fiber_switch(Fiber* from, Fiber* to);                         // returns when switched back
void fiber_free_dead();                                             // the soft reset: every kept ended fiber
void fiber_delete(Fiber* f);                                       // never the running fiber

// ---- process-level helpers (os_misc.cpp) ------------------------------------------------------
void log_line(const char* text, size_t len);
void logf(const char* fmt, ...);
[[noreturn]] void die(int code, const char* fmt, ...);

// ---- scheduler (os_thread.cpp) ----------------------------------------------------------------
void ensure_init();
void check_game_thread(const char* fn);   // PORT_EXIT_MISUSE from any other host thread
s32 effective_priority(OSThread* t);      // __OSGetEffectivePriority
void promote_thread(OSThread* t, s32 prio); // __OSPromoteThread
void update_priority(OSThread* t);        // UpdatePriority
void reschedule();                         // __OSReschedule
bool in_interrupt();
extern port_sdk_stats g_stats;

// Interrupt context: the scheduler is disabled and interrupts are off while a handler runs; a
// thread a handler readies runs after the handler returns (the caller reschedules).
struct IrqScope {
    IrqScope();
    ~IrqScope();
    BOOL saved_enabled;
};

// ---- mutexes (os_sync.cpp) --------------------------------------------------------------------
void unlock_all_mutex(OSThread* t);       // __OSUnlockAllMutex

// ---- virtual time and events (os_thread.cpp / os_alarm.cpp / vi.cpp) --------------------------
extern int64_t g_now;          // virtual ticks since boot
extern int64_t g_epoch;        // added by port_virtual_ticks
extern int64_t g_field_ticks;  // ticks per VI field
extern int64_t g_next_field;   // virtual time of the next field boundary

bool alarm_next(int64_t* fire);           // earliest armed alarm
void alarm_fire_head();                   // pops and runs it (interrupt context inside)
void vi_field_boundary();                 // host irqs then the VI retrace (interrupt context)
void irq_deliver(uint32_t field);         // host completions released at `field`
uint64_t irq_unsolicited();
extern uint32_t g_fields;                 // field boundaries since boot

// ---- the soft reset (os_thread.cpp's port_sdk_soft_reset) ------------------------------------
uint32_t irq_reset();                     // waits for the host's owed completions, drops all
uint32_t alarm_reset();                   // empties the alarm queue
void vi_reset();                          // the SDK's VI state back to VIInit's
void reset_switch_reboot();               // OSResetSW's statics cleared; OSGetResetCode 0x80000000

constexpr u32 kStackMagic = OS_THREAD_STACK_MAGIC;

} // namespace port_sdk

#define PORT_ENTER(name) (::port_sdk::ensure_init(), ::port_sdk::check_game_thread(name))
