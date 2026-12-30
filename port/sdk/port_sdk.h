/* port_sdk.h: the port's own API to its SDK layer (port/sdk/), used by the port's main, Aurora's
 * patches and the tests. The game never includes this; it sees only the Dolphin SDK headers
 * (Aurora's include/dolphin), whose OS thread / sync / alarm / interrupt / VI-retrace functions
 * this layer defines. Design and the list of what is defined here: port/sdk/README.md.
 *
 * Threading contract: every OS* and VI* function, and every port_* function not marked
 * "any host thread", must be called on the game's host thread (the one that called
 * port_sdk_init). Host threads (Aurora's DVD worker) talk to the game only through
 * port_irq_post().
 */
#ifndef PORT_SDK_H
#define PORT_SDK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- process exit codes the layer uses -------------------------------------------------- */
#define PORT_EXIT_RESET    0  /* OSResetSystem with no reset hook (tests): the port exits clean */
#define PORT_EXIT_FATAL    71 /* OSFatal */
#define PORT_EXIT_DEADLOCK 72 /* every thread blocked with nothing left that can wake one */
#define PORT_EXIT_MISUSE   73 /* an OS call from a non-game host thread, or a blocking call in an
                                 interrupt handler */

/* ---- set-up ----------------------------------------------------------------------------- */
/* Makes the calling host thread the game's main thread (the SDK's DefaultThread: priority 16,
 * detached). Idempotent; every OS entry point calls it lazily too. */
void port_sdk_init(void);

/* Host stack size for each game thread's fiber (default 1 MiB reserve, 64 KiB commit). The
 * game's own stack buffer is recorded in OSThread.stackBase/stackEnd but not run on: x64 frames
 * are larger than the PowerPC frames the game sized its 4-16 KiB stacks for (README). Takes
 * effect for threads created afterwards. */
void port_sdk_set_stack_size(size_t reserve_bytes);

/* ---- virtual time ----------------------------------------------------------------------- */
/* The timebase is a function of emulated time only: it starts at 0 at boot and moves only when
 * (a) every game thread is blocked (it jumps to the next event: an alarm or the next VI field),
 * or (b) the port calls port_vtime_advance. Never wall clock. 40.5 MHz (OS_TIMER_CLOCK). */

/* OSTime as OSGetTime should return it: ticks since the GameCube epoch (2000-01-01 00:00:00),
 * i.e. epoch + virtual ticks since boot. Aurora's OSGetTime/OSGetTick are wired to this (W2's
 * time-source patch). */
int64_t port_virtual_ticks(void);
/* Virtual ticks since boot (no epoch). */
int64_t port_vtime_since_boot(void);
/* The next VI field boundary's tick since boot (at a boundary hook: the boundary after this one). */
int64_t port_vtime_next_field(void);
/* The epoch offset added by port_virtual_ticks (default 0, Dolphin's custom RTC 946684800 =
 * 2000-01-01; a movie's start time sets it: (start_unix - 946684800) * OS_TIMER_CLOCK). */
void port_vtime_set_epoch(int64_t ticks_since_gc_epoch);
/* Advance virtual time by `ticks` from the calling game thread, firing every alarm and VI
 * retrace that falls due on the way (in time order), rescheduling after each (a thread an event
 * readies that outranks the caller runs at that event's time, as an interrupt preempts on the
 * console: RedSound's threads on the 5 ms AX interrupt during a stall). Lets the port charge
 * emulated time to a frame (e.g. load-latency replay holding a frame for 3 fields). */
void port_vtime_advance(int64_t ticks);
/* Nonzero inside an interrupt handler (an alarm's, a completion's), where port_vtime_advance is refused. */
int port_in_interrupt(void);
/* A queued one-shot alarm delivered now, before its time (interrupt context, then the threads it readied that
 * outrank the caller run); virtual time does not move. Nonzero when it ran (os_alarm.cpp). */
struct OSAlarm;
int port_alarm_fire_early(struct OSAlarm* alarm);
/* For a game busy-wait patched under TARGET_PC (a loop with no blocking call that waits for
 * another thread: joybus.cpp:372, p_minigame.cpp:1636-1655): advances time to the next event
 * (alarm or field), fires it, and lets a thread it readied run. Cooperative fibers would
 * otherwise spin there forever. */
void port_spin_wait(void);
/* Sleeps the calling game thread until VI field boundary `field` (port_vi_fields() == field) has
 * been handled; other threads run meanwhile, as a synchronous SDK call sleeping on its hardware
 * (the card's CARDSetStatus, port/runtime's port_card_sync). Returns at once if already there. */
