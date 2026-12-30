// os_sync.cpp: mutexes, condition variables, semaphores and message queues, with the SDK's
// semantics (FFCC-Decomp src/os/OSMutex.c, OSSemaphore.c, OSMessage.c): every wait is a loop
// around OSSleepThread on the object's queue, every release an OSWakeupThread of the whole
// queue, so the woken threads compete again by priority. Mutexes are recursive and lend their
// waiters' priority to the owner (__OSPromoteThread); a thread's exit or cancel frees its mutexes.
#include "internal.h"

namespace {

void mutex_enqueue(OSMutexQueue* q, OSMutex* m) {
    OSMutex* prev = q->tail;
    if (prev == nullptr) q->head = m; else prev->link.next = m;
    m->link.prev = prev;
    m->link.next = nullptr;
    q->tail = m;
}

void mutex_dequeue(OSMutexQueue* q, OSMutex* m) {
    OSMutex* next = m->link.next;
    OSMutex* prev = m->link.prev;
    if (next == nullptr) q->tail = prev; else next->link.prev = prev;
    if (prev == nullptr) q->head = next; else prev->link.next = next;
}

void mutex_dequeue_head(OSMutexQueue* q, OSMutex* m) {
    OSMutex* next = m->link.next;
    if (next == nullptr) q->tail = nullptr; else next->link.prev = nullptr;
    q->head = next;
}

} // namespace

namespace port_sdk {

void unlock_all_mutex(OSThread* t) {
    while (t->queueMutex.head) {
        OSMutex* m = t->queueMutex.head;
        mutex_dequeue_head(&t->queueMutex, m);
        m->count = 0;
        m->thread = nullptr;
        OSWakeupThread(&m->queue);
    }
}

} // namespace port_sdk

using namespace port_sdk;

