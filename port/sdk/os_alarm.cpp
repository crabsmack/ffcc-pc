// os_alarm.cpp: alarms on the virtual timebase. The queue (sorted by fire time, FIFO among equal
// times), periodic re-arming and tag cancellation follow the SDK (FFCC-Decomp src/os/OSAlarm.c);
// the decrementer exception becomes "the head alarm is due when virtual time reaches it", which
// happens in the idle loop or in port_vtime_advance (os_thread.cpp). A handler runs in interrupt
// context: the scheduler is disabled, and a thread it resumes runs after it returns.
#include "internal.h"

namespace {

struct AlarmQueue {
    OSAlarm* head;
    OSAlarm* tail;
} Queue{nullptr, nullptr};

OSContext s_irq_context{};  // what a handler gets as its "interrupted context"

inline int64_t system_time() { return port_sdk::g_now; }
inline int64_t time_to_system(OSTime t) { return t - port_sdk::g_epoch; }

// `now` is the time the SDK would read: a periodic alarm re-armed by its own expiry sees a time just
// past its fire time (the handler runs after the decrementer instant), so it moves one period on.
void InsertAlarm(OSAlarm* alarm, OSTime fire, OSAlarmHandler handler, OSTime now = system_time()) {
    if (0 < alarm->period) {
        fire = alarm->start;
        if (alarm->start < now) fire += alarm->period * ((now - alarm->start) / alarm->period + 1);
    }
    alarm->handler = handler;
    alarm->fire = fire;
    for (OSAlarm* next = Queue.head; next; next = next->next) {
        if (next->fire <= fire) continue;
        alarm->prev = next->prev;
        next->prev = alarm;
        alarm->next = next;
        OSAlarm* prev = alarm->prev;
        if (prev) prev->next = alarm; else Queue.head = alarm;
        return;
    }
    alarm->next = nullptr;
    OSAlarm* prev = Queue.tail;
    Queue.tail = alarm;
    alarm->prev = prev;
    if (prev) prev->next = alarm; else Queue.head = Queue.tail = alarm;
}

} // namespace

namespace port_sdk {

bool alarm_next(int64_t* fire) {
    if (!Queue.head) return false;
    *fire = Queue.head->fire;
    return true;
}

void alarm_fire_head() {
    OSAlarm* alarm = Queue.head;
    if (!alarm) return;
    OSAlarm* next = alarm->next;
    Queue.head = next;
    if (next == nullptr) Queue.tail = nullptr; else next->prev = nullptr;
    OSAlarmHandler handler = alarm->handler;
    alarm->handler = nullptr;
    if (0 < alarm->period) InsertAlarm(alarm, 0, handler, system_time() + 1);
    g_stats.alarms_fired++;
    IrqScope irq;
    handler(alarm, &s_irq_context);
}

// The soft reset: the queue forgets every alarm (their OSAlarm structs are game memory the reboot
// re-makes; the SDK's queue head is DOL .bss). Returns how many were armed.
uint32_t alarm_reset() {
    uint32_t n = 0;
    for (OSAlarm* a = Queue.head; a; a = a->next) ++n;
    Queue.head = Queue.tail = nullptr;
    return n;
}

} // namespace port_sdk

using namespace port_sdk;

extern "C" {

BOOL OSCheckAlarmQueue(void) {
    for (OSAlarm* a = Queue.head; a; a = a->next) {
        if (a->next && a->next->prev != a) return FALSE;
        if (a->next && a->next->fire < a->fire) return FALSE;
        if (!a->handler) return FALSE;
    }
    return TRUE;
}

void OSInitAlarm(void) {}  // the queue is static; nothing to install

void OSCreateAlarm(OSAlarm* alarm) {
    alarm->handler = nullptr;
    alarm->tag = 0;
}

void OSSetAlarm(OSAlarm* alarm, OSTime tick, OSAlarmHandler handler) {
    PORT_ENTER("OSSetAlarm");
    BOOL e = OSDisableInterrupts();
    alarm->period = 0;
    InsertAlarm(alarm, system_time() + tick, handler);
    OSRestoreInterrupts(e);
}

void OSSetAbsAlarm(OSAlarm* alarm, OSTime time, OSAlarmHandler handler) {
    PORT_ENTER("OSSetAbsAlarm");
    BOOL e = OSDisableInterrupts();
    alarm->period = 0;
    InsertAlarm(alarm, time_to_system(time), handler);
    OSRestoreInterrupts(e);
}

void OSSetPeriodicAlarm(OSAlarm* alarm, OSTime start, OSTime period, OSAlarmHandler handler) {
    PORT_ENTER("OSSetPeriodicAlarm");
    BOOL e = OSDisableInterrupts();
    alarm->period = period;
    alarm->start = time_to_system(start);
    InsertAlarm(alarm, 0, handler);
    OSRestoreInterrupts(e);
}

void OSCancelAlarm(OSAlarm* alarm) {
    BOOL e = OSDisableInterrupts();
    if (alarm->handler == nullptr) {
        OSRestoreInterrupts(e);
        return;
    }
    OSAlarm* next = alarm->next;
    if (next == nullptr) Queue.tail = alarm->prev; else next->prev = alarm->prev;
    if (alarm->prev) alarm->prev->next = next; else Queue.head = next;
    alarm->handler = nullptr;
    OSRestoreInterrupts(e);
}

// port_sdk.h: a queued one-shot alarm delivered now, before its time, in interrupt context as alarm_fire_head
// does, then the threads it readied that outrank the caller run (port_vtime_advance's rule). Virtual time does
// not move. The sound replay's AX tick that the oracle ran before a game call in a frame's second field
// (port/audio/snd_replay.cpp): the port's frame reaches that call in its first field.
int port_alarm_fire_early(OSAlarm* alarm) {
    PORT_ENTER("port_alarm_fire_early");
    if (in_interrupt()) return 0;
    BOOL e = OSDisableInterrupts();
    OSAlarmHandler handler = alarm->handler;
    if (handler == nullptr || alarm->period > 0) {
        OSRestoreInterrupts(e);
        return 0;
    }
    OSCancelAlarm(alarm);
    OSRestoreInterrupts(e);
    g_stats.alarms_fired++;
    {
        IrqScope irq;
        handler(alarm, &s_irq_context);
    }
    if (OSGetCurrentThread() != nullptr) reschedule();
    return 1;
}

void OSSetAlarmTag(OSAlarm* alarm, u32 tag) { alarm->tag = tag; }

void OSCancelAlarms(u32 tag) {
    if (tag == 0) return;
    BOOL e = OSDisableInterrupts();
    OSAlarm* alarm = Queue.head;
    OSAlarm* next = alarm ? alarm->next : nullptr;
    while (alarm) {
        if (alarm->tag == tag) OSCancelAlarm(alarm);
        alarm = next;
        next = alarm ? alarm->next : nullptr;
    }
    OSRestoreInterrupts(e);
}

} // extern "C"
