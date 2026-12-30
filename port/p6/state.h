// port/p6/state.h: the section table: one table drives the snapshot (an incremental ring of
// tick-keyed snapshots) and the partitioned digest (§6.2;
// R4). Runs on the sim driver (port/p6/sim.h) with every game fiber
// parked, at a field boundary.
//
// Sections: MEM1 (24 MiB, dirty 4 KiB pages from the write watch; MEM1 must be allocated with
// MEM_WRITE_WATCH: main.cpp does when any FFCC_RB_PROBE / FFCC_RB_SNAP / FFCC_RB_SELFTEST is set),
// ARAM (16 MiB, dirty pages from a write fault on read-only pages), the exe's statics by owner (the link
// map's table, FFCC_RB_RANGES; dirty 4 KiB chunks by comparison with a shadow), and the explicit ones
// serialized from their owners (no heap container restored raw): irq (field count, next id), dvd (the
// Aurora bridge's counters and id table), held (the load replay's held completions), gba_bridge (the
// GBA key queue), stacks (each OS thread's parked span; digested address-free: id, depth, park site),
// gba (each native client's P4 blob). Digest partitions: mem1_0..23 (per MiB), aram, one per statics
// section, irq, dvd, held, gba_bridge, stacks, gba_0..3.
//
//   FFCC_RB_SNAP=1           save + digest every field (the ring; R4's cost), report in FFCC_RB_REPORT
//   FFCC_RB_SELFTEST=FIELD   at that boundary: the mutation self-test and the skipped-section controls
//                            (R2), into FFCC_RB_STATE_REPORT (JSON), then the run goes on unchanged
//   FFCC_RB_ROLLBACK=P:E[:F[:PH]] R4's cost: the ring every field, and every E fields from F (600) a rollback
//                            of P fields (restore + P quiet replays from the input history), timed
//                            (PH: the windows' phase, a rollback where (field + PH) % E == 0)
//   FFCC_RB_VERIFY=1         every save also compares the shadows with the live state (missed writes),
//                            every restore the live state with the save's unit hashes
//
// A session driver (port/p6/sim.h set_driver) calls save(tick) at each boundary it may roll back to,
// restore(tick, &resume) + sim::set_resume(resume) to roll back, digest(parts) at confirmed ticks; the
// part names (part_names()) name the section a desync is in. A host completion (a DVD read, a card op)
// owed at the boundary is part of the snapshot (owed_snapshots()); with FFCC_RB_OWED=0 snapshots
// are refused (false + why) while one is owed.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace ffcc::state {

// The snapshot table's slots (fields): the deepest restore. Every history a restore replays from (sim.cpp's
// input history, its copy and row records) must reach at least this far back (a bounded
// history a restore depends on is sized from this, checked at compile time).
constexpr int kSlots = 24;   // > D + P + margin (2 + 6)
bool enabled();                         // any of the switches (or the probe) asked for the table
std::string gba_sections_text();         // a diagnostic: each native client's P4 sections' digests (" gN:h,..")
// default on with the table; FFCC_RB_OWED=0 off: a snapshot holds the completions owed
// at its boundary (the DVD worker drained, each record + its staged bytes, Aurora patch 0030) and a
// restore re-arms them, so save/restore are legal at any boundary; digest partition "owed"
bool owed_snapshots();
std::string card_info();                // the card_state partition's parts, for a log line
void init();                            // after rb::init (it loads the ranges), before OSInit
// port/p7/plugins.h: a section owned by someone else (a mod plugin's sim state): `size` bytes at
// `data`, fixed for the process's life, plain data (the portable view reads host addresses in it as 0),
// saved, restored and digested as one partition named `name`, tracked by comparison like the statics
// (and in the self-test's mutation table). Only before the table is built (the first boundary): false
// after, or for an empty / duplicate name. Recorded whether or not the table is enabled.
bool add_section(const char* name, void* data, size_t size);
// P-W1: draw-only bytes of the game's statics, read as 0 in the portable view (still
// saved and restored as they are): what the drawing leaves behind (GX register caches, the full-screen
// shadow's fit, the material and light managers' per-draw state; port/p5/drawonly_game.cpp registers
// them, each proven written only by drawing orders there). Before the table is built (static init);
// FFCC_P5_DRAWONLY_MASK=0 leaves them in (the control).
void add_drawonly(const void* p, size_t n, const char* name);
// The masked ranges once the table is built (whole symbols and fields): how many, each one's bytes
// hashed as they are, and its name (drawonly.cpp's write check: who writes them, in which order)
size_t drawonly_count();
uint64_t drawonly_hash(size_t i);
const char* drawonly_name(size_t i);
void* drawonly_ptr(size_t i);
struct Digest {
    std::vector<uint64_t> parts;        // in part_names() order
    bool operator==(const Digest& o) const { return parts == o.parts; }
    bool operator!=(const Digest& o) const { return parts != o.parts; }
};
const std::vector<std::string>& part_names();
// The live state's digest (every partition; cheap after a save: only what changed since is rehashed).
// Right after a save at the same boundary it reads the save's hashes unless MEM1 or ARAM was written
// since (checked); a write to the port's statics between a save and the digest at one boundary is not
// seen until the next boundary (the driver writes none).
void digest(Digest& out);
// The same partitions, process- and build-independent: what two peers compare (a desync check, the boot
// digest; net.cpp), the Windows exe and the Linux ELF alike. Host addresses read as 0 (8-byte words from
// 0x84000000 up to 2^48 in the statics; every 4-byte word in the image window 0x84000000-0x88000000, where
// both builds link their image, in MEM1 and the statics); MEM1 and ARAM per 4 KiB of the region; the
// statics symbol by symbol by key (the ranges' 6th column), each counted once it changed since the table
// was built; the stacks without depth or park site; the GBA blobs build-independent (exec's rel as zero or
// not). tools/p6/digest_tests.py: two processes; tools/p6/xbuild_digest.py: the two builds, every tick.
void digest_portable(Digest& out);
// Save the state at this boundary into the ring as `field` (replacing any slot >= field). False: not
// savable now (a host completion owed, a GBA client not at a snapshot point, fiber churn), nothing kept.
bool save(uint32_t field, std::string* why = nullptr);
// Restore the ring's slot `field` (dropping every later one); the fiber that parked at that boundary
// is the one to resume (sim::set_resume). `skip`: a section left out (a control). False: refused.
bool restore(uint32_t field, void** resume, const char* skip = nullptr, std::string* why = nullptr);
bool has(uint32_t field);
void draw_writes(int priority, int phase);   // FFCC_P5_DRAWONLY_LIST: what a drawing order changes of the compared state
// ...and what the port's own present changes (a machine's own rate and picture decide how often it runs): nothing may be
constexpr int kPresentVi = 0xF0, kPresentSlot = 0xF1;
void plant_present_write();   // FFCC_P5_DRAWONLY_PLANT=present: a present writes one byte of the game's memory (the control)
struct PresentWrites {
    int at;
    explicit PresentWrites(int where) : at(where) { draw_writes(at, 0); }
    ~PresentWrites() { draw_writes(at, 1); }
};
void dump_symbols(const char* path);    // FFCC_NET_DUMP: the statics' portable view, a line a symbol
uint32_t latest();                      // the newest slot's field (0: none)
void on_boundary(uint32_t field);       // the driver's per-boundary work (FFCC_RB_SNAP, FFCC_RB_SELFTEST)
void finish(FILE* report);              // the "state" object of the probe's report (or null)
double last_save_us();
double last_digest_us();
double last_restore_us();

}  // namespace ffcc::state