extern "C" {

// ---- OSMutex.h -------------------------------------------------------------------------------
void OSInitMutex(OSMutex* mutex) {
    OSInitThreadQueue(&mutex->queue);
    mutex->thread = nullptr;
    mutex->count = 0;
}

void OSLockMutex(OSMutex* mutex) {
    PORT_ENTER("OSLockMutex");
    BOOL e = OSDisableInterrupts();
    OSThread* cur = OSGetCurrentThread();
    for (;;) {
        OSThread* owner = mutex->thread;
        if (owner == nullptr) {
            mutex->thread = cur;
            mutex->count++;
            mutex_enqueue(&cur->queueMutex, mutex);
            break;
        } else if (owner == cur) {
            mutex->count++;
            break;
        } else {
            cur->mutex = mutex;
            promote_thread(mutex->thread, cur->priority);
            OSSleepThread(&mutex->queue);
            cur->mutex = nullptr;
        }
    }
    OSRestoreInterrupts(e);
}

void OSUnlockMutex(OSMutex* mutex) {
    PORT_ENTER("OSUnlockMutex");
    BOOL e = OSDisableInterrupts();
    OSThread* cur = OSGetCurrentThread();
    if (mutex->thread == cur && --mutex->count == 0) {
        mutex_dequeue(&cur->queueMutex, mutex);
        mutex->thread = nullptr;
        if (cur->priority < cur->base) cur->priority = effective_priority(cur);
        OSWakeupThread(&mutex->queue);
    }
    OSRestoreInterrupts(e);
}

BOOL OSTryLockMutex(OSMutex* mutex) {
    PORT_ENTER("OSTryLockMutex");
    BOOL e = OSDisableInterrupts();
    OSThread* cur = OSGetCurrentThread();
    BOOL locked;
    if (mutex->thread == nullptr) {
        mutex->thread = cur;
        mutex->count++;
        mutex_enqueue(&cur->queueMutex, mutex);
        locked = TRUE;
    } else if (mutex->thread == cur) {
        mutex->count++;
        locked = TRUE;
    } else {
        locked = FALSE;
    }
    OSRestoreInterrupts(e);
    return locked;
}

void OSInitCond(OSCond* cond) { OSInitThreadQueue(&cond->queue); }

void OSWaitCond(OSCond* cond, OSMutex* mutex) {
    PORT_ENTER("OSWaitCond");
    BOOL e = OSDisableInterrupts();
    OSThread* cur = OSGetCurrentThread();
    if (mutex->thread == cur) {
        s32 count = mutex->count;
        mutex->count = 0;
        mutex_dequeue(&cur->queueMutex, mutex);
        mutex->thread = nullptr;
        if (cur->priority < cur->base) cur->priority = effective_priority(cur);
        OSDisableScheduler();
        OSWakeupThread(&mutex->queue);
        OSEnableScheduler();
        OSSleepThread(&cond->queue);
        OSLockMutex(mutex);
        mutex->count = count;
    }
    OSRestoreInterrupts(e);
}

void OSSignalCond(OSCond* cond) { OSWakeupThread(&cond->queue); }

// ---- OSSemaphore.h ---------------------------------------------------------------------------
void OSInitSemaphore(OSSemaphore* sem, s32 count) {
    BOOL e = OSDisableInterrupts();
    OSInitThreadQueue(&sem->queue);
    sem->count = count;
    OSRestoreInterrupts(e);
}

s32 OSWaitSemaphore(OSSemaphore* sem) {
    PORT_ENTER("OSWaitSemaphore");
    BOOL e = OSDisableInterrupts();
    s32 count;
    while ((count = sem->count) <= 0) OSSleepThread(&sem->queue);
    sem->count--;
    OSRestoreInterrupts(e);
    return count;
}

s32 OSTryWaitSemaphore(OSSemaphore* sem) {
    BOOL e = OSDisableInterrupts();
    s32 count = sem->count;
    if (sem->count > 0) sem->count--;
    OSRestoreInterrupts(e);
    return count;
}

s32 OSSignalSemaphore(OSSemaphore* sem) {
    PORT_ENTER("OSSignalSemaphore");
    BOOL e = OSDisableInterrupts();
    s32 count = sem->count;
    sem->count++;
    OSWakeupThread(&sem->queue);
    OSRestoreInterrupts(e);
    return count;
}

s32 OSGetSemaphoreCount(OSSemaphore* sem) { return sem->count; }

// ---- OSMessage.h (messages are pointer-sized on x64: OSMessage is void*) ---------------------
void OSInitMessageQueue(OSMessageQueue* mq, OSMessage* msgArray, s32 msgCount) {
    OSInitThreadQueue(&mq->queueSend);
    OSInitThreadQueue(&mq->queueReceive);
    mq->msgArray = msgArray;
    mq->msgCount = msgCount;
    mq->firstIndex = 0;
    mq->usedCount = 0;
}

BOOL OSSendMessage(OSMessageQueue* mq, OSMessage msg, s32 flags) {
    PORT_ENTER("OSSendMessage");
    BOOL e = OSDisableInterrupts();
    while (mq->msgCount <= mq->usedCount) {
        if (!(flags & OS_MESSAGE_BLOCK)) {
            OSRestoreInterrupts(e);
            return FALSE;
        }
        OSSleepThread(&mq->queueSend);
    }
    s32 last = (mq->firstIndex + mq->usedCount) % mq->msgCount;
    mq->msgArray[last] = msg;
    mq->usedCount++;
    OSWakeupThread(&mq->queueReceive);
    OSRestoreInterrupts(e);
    return TRUE;
}

BOOL OSReceiveMessage(OSMessageQueue* mq, OSMessage* msg, s32 flags) {
    PORT_ENTER("OSReceiveMessage");
    BOOL e = OSDisableInterrupts();
    while (mq->usedCount == 0) {
        if (!(flags & OS_MESSAGE_BLOCK)) {
            OSRestoreInterrupts(e);
            return FALSE;
        }
        OSSleepThread(&mq->queueReceive);
    }
    if (msg != nullptr) *msg = mq->msgArray[mq->firstIndex];
    mq->firstIndex = (mq->firstIndex + 1) % mq->msgCount;
    mq->usedCount--;
    OSWakeupThread(&mq->queueSend);
    OSRestoreInterrupts(e);
    return TRUE;
}

BOOL OSJamMessage(OSMessageQueue* mq, OSMessage msg, s32 flags) {
    PORT_ENTER("OSJamMessage");
    BOOL e = OSDisableInterrupts();
    while (mq->msgCount <= mq->usedCount) {
        if (!(flags & OS_MESSAGE_BLOCK)) {
            OSRestoreInterrupts(e);
            return FALSE;
        }
        OSSleepThread(&mq->queueSend);
    }
    mq->firstIndex = (mq->firstIndex + mq->msgCount - 1) % mq->msgCount;
    mq->msgArray[mq->firstIndex] = msg;
    mq->usedCount++;
    OSWakeupThread(&mq->queueReceive);
    OSRestoreInterrupts(e);
    return TRUE;
}

} // extern "C"