void port_sleep_until_field(uint32_t field);
/* Ticks per VI field (default 675675 = OS_TIMER_CLOCK / 59.94 Hz, NTSC). */
void port_vi_set_field_ticks(int64_t ticks);
int64_t port_vi_field_ticks(void);

/* ---- host events -> game interrupts ----------------------------------------------------- */
/* A host operation that completes asynchronously (an Aurora DVD read) is announced on the game
 * side with port_irq_expect when it is issued; it gets an id in issue order (1, 2, ...) and a
 * release field. The host thread posts its completion with port_irq_post (any host thread).
 * At each VI field boundary k (port_vi_fields() becomes k), before the retrace's own handling,
 * the layer delivers in id order every expected completion whose release field <= k, *waiting
 * for the host* if it has not been posted yet, so delivery depends only on game-side order and
 * field count, never on host timing.
 * The callback runs on the game thread in interrupt context (scheduler disabled; a thread it
 * readies runs once the handler returns). */
typedef void (*port_irq_fn)(void* arg);
/* release_field 0 = the next field boundary after now (port_vi_fields() + 1). */
uint32_t port_irq_expect(uint32_t release_field);
/* Move an expected completion's release (load-latency replay: the row Dolphin completed it).
 * Has no effect once delivered. */
void port_irq_set_release(uint32_t id, uint32_t release_field);
/* Game thread, from an OSAlarm handler (interrupt context): deliver expected completion `id` now,
 * between field boundaries, waiting for the host if it has not been posted (load replay at a
 * measured virtual tick inside a field). Returns 0 if it was already delivered or unknown. */
int port_irq_deliver_now(uint32_t id);
/* Any host thread. id 0 = unsolicited: delivered at the first retrace after it arrives, which
 * depends on host timing; counted in port_sdk_stats().irq_unsolicited so a check can demand 0. */
void port_irq_post(uint32_t id, port_irq_fn fn, void* arg);

/* ---- VI --------------------------------------------------------------------------------- */
/* on_wait: called on the game thread at each VIWaitForRetrace() entry, before it sleeps (where
 * the port ends/presents/begins its Aurora frame). on_retrace: called at each virtual retrace in
 * interrupt context, before the SDK's pre-retrace callback (wall-clock pacing, input pumping).
 * Either may be NULL. */
typedef void (*port_vi_hook)(uint32_t retrace_count);
void port_vi_set_hooks(port_vi_hook on_wait, port_vi_hook on_retrace);
/* on_read: called on the game thread at each VIGetRetraceCount() and VIWaitForRetrace() entry,
 * before the count is read (the load replay's in-frame stall, port/runtime). NULL: none. */
typedef void (*port_vi_read_hook)(void);
void port_vi_set_read_hook(port_vi_read_hook on_read);
/* What VIInit does to the retrace counter in the SDK (count = 0). Aurora's VIInit is empty;
 * its patch calls this. */
void port_vi_init(void);
/* Field boundaries since boot (monotonic; port_vi_init does not reset it). */
uint32_t port_vi_fields(void);
int port_vi_black(void);                 /* last VISetBlack */
void* port_vi_current_frame_buffer(void); /* the XFB latched at the last retrace */

/* ---- console profile (what the SDK reads from boot info / SRAM / hardware) -------------- */
/* Defaults match the Dolphin oracle's HLE boot (2609b, fresh user dir), README "Profile". */
typedef struct port_sdk_profile {
    uint32_t console_type;     /* OSGetConsoleType: 0x10000006 (Dolphin's LatestDevkit) */
    uint32_t simulated_mem;    /* OSGetConsoleSimulatedMemSize: 0x01800000 (24 MB) */
    uint32_t dtv_status;       /* VIGetDTVStatus: 0 (no component cable: SYSCONF IPL.PGS 0) */
    uint32_t sound_mode;       /* OSGetSoundMode: 1 stereo (SRAM flags 0x2C) */
    uint32_t progressive_mode; /* OSGetProgressiveMode: 0 */
    uint32_t language;         /* OSGetLanguage: 0 English */
    uint32_t reset_button;     /* OSGetResetButtonState */
} port_sdk_profile;
port_sdk_profile* port_sdk_profile_get(void); /* mutable */

/* ---- logging and process hooks ---------------------------------------------------------- */
/* OSReport/OSVReport/OSFatal lines go to the sink, one call per completed line (no newline);
 * default: stderr. */
typedef void (*port_log_sink)(const char* line, size_t len);
void port_sdk_set_log_sink(port_log_sink sink);
/* Called by OSResetSystem; port/main.cpp's hook does the soft reset and never returns. With no
 * hook (NULL, the SDK tests) the process exits with PORT_EXIT_RESET. */
