// aurora_bridge.cpp: Aurora's DVD completions and VIInit routed into the port's SDK layer.
//
// DVD (Aurora patch 0003): Aurora calls submit on the issuing (game) thread for every asynchronous
// command in issue order; the bridge announces it with port_irq_expect (an id and a release
// field). Aurora's worker, or the call itself for a command that completes at once, calls
// complete with a delivery closure; the bridge posts it with port_irq_post, so it runs on the
// game's thread at the field boundary its release names, in id order, in interrupt context
// (port/sdk/irq.cpp). The closure sets the command block's state and calls the game's callback:
// CFile::CheckQueue (file.cpp:619) sees DVD_STATE_BUSY until that boundary, whatever the host's
// speed. Replay moves a release with port_irq_set_release or the release policy.
//
// VI (Aurora patch 0004): VIInit calls port_vi_init (the SDK's VIInit zeroes the retrace count).
#include "aurora_bridge.h"

#include <aurora/dvd.h>
#include <aurora/vi.h>

#include "internal.h"

#include <atomic>
#include <cstring>
#include <vector>

#include "../p6/rb_section.h"

namespace {

std::atomic<uint32_t> s_submitted{0};
std::atomic<uint32_t> s_host_done{0};
std::atomic<uint32_t> s_delivered{0};
std::atomic<uint32_t> s_last_id{0};
port_dvd_release_fn s_policy = nullptr;  // game thread only
void* s_policy_user = nullptr;
std::vector<uint32_t> s_ids;  // seq -> port_irq id (game thread only)

struct Delivery {
    AuroraDvdDeliverFn fn;
    void* arg;
};

// Game thread, interrupt context (irq.cpp delivers inside an IrqScope).
void deliver(void* p) {
    auto* d = static_cast<Delivery*>(p);
    AuroraDvdDeliverFn fn = d->fn;
    void* arg = d->arg;
    delete d;
    s_delivered.fetch_add(1, std::memory_order_relaxed);
    fn(arg);
}

uint64_t on_submit(void*, DVDCommandBlock* block) {
    const uint32_t seq = s_submitted.load(std::memory_order_relaxed);
    const uint32_t release = s_policy ? s_policy(seq, block, s_policy_user) : 0;
    const uint32_t id = port_irq_expect(release);
    s_submitted.store(seq + 1, std::memory_order_relaxed);
    s_last_id.store(id, std::memory_order_relaxed);
    s_ids.push_back(id);
    return id;
}

// Any host thread.
void on_complete(void*, uint64_t ticket, AuroraDvdDeliverFn fn, void* arg) {
    s_host_done.fetch_add(1, std::memory_order_relaxed);
    port_irq_post(static_cast<uint32_t>(ticket), deliver, new Delivery{fn, arg});
}

const AuroraDvdHooks kHooks{nullptr, on_submit, on_complete};

void on_vi_init(void*) { port_vi_init(); }

} // namespace

extern "C" {

void port_aurora_bridge_install(void) {
    PORT_ENTER("port_aurora_bridge_install");
    aurora_dvd_set_hooks(&kHooks);
    aurora_set_vi_init_callback(on_vi_init, nullptr);
}

void port_aurora_bridge_uninstall(void) {
    aurora_dvd_set_hooks(nullptr);
    aurora_set_vi_init_callback(nullptr, nullptr);
}

void port_dvd_set_release_policy(port_dvd_release_fn fn, void* user) {
    s_policy = fn;
    s_policy_user = user;
}

port_dvd_stats port_dvd_stats_get(void) {
    return port_dvd_stats{s_submitted.load(), s_host_done.load(), s_delivered.load(), s_last_id.load()};
}

uint32_t port_dvd_in_flight(void) { return s_submitted.load() - s_delivered.load(); }

uint32_t port_dvd_irq_id(uint32_t seq) { return seq < s_ids.size() ? s_ids[seq] : 0; }

// the probe (port/p6/rb.cpp): after a restore the commands the abandoned timeline issued are
// forgotten (the counters were restored with the statics; the vector is never restored raw)
// port/p6/state.cpp: the bridge's state as a snapshot section (the counters and the seq -> irq
// id table), serialized; the owed completions themselves are the snapshot's "owed" records (below).
// The words: the four counters, the table's length, the table (counted: a restore that reads less than its
// blob says so, port/p6/rb_section.h).
size_t port_dvd_rb_save(uint32_t* out, size_t cap) {
    const size_t need = 5 + s_ids.size();
    if (!out || cap < need) return need;
    out[0] = s_submitted.load(), out[1] = s_host_done.load(), out[2] = s_delivered.load(), out[3] = s_last_id.load();
    out[4] = uint32_t(s_ids.size());
    for (size_t i = 0; i < s_ids.size(); ++i) out[5 + i] = s_ids[i];
    return need;
}
size_t port_dvd_rb_restore(const void* blob, size_t bytes) {
    const size_t n = bytes / 4;
    uint32_t h[5];
    if (n < 5) return PORT_RB_SHORT;
    std::memcpy(h, blob, sizeof h);
    if (n - 5 < h[4]) return PORT_RB_SHORT;
    s_submitted = h[0], s_host_done = h[1], s_delivered = h[2], s_last_id = h[3];
    s_ids.resize(h[4]);
    if (h[4]) std::memcpy(s_ids.data(), static_cast<const uint8_t*>(blob) + sizeof h, size_t(h[4]) * 4);
    return sizeof h + size_t(h[4]) * 4;
}
// The digest's view of a saved blob: host_done (the host worker's timing, not state) zeroed
void port_dvd_rb_mask(void* blob, size_t bytes) {
    if (bytes >= 8) std::memset(static_cast<uint8_t*>(blob) + 4, 0, 4);
}
// the flip of this section (its owner's): the last irq id, through the bridge's own state
const char* port_dvd_rb_plant(void) {
    s_last_id = s_last_id.load() ^ 0x01u;
    return "last_id";
}

void port_dvd_rb_truncate(void) {
    const uint32_t n = s_submitted.load();
    if (s_ids.size() > n) s_ids.resize(n);
}

// port/p6/state.cpp: an owed DVD completion (irq.cpp's entry: fn = deliver, arg = a Delivery
// around Aurora's record) in a snapshot, through Aurora patch 0030
port_irq_fn port_dvd_rb_delivery_fn(void) { return &deliver; }

int port_dvd_rb_export_owed(void* arg, struct AuroraDvdRbRecord* rec, void* stage, uint32_t cap, uint32_t* stage_len) {
    auto* d = static_cast<Delivery*>(arg);
    if (!d || d->fn != aurora_dvd_rb_deliver_fn()) return 0;
    *stage_len = aurora_dvd_rb_export(d->arg, rec, stage, cap);
    return rec->completed ? 1 : 0;
}

void* port_dvd_rb_import_owed(const struct AuroraDvdRbRecord* rec, const void* stage) {
    return new Delivery{aurora_dvd_rb_deliver_fn(), aurora_dvd_rb_import(rec, stage)};
}

void port_dvd_rb_free_owed(void* arg) {
    auto* d = static_cast<Delivery*>(arg);
    if (!d) return;
    if (d->fn == aurora_dvd_rb_deliver_fn()) aurora_dvd_rb_discard(d->arg);
    delete d;
}

void port_dvd_rb_drain(void) { aurora_dvd_rb_drain(); }

const struct AuroraDvdHooks* port_aurora_bridge_dvd_hooks(void) { return &kHooks; }

} // extern "C"
