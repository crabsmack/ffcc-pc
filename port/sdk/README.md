# port/sdk: the SDK layer the port writes itself

The Dolphin SDK functions the game calls that Aurora declares but does not define (30 OS and
5 VI functions), plus the
rest of their families: threads and the scheduler, mutexes and condition variables, semaphores,
message queues, alarms, interrupt enable, VI retrace, OSReport/OSFatal, OSResetSystem, and the
console profile. The port's own API is [port_sdk.h](port_sdk.h). Tests:
`python -I tools/port/sdk_tests.py --json OUT` (port/tests/sdk_tests.cpp).

**The reference for every rule is the SDK itself**, decompiled in the pinned FFCC-Decomp
(`src/os/OSThread.c`, `OSMutex.c`, `OSMessage.c`, `OSSemaphore.c`, `OSAlarm.c`, `src/vi/vi.c`):
the queue manipulations are those files' algorithms on Aurora's `OSThread`/`OSMutex`/`OSAlarm`
structs (same field names), so the game sees the same `state`, `priority`, `suspend`, `queue`
values. Dolphin's sources were read only to learn what the oracle's boot writes (below).

## Design

**Thread model: cooperative fibers emulating the single-core priority scheduler.** Each
`OSThread` runs on its own fiber; only one runs at a time, and a switch happens exactly where the
SDK's `SelectThread` would switch: when the running thread blocks (sleep, wait, receive, join,
suspend itself, exit), yields, or readies a thread of higher priority (resume, wakeup, signal,
send, unlock, priority change: an immediate switch before the call returns). 32 run queues,
FIFO within a priority, wait queues by priority, mutex priority lending (`__OSPromoteThread`),
suspend counts, join/detach, cancel. `OSDisableInterrupts`/`OSRestoreInterrupts` keep a
per-thread flag (MSR[EE] is part of a PowerPC thread's context) and do nothing else: nothing can
interrupt a running fiber, so every interrupt-disable section (59 in the game) is atomic by
construction.

**Fibers: Windows fibers** (`fiber.cpp`; ucontext elsewhere, compiled only for the recorded
Linux build). The OS saves registers, the unwind/SEH chain and the TEB stack bounds, so crash
stack walks, debuggers and C++ exceptions work across switches. Chosen over an own context
switch for that; the cost is one `SwitchToFiber` per switch.

**Stacks: a host stack per thread** (1 MiB reserved, 64 KiB committed; `port_sdk_set_stack_size`),
not the game's buffer. The game passes 0x4000 (CGraphic watchdog, `graphic.cpp:147`) and 0x1000
for everything else (JoyBus ×4 `joybus.h:193`, RedSound ×4 `RedDriver.cpp:778`, the minigame
manager and GBA ×4 `p_minigame.h:126,151`): PowerPC frame sizes. Measured: one formatted
`OSReport` line takes **5,751 bytes** of x64 stack on a fiber (the test `measure_stack`, host
vsnprintf; control 0), more than the 4 KiB stacks hold, and those threads print. The game's
buffer is still recorded in `stackBase`/`stackEnd` and gets the SDK's `0xDEADBABE` end marker.
Open: host stacks sit above 4 GB like the main thread's (K3 measured the main stack at
0x9DE72FEEAC); if a pointer to a game-thread local ever reaches a 32-bit slot (K3's checked helper
would catch it), the fix is an own context switch with stacks `VirtualAlloc`ed below 4 GB (and the
game's main moved onto such a fiber too).

**Delivery points (determinism).** Nothing from a host thread runs in the game except at a
field boundary. A host operation that completes asynchronously (Aurora's DVD worker) is announced
when the game issues it (`port_irq_expect`: an id in issue order and a release field) and posted
from the host thread when done (`port_irq_post`, thread-safe). At field boundary k the layer
delivers, in id order, every completion released at ≤ k, **waiting for the host** if it is late,
then runs the VI retrace. So delivery depends on game-side order, the field count and the release
fields only: the port's default releases a completion at the next field after issue; the
load-latency replay sets the field Dolphin completed it (`port_irq_set_release`). A post without
an expect (id 0) is delivered at the next boundary and counted (`irq_unsolicited`), so a check can
require 0. Callbacks run in interrupt context (scheduler disabled, as the SDK runs handlers); a
thread they ready runs after the handler.

**Aurora's DVD on it** (`aurora_bridge.cpp`, Aurora patch 0003). `port_aurora_bridge_install()`
hands Aurora two hooks: every asynchronous DVD command calls `port_irq_expect` when the game issues
it (issue order; `port_dvd_set_release_policy` picks the release, e.g. the load-latency replay), and
its completion, from Aurora's worker or from inside the call for commands that complete at once
(`DVDReadDiskID`, `DVDCancelAsync`, …), goes to `port_irq_post` as a closure that sets the command
block's state and calls the game's callback. So the block reads `DVD_STATE_BUSY` from issue to
delivery (what `CFile::CheckQueue` polls, `file.cpp:619`) and Aurora's worker never writes the state
of a hooked command. Synchronous `DVDReadPrio`/`DVDSeekPrio` stay unhooked; `DVDCancel`,
`DVDCancelAll` and `DVDClose` finish a pending completion inside the call (the later delivery is a
no-op). Tests: `python -I tools/port/platform_tests.py --json OUT` (port/tests/w6_platform_tests.cpp,
reading the user's disc: a read completes only at a field boundary, issue order with the host
finishing in reverse, a held release, close while pending, an immediate command, the VIInit hook,
the unhooked control showing the callback on Aurora's thread, determinism twice + a planted
control). `aurora_bridge.cpp` needs Aurora's built library, so `tools/port/sdk_tests.py` leaves it
out.

**Virtual time.** The timebase (40.5 MHz) is a function of emulated time only: 0 at boot, moved
only when every thread is blocked (it jumps to the next event: the earliest alarm or the next field
boundary, 675,675 ticks = 1/59.94 s) or by `port_vtime_advance(ticks)` (the port charging emulated
time to a frame, e.g. a replayed frame that took Dolphin 3 fields; after each event on the way the
scheduler runs, so a higher-priority thread the event readied runs at its time, as on the console:
measured the title music starting 12 AX frames late when it ran only at the end). Within a burst of game code
time stands still, so `OSGetTime` deltas inside a frame are 0 (the game uses them for profiling
and GBA/JoyBus timeouts; P0 source-study §5.6). Alarms fire at exactly their tick, handlers in
interrupt context. `port_virtual_ticks()` is what `OSGetTime` returns (epoch + since boot; the
epoch defaults to 0 = 2000-01-01, Dolphin's custom RTC in `tools/dolphin/settings.toml`; a movie's
start time sets it with `port_vtime_set_epoch`). Aurora's `OSGetTime`/`OSGetTick` stay Aurora's
and are wired to `port_virtual_ticks()` by W2's time-source patch (not defined here: duplicate
symbols must fail the link).

**VI (the frame owned by `VIWaitForRetrace` at 59.94 Hz).** `VIWaitForRetrace` sleeps on
the retrace queue as the SDK's does (so lower-priority threads run while the main thread waits);
the field boundary runs host deliveries, then the SDK's handler: count + 1, the port's
`on_retrace` hook (wall-clock pacing, events), pre-retrace callback, frame buffer latch,
post-retrace callback, wake the queue. The port's `on_wait` hook runs at each `VIWaitForRetrace`
entry (where it presents its Aurora frame). `CGraphic::Flip` waits while fewer than 2 retraces
passed, so 600 retraces give exactly 300 game frames (test `retrace_pacing`). Aurora defines
`VIInit`, `VIConfigure`, `VIConfigurePan`, `VIFlush`, `VIGetTvFormat`: not here. Aurora's `VIInit`
calls `port_vi_init()` (the SDK's VIInit zeroes the retrace count) through Aurora patch 0004's
`aurora_set_vi_init_callback`, installed by `port_aurora_bridge_install()`.

**Busy-waits.** A loop with no blocking call that waits for another thread spins forever under
cooperative fibers (on the console an interrupt readies the other thread mid-spin). The layer
offers `port_spin_wait()` (time jumps to the next event, it fires, a readied thread runs; test
`spin_wait`, whose control shows a plain spin making no progress). Each site calls it under
`TARGET_PC` (the game declares it `extern "C"` itself, not including this layer's headers):
`JoyBus::Destroy` (`joybus.cpp:372`, waits for the 4 JoyBus threads; patch
`game/patches/src/joybus.cpp.patch`), the minigame manager's `do { … OSIsThreadTerminated … }
while (true)` (`p_minigame.cpp:1636-1655`), `CSound::WaitASync` (`sound.cpp:1663`, waits for
RedSound), `CFile::SyncCompleted` (`file.cpp:532`, `while (!IsCompleted) kick();`: polls the DVD
block until a completion is delivered at a field boundary; it spins only while the file is not
done, so a read released at field k is seen in field k as on the console), and `CMemoryCardMan`'s
7 spins on `m_opDoneFlag` (`memorycard.cpp:1470-1696`, patch `game/patches/src/memorycard.cpp.patch`),
which end at once today because Aurora's CARD calls back inside the call.

## Profile (what the SDK reads from boot info, SRAM and VI registers)

Defaults match the Dolphin oracle's HLE boot (2609b, fresh user dir per run), read in Dolphin's
source for understanding only; settable through `port_sdk_profile_get()`:

| Function | Value | Where the oracle gets it |
|---|---|---|
| `OSGetConsoleType` | 0x10000006 | `Boot_BS2Emu.cpp:260` writes `ConsoleType::LatestDevkit` at 0x8000002C. The game's `CSystem::IsGdev()` (bit 28) is then 1: `CPad` creates its 8 MB replay stage (`pad.cpp:57`) and CFlat opcode -0x5D returns 1 |
| `OSGetConsoleSimulatedMemSize` | 0x01800000 | `Boot_BS2Emu.cpp:486` writes the real RAM size (24 MB) at 0x800000F0; the devkit paths test 0x3000000 (source-study §5.2) |
| `VIGetDTVStatus` | 0 | VI `component_plugged` = SYSCONF `IPL.PGS`, which a fresh user dir creates as 0 (`SysConf.cpp:285`); feeds `CGraphic::GetProgressive` and CFlat (`cflat_r2system.cpp:1944`) |
| `OSGetSoundMode` / `OSGetProgressiveMode` | 1 (stereo) / 0 | SRAM flags 0x2C (`Sram.cpp:19`) |
| `OSGetLanguage` | 0 | (PAL builds only) |
| `OSGetResetButtonState` | 0 | |

*Inferred, not yet measured on the oracle:* each value should be confirmed from a reference run
(a MEM1 dump's 0x8000002C, the render mode the game picked) when the port's first trace is compared.

## Exits

`OSResetSystem` logs and exits 0 (`PORT_EXIT_RESET`, after the port's reset hook); `OSFatal`
exits 71; a deadlock (every thread blocked, nothing armed that can ready one, 36,000 idle steps)
72; an OS call from a host thread other than the game's, or a blocking call inside a handler, 73.
`OSPanic` is not defined here: the game defines its own (`system.cpp:60`).