void port_sdk_set_reset_hook(void (*hook)(int reset, uint32_t code, int force_menu));
/* The soft reset's SDK half (os_thread.cpp): drops the host completions still owed (after
 * waiting for them), every alarm, the SDK's VI and reset-switch state, every thread; then runs
 * `entry` as the default thread on a fresh fiber. Never returns. */
void port_sdk_soft_reset(void (*entry)(void));
/* The console's reset switch is held down for 0.5 s from this virtual time (ticks since boot), as
 * Dolphin's ResetButton_Tap after a controller holds START+B+X for 3 s (the replay's taps,
 * port/runtime: FFCC_RESET_TAPS). OSGetResetButtonState reads it through the SDK's debounce. */
void port_sdk_add_reset_tap(int64_t ticks_since_boot);
/* Called by the layer's fatal exits (OSFatal 71, deadlock 72, misuse 73) with the exit code and
 * the message, just before the process ends with _Exit (no atexit handlers run). NULL: none. */
void port_sdk_set_exit_hook(void (*hook)(int code, const char* why));

/* ---- introspection (tests, the trace, the stub report) ---------------------------------- */
typedef struct port_sdk_stats {
    uint64_t switches;          /* fiber switches */
    uint64_t idle_steps;        /* times every thread was blocked and time jumped */
    uint64_t alarms_fired;
    uint64_t retraces;
    uint64_t irq_delivered;
    uint64_t irq_unsolicited;
    uint64_t irq_waits;         /* deliveries that had to wait for the host */
    uint32_t threads_created;
    uint32_t max_game_stack;    /* largest stackSize the game passed to OSCreateThread */
    uint32_t min_game_stack;
} port_sdk_stats;
port_sdk_stats port_sdk_stats_get(void);

/* Called at every change of the running thread (from, to; either may be NULL for idle), after
 * the SDK's own switch callback. For determinism logs. */
typedef void (*port_sched_trace_fn)(void* from_thread, void* to_thread);
void port_sched_set_trace(port_sched_trace_fn fn);

/* Idle steps in a row with no thread made ready before the layer declares a deadlock and exits
 * with PORT_EXIT_DEADLOCK (default 36000 = 10 virtual minutes; 0 = never). */
void port_sdk_set_deadlock_limit(uint32_t idle_steps);

/* ---- the embedded GBAs (gba.cpp; the cores: port/gba/core.h) ------------------------ */
/* FFCC_GBA_PORTS ("1,2": controller ports 1-4 with a GBA), FFCC_GBA_COMPARE=1 (the comparison
 * mode: the disc's client preloaded at power-on), FFCC_GBA_RACE_FIX=0 (the connection-race fix
 * off; default on). Tests override them: chan_mask bit n = SI channel n (port n + 1). */
void port_gba_configure(unsigned chan_mask, int compare, int race_fix);
unsigned port_gba_ports(void);          /* the channel mask */
/* the GBA ports 5-8 configured (bit n = port n + 5; only at max_players 8, never in
 * comparison mode), and whether channel 0-7 holds a GBA now (4-7: once the second JoyBus is made). */
int port_gba_upper_ports(void);
int port_gba_chan_present(int chan);
int port_gba_compare_mode(void);
/* Comparison mode: the disc's client, preloaded on every GBA port at virtual tick 0. */
void port_gba_preload_client(const uint8_t* image, size_t size);
/* Every VI field boundary: the cores run to now. */
void port_gba_field(void);
/* SIProbe for a GBA port: 1 and *type set (SI_GBA, or no response in comparison mode while the
 * program has SIO out of JOY-bus mode), 0 if the channel holds no GBA. */
int port_gba_si_probe(int32_t chan, uint32_t* type);
/* The client's connection-race fix applied in place: 1 applied, 0 not the original bytes, -1 short. */
int port_gba_race_fix(uint8_t* image, size_t size);
/* CRC-32 of a core's region (0 EWRAM, 1 IWRAM, 2 VRAM, 3 IO, 4 the JOY registers); 0 without a core. */
uint32_t port_gba_crc(int chan, int region);
/* The last GBAJoyBoot's opening statuses on a running program (status, reset, status); returns
 * how many were recorded. */
int port_gba_last_boot(int chan, uint8_t statuses[3]);
/* where channel `chan`'s GBA is in its boot, for the panes' status (reads only).
 * NONE: no GBA there; WAITING: powered, no program and no image transfer yet (the BIOS, or nothing);
 * LOADING: the image transfer runs, *bytes of *total sent (the real JoyBoot's words, or hle_boot's
 * modelled writes done by now); LOADED: a program is in EWRAM and runs. */
