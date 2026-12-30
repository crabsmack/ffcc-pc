// irq.cpp: host events (Aurora's DVD worker) enter the game as interrupts at field boundaries.
//
// Determinism: an asynchronous host operation is announced on the game side when it is
// issued (port_irq_expect: an id in issue order and a release field); its completion, posted
// from any host thread (port_irq_post), is delivered at the field boundary its release names,
// in id order, and the game thread *waits for the host* there if the completion has not been
// posted yet. Nothing about the host's speed reaches the game; only game-side order, the field
// count, and the release fields the port chooses (default: the next field after issue;
// load-latency replay: the row Dolphin completed it) decide when a callback runs.
#include "internal.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>

namespace {

struct Pending {
    uint32_t release;
    bool posted;
    port_irq_fn fn;
    void* arg;
};

struct Item {
    port_irq_fn fn;
    void* arg;
};

std::mutex s_mu;
std::condition_variable s_cv;
std::map<uint32_t, Pending> s_pending;  // id -> state; ordered, so delivery is in issue order
std::deque<Item> s_unsolicited;
uint32_t s_next_id = 1;
uint64_t s_unsolicited_count = 0;  // guarded by s_mu

} // namespace

namespace port_sdk {

uint32_t g_fields = 0;  // field boundaries since boot (vi.cpp reads it)

uint64_t irq_unsolicited() {
    std::lock_guard<std::mutex> lk(s_mu);
    return s_unsolicited_count;
}

void irq_deliver(uint32_t field) {
    Item due[64];
    for (;;) {
        size_t n = 0;
        bool more = false;
        {
            std::unique_lock<std::mutex> lk(s_mu);
            for (auto it = s_pending.begin(); it != s_pending.end();) {
                if (it->second.release > field) { ++it; continue; }
                if (!it->second.posted) {
                    g_stats.irq_waits++;
                    auto t0 = std::chrono::steady_clock::now();
                    while (!it->second.posted) {
                        if (s_cv.wait_for(lk, std::chrono::seconds(5)) == std::cv_status::timeout)
                            logf("port_irq: field %u still waiting for host completion %u (%.0f s)", field, it->first,
                                 std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
                    }
                }
                if (n == 64) { more = true; break; }
                static const bool s_log = std::getenv("FFCC_IRQ_LOG") != nullptr;   // a diagnostic
                if (s_log) std::fprintf(stderr, "[irq] field %u deliver %u (release %u)\n", field, it->first, it->second.release);
                due[n++] = Item{it->second.fn, it->second.arg};
                it = s_pending.erase(it);
            }
            if (!more) {
                while (!s_unsolicited.empty() && n < 64) {
                    due[n++] = s_unsolicited.front();
                    s_unsolicited.pop_front();
                }
                more = !s_unsolicited.empty();
            }
        }
        for (size_t i = 0; i < n; ++i) {
            g_stats.irq_delivered++;
            IrqScope irq;
            if (due[i].fn) due[i].fn(due[i].arg);
        }
        if (!more) break;
    }
}

// The soft reset (os_thread.cpp): every completion the host still owes is waited for (its worker
// must be done with the game's buffer before the reboot re-makes MEM1), then all are dropped
// undelivered, as the reboot's DVDInit forgets the console's. Returns how many were dropped.
uint32_t irq_reset() {
    std::unique_lock<std::mutex> lk(s_mu);
    for (auto& kv : s_pending)
        while (!kv.second.posted) s_cv.wait_for(lk, std::chrono::seconds(5));
    const uint32_t n = uint32_t(s_pending.size() + s_unsolicited.size());
    s_pending.clear();
    s_unsolicited.clear();
    return n;
}

} // namespace port_sdk

using namespace port_sdk;

extern "C" {

uint32_t port_irq_expect(uint32_t release_field) {
    PORT_ENTER("port_irq_expect");
    if (release_field == 0) release_field = g_fields + 1;
    std::lock_guard<std::mutex> lk(s_mu);
    uint32_t id = s_next_id++;
    s_pending[id] = Pending{release_field, false, nullptr, nullptr};
    return id;
}

void port_irq_set_release(uint32_t id, uint32_t release_field) {
    std::lock_guard<std::mutex> lk(s_mu);
    auto it = s_pending.find(id);
    if (it != s_pending.end()) it->second.release = release_field;
}

int port_irq_deliver_now(uint32_t id) {
    PORT_ENTER("port_irq_deliver_now");
    Item item{};
    {
        std::unique_lock<std::mutex> lk(s_mu);
        auto it = s_pending.find(id);
        if (it == s_pending.end()) return 0;
        if (!it->second.posted) {
            g_stats.irq_waits++;
            while (!it->second.posted) s_cv.wait_for(lk, std::chrono::seconds(5));
        }
        item = Item{it->second.fn, it->second.arg};
        s_pending.erase(it);
    }
    g_stats.irq_delivered++;
    IrqScope irq;
    if (item.fn) item.fn(item.arg);
    return 1;
}

// Rollback (port/p6/rb.cpp): the probe's explicit view of this file's state
void port_irq_rb_get(uint32_t* fields, uint32_t* next_id) {
    std::lock_guard<std::mutex> lk(s_mu);
    *fields = g_fields;
    *next_id = s_next_id;
}

void port_irq_rb_set(uint32_t fields, uint32_t next_id) {
    std::lock_guard<std::mutex> lk(s_mu);
    g_fields = fields;
    s_next_id = next_id;
}

int port_irq_rb_pending(void) {
    std::lock_guard<std::mutex> lk(s_mu);
    return (s_pending.empty() && s_unsolicited.empty()) ? 0 : 1;
}

uint32_t port_irq_rb_quiesce(void) { return irq_reset(); }

// the owed completions as entries (a snapshot holds them; a restore re-arms them)
size_t port_irq_rb_owed(port_irq_owed* out, size_t cap, size_t* unsolicited) {
    std::lock_guard<std::mutex> lk(s_mu);
    size_t n = 0;
    for (auto& [id, p] : s_pending) {
        if (out && n < cap) out[n] = port_irq_owed{id, p.release, p.posted ? 1 : 0, p.fn, p.arg};
        ++n;
    }
    if (unsolicited) *unsolicited = s_unsolicited.size();
    return n;
}

size_t port_irq_rb_take(port_irq_owed* out, size_t cap) {
    std::lock_guard<std::mutex> lk(s_mu);
    size_t n = 0;
    for (auto& [id, p] : s_pending) {
        if (out && n < cap) out[n] = port_irq_owed{id, p.release, p.posted ? 1 : 0, p.fn, p.arg};
        ++n;
    }
    for (auto& u : s_unsolicited) {   // id 0: delivered by no id
        if (out && n < cap) out[n] = port_irq_owed{0, 0, 1, u.fn, u.arg};
        ++n;
    }
    s_pending.clear();
    s_unsolicited.clear();
    return n;
}

void port_irq_rb_import(const port_irq_owed* e) {
    std::lock_guard<std::mutex> lk(s_mu);
    s_pending[e->id] = Pending{e->release, e->posted != 0, e->fn, e->arg};
}

void port_irq_post(uint32_t id, port_irq_fn fn, void* arg) {
    {
        std::lock_guard<std::mutex> lk(s_mu);
        auto it = id ? s_pending.find(id) : s_pending.end();
        if (it != s_pending.end() && !it->second.posted) {
            it->second.posted = true;
            it->second.fn = fn;
            it->second.arg = arg;
        } else {
            s_unsolicited.push_back(Item{fn, arg});
            s_unsolicited_count++;
        }
    }
    s_cv.notify_all();
}

} // extern "C"
