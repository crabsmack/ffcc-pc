/* aurora_bridge.h: the port's wiring of Aurora's extension points into its SDK layer (port/sdk/).
 * For the port's main and the tests; the game never includes this.
 *
 * - DVD completions (Aurora patch 0003, aurora/dvd.h aurora_dvd_set_hooks): every asynchronous
 *   DVD command is announced with port_irq_expect when the game issues it (issue order), its
 *   completion is posted from Aurora's worker with port_irq_post, and delivered on the game's
 *   thread at a VI field boundary, where the command block's state flips and the callback runs
 *   (completions held to the row Dolphin completed them, by port_irq_set_release or the
 *   release policy below).
 * - VIInit (Aurora patch 0004, aurora/vi.h aurora_set_vi_init_callback) calls port_vi_init().
 *
 * Needs Aurora built with tools/aurora/patches/0003 and 0004. Call port_aurora_bridge_install()
 * on the game's thread after port_sdk_init() and before the game's first DVD or VI call.
 */
#ifndef PORT_AURORA_BRIDGE_H
#define PORT_AURORA_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#include "port_sdk.h"

#ifdef __cplusplus
extern "C" {
#endif

void port_aurora_bridge_install(void);
/* Removes both hooks (Aurora behaves as upstream). Only with no DVD command outstanding. */
void port_aurora_bridge_uninstall(void);

/* Release policy for DVD completions (load-latency replay): called on the game's thread
 * when the game issues its seq-th (0-based) asynchronous DVD command, before the command is
 * queued; returns the VI field it is delivered at (0 = the next field after issue, the default;
 * a field already past delivers at the next boundary). NULL restores the default. */
typedef uint32_t (*port_dvd_release_fn)(uint32_t seq, void* command_block, void* user);
void port_dvd_set_release_policy(port_dvd_release_fn fn, void* user);

typedef struct port_dvd_stats {
    uint32_t submitted;     /* asynchronous commands announced (port_irq_expect) */
    uint32_t host_done;     /* completions posted by Aurora (worker or inside the call) */
    uint32_t delivered;     /* completions delivered on the game's thread */
    uint32_t last_id;       /* the port_irq id of the last submitted command (0: none) */
} port_dvd_stats;
port_dvd_stats port_dvd_stats_get(void);

/* Asynchronous DVD commands issued and not yet delivered: what the game would see as the drive
 * being busy (the trace's io_busy). */
uint32_t port_dvd_in_flight(void);

/* The port_irq id of the seq-th (0-based) asynchronous DVD command (0: not issued yet), for
 * port_irq_set_release: load-latency replay holds a command from its release policy and moves it
 * at the row its reference says (port/runtime/runtime.cpp). Game thread only. */
uint32_t port_dvd_irq_id(uint32_t seq);
// the probe only: s_ids cut back to the restored command count
void port_dvd_rb_truncate(void);
/* the bridge's counters and seq -> irq id table as a snapshot section (u32 words; save returns
 * the words needed, writes them when cap allows). restore takes the blob's bytes and returns how many it
 * read, PORT_RB_SHORT for a blob shorter than its format (port/p6/rb_section.h); plant: R2's flip of the
 * section (its owner's), returns where; mask: the digest's view of a saved blob (what is host timing zeroed). */
size_t port_dvd_rb_save(uint32_t* out, size_t cap);
size_t port_dvd_rb_restore(const void* blob, size_t bytes);
const char* port_dvd_rb_plant(void);
void port_dvd_rb_mask(void* blob, size_t bytes);
/* an owed DVD completion (an irq entry whose fn is port_dvd_rb_delivery_fn()) in a snapshot,
 * through Aurora patch 0030. drain: the worker finished every command (each then completed, owed).
 * export: the entry's arg as Aurora's record + its stage bytes (copied when cap holds *stage_len);
 * 0: not a completed DVD record. import: a new arg (record re-registered with its block) for
 * port_irq_rb_import. free: an abandoned timeline's arg, never to be delivered. */
struct AuroraDvdRbRecord;
void port_dvd_rb_drain(void);
port_irq_fn port_dvd_rb_delivery_fn(void);
int port_dvd_rb_export_owed(void* arg, struct AuroraDvdRbRecord* rec, void* stage, uint32_t cap, uint32_t* stage_len);
void* port_dvd_rb_import_owed(const struct AuroraDvdRbRecord* rec, const void* stage);
void port_dvd_rb_free_owed(void* arg);

/* The hooks the bridge installs into Aurora (tests drive them directly to finish completions out
 * of order on host threads). */
struct AuroraDvdHooks;
const struct AuroraDvdHooks* port_aurora_bridge_dvd_hooks(void);

#ifdef __cplusplus
}
#endif

#endif