enum { PORT_GBA_BOOT_NONE = 0, PORT_GBA_BOOT_WAITING = 1, PORT_GBA_BOOT_LOADING = 2, PORT_GBA_BOOT_LOADED = 3 };
int port_gba_boot_view(int chan, uint32_t* bytes, uint32_t* total);
/* with gba_fast_boot on, the port's GBAJoyBoot ends its image transfer once fn() is nonzero (the game is
 * ready for a GBA: port/runtime/game_link.cpp, GbaQue in controller mode), at the latest at the console's end. */
void port_gba_set_boot_ready(int (*fn)(void));
/* The GBA on `chan` gets `keys` (KEYINPUT bits, 1 = pressed: A 0x1, B 0x2, Select 0x4, Start 0x8,
 * Right 0x10, Left 0x20, Up 0x40, Down 0x80, R 0x100, L 0x200) at virtual tick `tick` (< 0: now).
 * The movie replay (FFCC_GBA_KEY_REPLAY) and M1's live path both feed this. Bits 14-15 are the seat's
 * Mog bits (port/p7/mog.h): handed to the hook below and never to the GBA. */
void port_gba_set_keys(int chan, uint16_t keys, int64_t tick);
/* the hook port_gba_set_keys hands every key word to (port/p7/mog.cpp registers it). */
void port_gba_set_mog_hook(void (*fn)(int chan, unsigned short keys));
/* A playtest build's recording (port/debug/play_record.h): told every key word set, with its tick. */
void port_gba_set_keys_observer(void (*fn)(int chan, unsigned short keys, long long tick));
/* At trace row `row`'s hook (port/runtime, after the clock alignment): with the oracle's SI log
 * (FFCC_GBA_SI_REPLAY) virtual time moves on to the oracle's own hook tick inside the field; a
 * no-op otherwise. */
void port_gba_row_hook(long long row);
/* At CGbaPcs::calc (game/src/p_gba.cpp): with the oracle's calc ticks (FFCC_GBA_CALC_REPLAY,
 * tools/corpus/calc_log.py) virtual time moves on to where the oracle's calc of the
 * current row's frame ran; a no-op otherwise. */
void port_gba_calc_hook(void);
/* A core's byte at a GBA address (0 without a core). */
uint8_t port_gba_read8(int chan, uint32_t addr);
/* Called after the cores ran at each field boundary (game_link.cpp's M2 (e) observer). */
typedef void (*port_gba_observer)(uint32_t field);
void port_gba_set_observer(port_gba_observer fn);
/* The GameCube's source of a bulk transfer of `type` on `chan` (M2 (f): JoyBus's buffers, given by
 * game_link.cpp): 1 and *data/*size set, or 0. */
typedef int (*port_gba_source_fn)(int chan, int type, const uint8_t** data, uint32_t* size);
void port_gba_set_source(port_gba_source_fn fn);
/* The LINK_DATA monitor's counters for (chan, type): done, blocks, acked, nak, equal_gba, equal_gc. */
int port_gba_xfer_stats(int chan, int type, long long out[6]);
/* The real JoyBoot's key step on the host (M9; GBAKey.c's DSP task, the design notes): the BIOS's
 * challenge as the GBA holds it, the logo's palette and speed, the program's length -> keyA, keyB. */
void port_gba_joyboot_keys(uint32_t challenge, int palette, int speed, int32_t length, uint32_t* key_a,
                           uint32_t* key_b);

/* ---- Rollback: the rollback probe's hooks (port/p6/rb.cpp; measurement only) ------- */
/* Every one is inert unless port/p6 turns it on (FFCC_RB_*), so default runs are unchanged.
 * field_begin: called at the start of each field boundary, before its host deliveries and the VI
 * retrace (the state "before tick `field` runs"), on the fiber that moved time; NULL: none. */
typedef void (*port_rb_field_hook)(uint32_t field);
void port_rb_set_field_hook(port_rb_field_hook fn);
/* Park mode: every fiber switch of the SDK's threads goes through a park that pushes the
 * callee-saved registers on the fiber's own stack and switches from a side stack, so a parked
 * fiber is exactly the span [park_sp, stack_top) (the gba_park_switch). Set before the first
 * OSCreateThread. */
void port_fiber_set_park_mode(int on);
int port_fiber_park_mode(void);
/* The live fibers (the SDK's threads'), in creation order: count, and per index the park slot's
 * address, the stack's top, whether it has run, and an id unique over the process. `churn` counts
 * fibers created and deleted since boot. */
