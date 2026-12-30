// port/gba/core.h: the embedded GBAs: one mGBA core (the [mgba] pin, MPL-2.0, linked
// static; tools/p3/mgba.py) per SI channel that has a GBA, running the disc's own client. This
// header is mGBA-free: only core.cpp includes mGBA. The SDK's GBA calls (port/sdk/gba.cpp) and the
// tests drive the cores through it.
//
// Time. A core runs only when asked, up to a virtual tick of the port's timebase (40.5 MHz, 0 at
// boot, port/sdk README "Virtual time"): cycles = ticks * 16,777,216 / 40,500,000 with the
// remainder carried, and the core's overshoot (it stops at instruction granularity) carried as
// time already run. The SDK layer runs every core to "now" before each JOY command on its channel
// and at every VI field boundary, in channel order on the game thread; no host clock is read, so
// a run is a function of its inputs.
//
// No BIOS (the default): mGBA's HLE BIOS has no JOY-bus boot ROM, so a core
// starts "with no program": it does not run and gives no JOY response, until a program is loaded
// (load(): the port's GBAJoyBoot, or the comparison mode's preload at power-on). The client's
// HardReset (SWI 0x26, which HLE leaves a stub) puts a core back to "no program" ("HardReset
// modelled as 'back to no program' so the minigame can load mgrNN.bin", port-only).
//
// With the BIOS (set_bios() before the first create(), the user's dump
// pinned as [gba_bios]; port/sdk/gba.cpp reads and checks it): every core maps the real BIOS, so
// SWIs run its code (the m4a sound driver, HardReset), and a core powered on with power_on() runs it
// from address 0 (its intro, then it waits for a JoyBoot on the JOY bus).
// Such a core always runs: "no program" then means the BIOS runs, not that the core stands
// still. HardReset is the BIOS's own (the core reboots into the BIOS, has_program() false until the
// next load or JoyBoot), with the POSTFLG byte-store fix (core.cpp). Every core runs
// at mGBA's full master volume (mGBA's loadConfig left it at 0).
#pragma once

#include <cstddef>
#include <cstdint>

