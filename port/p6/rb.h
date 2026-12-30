// port/p6/rb.h: measurement prototypes for rollback on the GameCube side. Nothing
// here runs unless an FFCC_RB_* variable names it, so a default run is unchanged (measurement
// only).
//
//   FFCC_RB_RANGES=PATH   the exe's writable statics, one symbol a line ("rva size owner object
//                         symbol", hex), from tools/p6/mapstate.py --ranges; needed by both below
//   FFCC_RB_CENSUS=P      every P fields, at the field's start: which statics changed since the last
//                         census (per symbol), MEM1's and ARAM's 4 KiB pages changed, the fibers
//                         (count, parked depth, churn), host completions owed; and every field the
//                         cost of a full copy and a digest (FFCC_RB_CENSUS_COST=1)
//   FFCC_RB_PROBE=P:N[:same|perturb]
//                         the determinism probe (X-Men 2's rb_probe shape): every P fields (P > N) the
//                         state before the field is saved (MEM1, ARAM, the restored statics, every
//                         SDK fiber's parked stack), the run goes N fields further with the trace muted
//                         ("same": the same inputs, each field's partitioned digest kept; "perturb":
//                         the pads' buttons inverted), then the save is restored and the run goes on
//                         live; "same" compares each replayed field's digest with the excursion's.
//                         Park mode (port/sdk/fiber.cpp) is on with it. A probed run's trace is then
//                         compared with an unprobed one (tools/p6/rb_probe.py)
//   FFCC_RB_RESTORE=LIST  which statics the probe saves and restores, comma separated tokens
//                         owner:NAME or obj:SUBSTRING (default in rb.cpp, kDefaultRestore)
//   FFCC_RB_SKIP=LIST     the same tokens taken out (the negative control: a section not restored)
//   FFCC_RB_REPORT=PATH   the JSON written at exit (both modes)
//   FFCC_RB_WRITE_WATCH=1 (port/main.cpp) MEM1 allocated with MEM_WRITE_WATCH: the census also
//                         times GetWriteWatch, the dirty-tracking alternative to a scan
#pragma once

namespace ffcc::rb {

void init();        // after port_sdk_init and the runtime's init, before OSInit (no thread yet)
bool muted();       // a probe's excursion is running: the trace writer skips the row
int perturb();      // non-zero during a "perturb" excursion: the pad replay inverts the buttons
void finish();      // the report and the status counters

}  // namespace ffcc::rb

extern "C" int port_rb_muted(void);
extern "C" int port_rb_perturb(void);