size_t port_fiber_count(void);
int port_fiber_info(size_t i, uint64_t** park_slot, uintptr_t* stack_top, int* started, uint64_t* id);
uint64_t port_fiber_churn(void);
/* A rollback across a thread's start or end. A save records the live fibers in order (rb_ptr, their
 * ids and whether each has run) and the next id, and calls rb_trim with every fiber the kept snapshots name: from then
 * on an ended fiber is kept until no snapshot names it. rb_restore makes the recorded fibers the live ones again (one
 * that ended is back, one that first ran since is made new, one created since is dropped; the caller copies the
 * stacks) and returns how many it changed; rb_can_restore says, before anything changes, whether it can. */
void* port_fiber_rb_ptr(size_t i);
uint64_t port_fiber_rb_next_id(void);
size_t port_fiber_rb_dead(void);
void port_fiber_rb_trim(void* const* keep, size_t n);
int port_fiber_rb_can_restore(void* const* fibers, const uint64_t* ids, const int* started, size_t n);
int port_fiber_rb_restore(void* const* fibers, const int* started, size_t n, uint64_t next_id);
/* The scheduler's thread records (heap objects and a map: not in the statics' snapshot): save returns the size,
 * writes nothing when it is larger than n. */
size_t port_os_rb_threads_save(uint8_t* out, size_t n);
void port_os_rb_threads_restore(const uint8_t* p, size_t n);
/* The running SDK fiber parks and `to` (a Windows fiber) runs; returns when it is switched back
 * (through its park slot). Park mode only. */
void port_fiber_park_to(void* to);
/* The SDK fiber that was running at the last port_fiber_park_to: resumed by SwitchToFiber. */
void* port_fiber_handle_of_current(void);
/* The running SDK fiber's id (port_fiber_info's), 0 none: a digest skips its live stack. */
uint64_t port_fiber_running_id(void);
/* irq.cpp's state the probe saves explicitly (its containers are never restored raw): the field
 * count and the next completion id; pending reports whether any host completion is owed or queued. */
void port_irq_rb_get(uint32_t* fields, uint32_t* next_id);
void port_irq_rb_set(uint32_t fields, uint32_t next_id);
int port_irq_rb_pending(void);
/* Waits for every completion the host owes, then drops all of them undelivered (a restore: they
 * belong to the abandoned timeline). Returns how many were dropped. */
uint32_t port_irq_rb_quiesce(void);
/* snapshots that include an owed completion, port/p6/state.cpp: the owed completions as
 * entries {id, release field, posted, fn, arg} in id order. owed: copies up to cap of them and returns
 * how many there are (*unsolicited: the unsolicited posts queued, delivered by no id). take: the same,
 * then every entry and unsolicited post is dropped undelivered (the caller frees what their args hold;
 * the host must be done with them). import: one entry re-registered as owed (a restore). */
typedef struct port_irq_owed {
    uint32_t id, release;
    int posted;
    port_irq_fn fn;
    void* arg;
} port_irq_owed;
size_t port_irq_rb_owed(port_irq_owed* out, size_t cap, size_t* unsolicited);
size_t port_irq_rb_take(port_irq_owed* out, size_t cap);
void port_irq_rb_import(const port_irq_owed* e);

/* ---- the sim step's sealed GBA keys (port/p6/sim.cpp) -------------------------------------
 * With the sim step on (port_sim_on), the key replay (FFCC_GBA_KEY_REPLAY) is the step's source, not
 * the bridge's queue: the events before the first boundary go to the queue at load, the rest wait in
 * the source until the step takes a field's worth (tick < `before`, at most `cap`; the count, -1 more
 * were due than fit) and applies them with port_gba_set_keys at their ticks. compact drops the queue's
 * applied events (the queue then holds only the field's own: the snapshot's small section). */
int port_sim_on(void);
int port_gba_replay_take(int chan, int64_t before, int64_t* ticks, uint16_t* keys, int cap);
void port_gba_keys_compact(void);
/* The key queue's unapplied events, serialized (a snapshot section; the vector is never restored raw):
 * save returns the bytes needed and writes them when cap allows; restore returns the bytes it read,
 * PORT_RB_SHORT (port/p6/rb_section.h) for a blob shorter than its format; plant: the flip of the
 * section, its owner's (one more event on port 1 at the end of time), returns where. */
size_t port_gba_keys_save(void* buf, size_t cap);
size_t port_gba_keys_restore(const void* buf, size_t len);
const char* port_gba_keys_rb_plant(void);
/* Non-zero while the bridge holds SDK commands not yet run (its queues are not in a snapshot: refused). */
int port_gba_rb_bridge_busy(void);

#ifdef __cplusplus
}
#endif

#endif