namespace ffcc::gba {

// layer L1: 8 channels, 4-7 for players 5-8's GBAs (the second JoyBus, port/p7/seats_link.cpp);
// without max_players 8 and a GBA port 5-8 nothing is created there
constexpr int kChans = 8;
constexpr int64_t kTimebaseHz = 40500000;   // OSGetTick (bus clock / 4)
constexpr int64_t kGbaHz = 16777216;        // the ARM7TDMI

// JOY bus commands (the SDK's output[0])
enum : int { kJoyPoll = 0x00, kJoyRead = 0x14, kJoyWrite = 0x15, kJoyReset = 0xFF };

// Memory regions for crc()
enum class Region { Ewram, Iwram, Vram, Io, Joy };

// The BIOS (16,384 bytes, already checked against the pin by the caller): copied, mapped into every
// core created afterwards. Call before the first create(); size 0 / nullptr: none (HLE, the default).
bool set_bios(const uint8_t* data, size_t size);
bool bios();   // set_bios() took an image
// Power a core on into the BIOS at virtual tick `tick` (needs the BIOS): no program, the BIOS runs
// from 0 (the core's time starts there). False without the BIOS. When the BIOS hands a JoyBooted
// program over (its first jump into EWRAM) has_program() turns true and Stats.entry records where.
bool power_on(int chan, int64_t tick);
// The bytes a real JoyBoot sends (the boot correctness): at the BIOS's next hand-over the core
// compares EWRAM with them (but word 0 and 0xC4-0xC7, which the BIOS rewrites) into
// Stats.handover_diff, before the program has run an instruction.
void expect_image(int chan, const uint8_t* image, size_t size);

// A core exists from the first create() on its channel; everything else is a no-op (or 0) for a
// channel without one.
void create(int chan);
bool exists(int chan);
bool has_program(int chan);   // a program loaded and running (not "no program")
bool link_enabled(int chan);  // the program has put SIO in JOY-bus mode (it answers commands)

// Load a program into EWRAM (a copy of `size` bytes, rounded up to 8) and start it at `entry`
// (0x020000C0: mGBA's own multiboot start, as Dolphin's HLE BIOS; 0x02000000: where the real BIOS
// hands over after a JoyBoot, the header's branch to 0xC0, the design notes; replaced the
// JOY-bus entry 0x020000E0 the port used before, which a console never runs), at virtual tick
// `tick`: the core's time starts there (its earlier
// time was spent "in the BIOS", not run). `joy_mode`: SIO starts in JOY-bus mode (RCNT 0xC000),
// where the BIOS's JOY-bus receiver leaves it when it hands over after a JoyBoot (the SDK's last
// polls reach the program at once); false: mGBA's reset state (general purpose), as a preloaded
// cartridge-less start.
bool load(int chan, const uint8_t* image, size_t size, uint32_t entry, int64_t tick, bool joy_mode);
void unload(int chan);        // back to "no program" (what HardReset does)

// Run the core up to virtual tick `tick` (no-op if it is there already).
void sync(int chan, int64_t tick);
// Dolphin's GBA clock (HW/GBACore.cpp RunUntil, read to learn): run to GameCube CPU tick `cpu`
// (486 MHz) unless the core is there already; the cycles it actually ran (past the target when the
// CPU was halted: no early exit) advance its clock, the remainder carried. Returns the core's clock.
int64_t sync_cpu(int chan, int64_t cpu);
int64_t clock_cpu(int chan);
// The sync point's early exit: on unless set off (the oracle's semantics: off).
void set_early_exit(bool on);
// Dolphin's mCoreSync on the core (no audio/video wait: an early exit at every audio sample).
void use_dolphin_sync(int chan);

// One JOY command at `tick` (the core is synced there first): `data` holds the 5 bytes the GC
// sends (command byte not included: for kJoyWrite the 4 data bytes in wire order) and receives
// the response. Returns the bytes the GBA answered: 3 (poll/reset), 5 (read), 1 (write), 0 = no
// response (no program, or SIO not in JOY-bus mode).
int joy(int chan, int cmd, uint8_t data[5], int64_t tick);

void set_keys(int chan, uint16_t keys);   // GBA KEYINPUT bits, 1 = pressed

// Observation (tests, status, the trace): raw bus reads, CRC-32 (zlib's) of a region, a 64-bit
// FNV-1a over EWRAM, IWRAM, VRAM, IO and the CPU registers.
// Region::Joy is trace v2's joy_crc (tools/dolphin/trace_schema.py "Digests"): the 12 bytes
// JOYCNT, JOYSTAT, JOY_RECV_LO, JOY_RECV_HI, JOY_TRANS_LO, JOY_TRANS_HI, each u16 little-endian
// as the GBA's I/O registers hold them.
uint8_t read8(int chan, uint32_t addr);
uint32_t read32(int chan, uint32_t addr);
uint32_t crc(int chan, Region r);
uint64_t state_hash(int chan);

struct Stats {
    uint64_t frames;        // GBA frames finished
    uint64_t cycles;        // cycles run
    uint64_t hard_resets;   // SWI 0x26 seen (each one -> no program)
    uint64_t loads;         // programs loaded
    uint64_t postflg_fixes; // byte stores to POSTFLG the fix took (core.cpp): one per BIOS boot
    bool bios;              // the BIOS is mapped in this core
    bool halted;            // the CPU is halted (waiting for an interrupt)
    int volume;             // mGBA's master volume (0x100 = full)
    long long handover_diff;  // expect_image's bytes that differed at the last hand-over (-1: none compared)
    uint32_t entry;         // where the last program was started
    uint32_t pc, cpsr;      // the CPU now (diagnostics)
    uint64_t hard_reset_at; // GBA time of the last SWI 0x26 with the BIOS (frames x 280,896 + VCOUNT x 1,232 cycles)
    int64_t synced_tick;    // the virtual tick the core has run to
};
Stats stats(int chan);

// Trace v2's reported gba_diag block (trace_schema.py "Digests"): mGBA's frame counter, the CRC of
// the latest finished frame (240x160 u32), the raw JOY registers, the keys, and the wire log: per
// JOY command run on the core, a CRC-32 chained over the command byte, the 4 data bytes of a write
// (0x15), the response length (u8) and the response bytes (0 before the first command).
struct Diag {
    uint32_t frames, fb_crc, joy_recv, joy_trans;
    uint16_t joycnt, joystat, keys;
    uint32_t wire_count, wire_crc;
};
Diag diag(int chan);
const uint32_t* framebuffer(int chan);   // 240x160 mColor (32-bit), the last frame drawn

// The last finished frame (the addition): mGBA draws framebuffer() a scanline at a time,
// so a sync that stops mid-frame leaves it half new; every frame end copies it here. *frame gets
// its number (Stats.frames at that end; 0: none yet). mColor is 0x00BBGGRR: bytes R, G, B, 0.
const uint32_t* finished_frame(int chan, uint64_t* frame);
// Called at every frame end after that copy (the pane tests' per-frame CRCs); nullptr: none.
void set_frame_hook(void (*hook)(int chan, uint64_t frame, const uint32_t* fb));
// Called at every frame end, either backend, while memory_view() still holds what that frame was drawn from (the panes'
// `gba_screens=panels`, panes.cpp); nullptr: none.
void set_picture_hook(void (*hook)(int chan));
// A native client whose picture nobody sees (online: another player's) draws none; it runs as ever.
void hide_picture(int chan);
// Called at every SWI a program issues, before it runs (tests: the client's state at its HardReset,
// which the BIOS's reboot then clears); nullptr: none.
void set_swi_hook(void (*hook)(int chan, uint32_t swi));

// ---- P4: the native GBA (A2(e)) ------------------------------------------------------------------
// Each program the game boots runs either on an emulated core (mGBA, above: the oracle) or natively
// (the decomp's GBA code compiled for the port: port/gba/native/native.h), chosen per program when
// load() identifies the image; every call above then goes to that channel's backend. Default:
// emulated. FFCC_GBA_NATIVE sets the defaults at start-up:
// "cli", "mgr", "all" or "" (none). A program not linked natively (the minigame)
// stays emulated whatever the switch says.
enum class GbaProgram { Client, Minigame };
enum class Backend { Emulated, Native };
void set_backend(GbaProgram p, Backend b);
Backend backend(GbaProgram p);
bool is_native(int chan);   // the channel's loaded program runs natively
// The channel runs the disc's GBA client (ffcc_cli.bin, either backend) with a program loaded: its
// globals are at the client's symbols.txt addresses (read8(chan, to_native(chan, addr)))..
bool runs_client(int chan);
// A GBA address of the native program's RAM objects -> where read8/read32 find it natively, which
// is also the value the program's own pointers to it hold (native.h gba_to_native); the address
// unchanged for an emulated channel. the capture tells the client's SoundInfo by it.
uint32_t to_native(int chan, uint32_t gba_addr);
// The hardware frame boundaries (line 160) since the channel's last program load, either backend (the
// lockstep's state.bin hw_frame: audio.h's gbaP.m4m records carry it)
uint32_t load_frames(int chan);

// tools/port/gba_snapshot_tests.py: at every VI field, after the GBAs have run to `tick`,
// the native clients' snapshot probe. FFCC_GBA_SNAPSHOT_LOG=PATH: one line per field and native
// channel (its state hash and digest fold). FFCC_GBA_SNAPSHOT_PROBE=PERIOD:DEPTH[:CHANS]: every
// PERIOD fields, each native channel (of CHANS, a port list like "1" or "1,2,3,4"; default all)
// saved, run alone DEPTH fields further with other keys and a JOY reset and status, restored, and its
// digest required equal to the saved one (status gba_snapshot: counts, sizes, times, mismatches).
// FFCC_GBA_SNAPSHOT_SKIP=SECTION / FFCC_GBA_SNAPSHOT_DROP_STACK=1: the negative controls
// (native.h). FFCC_GBA_SNAPSHOT_COST=1: every field, a snapshot of every native client, timed.
void snapshot_field(uint32_t field, int64_t tick);
// The GBA's memories as stored (no side effects; the lockstep, tests): EWRAM (256 KiB), IWRAM
// (32 KiB), VRAM (96 KiB), PLTT (1 KiB), OAM (1 KiB), the I/O page (0x400 bytes, the registers as
// little-endian u16). Natively the program's own globals live outside the GBA map (the module's
// host region: native.h), so EWRAM/IWRAM hold only the image and fixed-address data there.
struct MemView {
    const uint8_t *ewram, *iwram, *vram, *pltt, *oam, *io;
};
bool memory_view(int chan, MemView* out);

// The lockstep's records (tools/port/gba_lockstep.py reads them), on when
// FFCC_GBA_LOCKSTEP=DIR at start-up: DIR/joy.bin, every JOY command on a GBA channel with the JOY
// registers before and after it and the response; DIR/state.bin, every GBA's state at each frame
// boundary (the client's globals by symbols.txt name, CRCs of VRAM, PLTT, OAM and the download
// workspace, the I/O page). The formats are gba_lockstep.py's docstring. Planted controls (native
// channels only): FFCC_GBA_PLANT_ACK_BYTE=N, the N-th LINK_ACK word the GameCube reads has its
// byte 1 changed; FFCC_GBA_PLANT_PAD_LATE=N, the N-th change of a GBA's keys reaches the client one
// GBA frame late (so its pad word goes out a frame late).
void lockstep_close();

}  // namespace ffcc::gba
