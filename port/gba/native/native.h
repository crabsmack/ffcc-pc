// port/gba/native/native.h: the native GBA: the decomp's GBA programs compiled for the port
// (wasm32 -> wasm2c -> host C; tools/p4/gba_build.py) on a runtime that gives them
// the GBA's memory map, its I/O registers with their side effects, DMA, interrupts at their
// virtual-time points and the BIOS calls they make. Any number of instances, each its own memory
// and state; no host clock anywhere (A3(b)). The emulated cores (port/gba/core.cpp,
// mGBA) stay the oracle; core.h's backend switch picks one or the other per program (A2(e)).
//
// Time (the research doc §4.2): an instance's clock is GBA cycles since its load,
// from the port's virtual tick as the emulated cores convert it (16,777,216 / 40,500,000, the
// remainder carried). sync(tick) walks scanlines (1,232 cycles, 228 per frame): at each line start
// VCOUNT and the VCount match, at line 160 VBlank (its IRQ and DMAs), at cycle 1,006 of a line
// HBlank (IRQ, and HBlank DMAs on lines 0-159). The program's main loop runs in zero time: it runs
// until it waits in VBlankIntrWait and is resumed once the interrupt it waits for has run.
// Interrupt handlers run when their IRQ is raised (IME, IE, IF as on the GBA), on the host stack
// or nested in the main loop when the main loop raised them itself (a DMA's end, an IME write).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct w2c_env;
struct gba_bus;

namespace ffcc::gba::native {

using Instance = ::w2c_env;

enum class Program { None, Cli, Mgr };

// The programs linked into this build, by the SHA-1 of the image the game sends with its header
// bytes 0xA0-0xFF ignored (the game writes the game code, the complement, the boot tick and the
// channel there: the design notes).
Program identify(const uint8_t* image, size_t size);
const char* program_name(Program p);
size_t image_size(Program p);   // the linked program's image length (0: none)
// The image an image is: its length (0: none of the linked programs') and name ("mgr03.bin": the
// minigame has one program for the 18 images the game boots, tools/p4/mgr_variants.py)
size_t matched_size(const uint8_t* image, size_t size);
const char* image_name(const uint8_t* image, size_t size);

Instance* create();
void destroy(Instance* in);

// Load: the image into EWRAM at 0x02000000 (as the BIOS would; the multiboot header bytes are what
// the client reads), a fresh module instance, the clock starting at `tick`. entry 0x020000E0: the
// JOY-bus entry (crt0.s joybus_entry: present the game code, wait for the GameCube to read it and
// write it back) before AgbMain; 0x020000C0: start_vector, AgbMain at once. Returns false for an
// image no linked program matches.
bool load(Instance* in, const uint8_t* image, size_t size, uint32_t entry, int64_t tick, bool joy_mode);
void unload(Instance* in);
bool has_program(const Instance* in);
Program program(const Instance* in);
bool link_enabled(const Instance* in);   // SIO in JOY-bus mode (RCNT bits 14-15 set)

void sync(Instance* in, int64_t tick);
// One JOY command at `tick` (core.h's contract): returns the response length, 0 = none.
int joy(Instance* in, int cmd, uint8_t data[5], int64_t tick);
void set_keys(Instance* in, uint16_t keys);   // KEYINPUT bits, 1 = pressed

// Diagnostics: FIFO A's DMA source (channel 1), the words in FIFO A, the bytes left of its
// current word, the APU's cycle.
void sound_debug(Instance* in, uint32_t out[4]);

// Tests (the song oracle): the client's own m4aSongNumStart(n), called between frames as an
// interrupt handler would run (not while the main loop runs); false if it could not run.
bool call_song(Instance* in, uint32_t n);

// Observation: bus reads without side effects (I/O registers as stored), regions for CRCs and
// snapshots.
uint8_t peek8(Instance* in, uint32_t addr);
uint32_t peek32(Instance* in, uint32_t addr);
// A GBA address of one of the program's RAM objects (symbols.txt) -> the same byte natively (the
// native objects live in the host region; tools/p4/gba_build.py's symbol map); other addresses
// unchanged. core.h's read8/read32 go through it, so observers of GBA addresses (the trace, the
// link status, tests) read the native client as they read the emulated one.
uint32_t gba_to_native(const Instance* in, uint32_t addr);
enum class Mem { Ewram, Iwram, Io, Pltt, Vram, Oam, Host };
uint8_t* mem(Instance* in, Mem m, size_t* size);
uint64_t state_hash(Instance* in);   // FNV-1a over every region and the runtime's registers

// The instance's sound output (apu.h): stereo s16 frames at `rate` Hz, handed over at each frame end
// (and when a rate change or a full buffer flushes them); nullptr: dropped.
void set_audio_hook(Instance* in, void (*hook)(Instance* in, void* ctx, const int16_t* lr, size_t frames, uint32_t rate),
                    void* ctx);

// The picture: port/gba/ppu's renderer drawing this instance's lines as they happen (240x160,
// the renderer's words: 0x00BBGGRR plus mGBA's pixel flags in the top byte). frame(): the frame being
// drawn; finished_frame(): the last whole one, *frame = Stats.frames at its end (0: none yet);
// frame_crc(): CRC-32 of that one's bytes (the trace's gba_diag fb_crc, as mGBA's frame gives it).
const uint32_t* frame(const Instance* in);
const uint32_t* finished_frame(const Instance* in, uint64_t* frame);
uint32_t frame_crc(const Instance* in);
// A client whose picture nobody sees (online: another player's): it runs as ever, its lines are not drawn and its
// finished frame stays the last drawn. The program never reads its picture, and the sync digests leave it out.
void set_hidden(Instance* in, bool hidden);

struct Stats {
    uint64_t frames, cycles, loads, hard_resets, irqs, dmas, unmapped, traps, main_resumes;
    // the boot's init time model (runtime.cpp, ProgramDef init_cycles): the GBA cycles the init's
    // first interrupt enable was held since the last load (0 without the model)
    uint64_t init_held;
    uint32_t entry;
    int64_t synced_tick;
    int boot_stage;          // 0 running AgbMain, 1-3 joybus_entry's waits, 4 hung (bad echo)
    int fiber_state;         // 0 none, 1 running, 2 waiting in VBlankIntrWait, 3 ended
    int last_trap;           // wasm_rt_trap_t of the last trap (0 none)
};
Stats stats(const Instance* in);

// Tests of the hardware layer: an instance with the memory map, I/O, DMA and time but no
// program; each IRQ goes to `observer` after its IF bit is acknowledged as crt0.s's intr_main does
// (highest priority first). bus() gives the bus the program's loads and stores would use.
using IrqObserver = void (*)(Instance* in, uint16_t bit, void* ctx);
void load_bare(Instance* in, int64_t tick, IrqObserver observer, void* ctx);
::gba_bus* bus(Instance* in);
// A test's main loop on a bare instance (bios_test.cpp's Stop cases): `fn` runs on the instance's
// fiber as a program's AgbMain would (the runtime's blocking calls, Stop, wait there and the scheduler
// resumes them: sync, joy, set_keys) until it blocks or returns; Stats.fiber_state tells which.
bool run_main_bare(Instance* in, void (*fn)(Instance* in, void* ctx), void* ctx);
// FIFO A (0) or B (1): its DMA channel's next source, its words, the bytes left of the word playing and
// that word (A3 (a)'s timer0_fifo cases against mGBA's GBAAudioFIFO)
void fifo_state(Instance* in, int fifo, uint32_t out[4]);

// ---- Snapshots (the base of the rollback and desync digests) ------------------------------
// One section table drives both the snapshot and the partitioned digest (the shape of X-Men 2's
// runner/rb_state.c): each section writes its bytes into the blob, and its digest is
// the FNV-1a of exactly those bytes, except where a section says otherwise (exec: its bytes hold host
// addresses, so it digests an address-free view; its raw stack is compared in process by the probes).
// Built-in sections, in blob order:
//   ppu    the renderer's state, the finished frame by hash (kept while a snapshot may name it:
//          retain_frames below), the frame being drawn
//   prog   the program (index, loaded, the baselines' program), boot stage, game code, the module's
//          wasm stack pointer (its only mutable global), the race-fix flag
//   exec   the main loop's fiber: its state, the wait it is parked in (incl. the main-loop replay's
//          target), and the parked stack span [park sp, stack top) (gba_park_switch keeps every
//          callee-saved register on that stack)
//   time   the virtual clock: synced tick, remainder, cycles, the scanline position, the frame
//          boundaries and main-loop iterations since the load
// (set_mainloop_replay's list and the hooks are configuration and observers, not state.)
//   hw     DMA channels' internal state, timers' reloads and start cycles, the keys
//   io     the I/O registers (1 KiB, as stored)
//   ewram, iwram, video (PLTT, VRAM, OAM), host (the module's data, bss and shadow stack): 64-byte
//          blocks that differ from the baseline (EWRAM: the program's image as first loaded; host:
//          the module as instantiated; the rest: zero), a bitmap and the blocks
//   stats  the runtime's counters (Stats: the trace's GBA frame count reads them)
//   apu    the sound output (apu.h): FIFOs, PSG channels, the output grid, samples not yet
//          handed to the host (the m4a engine itself lives in program memory)
// then any section added with add_section. A snapshot is taken between syncs
// (the main loop parked or idle, no IRQ running) and restored into the SAME instance in the same
// process: the parked stack holds that instance's, its module's and its fiber's addresses (the stack
// scan below shows nothing else). Blob: "GBN1", u32 sections, u64 instance, u64 stack top, then per
// section u32 length + bytes.
struct SnapWriter {
    std::vector<uint8_t>* out;
    void put(const void* p, size_t n);
};
struct SnapReader {
    const uint8_t* p;
    size_t left;
    bool get(void* d, size_t n);   // false (and nothing read) when fewer than n bytes are left
};
struct Section {
    const char* name;
    void (*save)(Instance* in, SnapWriter& w);
    bool (*load)(Instance* in, SnapReader& r);   // must consume exactly its bytes
    uint64_t (*digest)(const uint8_t* bytes, size_t n, uint64_t h);   // null: FNV-1a of the bytes
    // whether load would take these bytes on this instance, nothing changed (can_restore asks every
    // section's; null: only the framing). A load that can refuse on the instance's own state has one.
    bool (*check)(Instance* in, SnapReader& r) = nullptr;
};
int add_section(const Section& s);   // returns its index; call before the first snapshot
int section_count();
const char* section_name(int i);
// false (out empty) when not at a snapshot point (the main loop running, an IRQ running, a bare
// instance). Incremental: the instance's memory is write-watched, and a save after
// a save or a restore of the same instance re-reads only the pages written since; the blob is the
// same bytes a full save writes (FFCC_GBA_SNAPSHOT_FULL=1: every save full; FFCC_GBA_SNAPSHOT_INC_CHECK=1:
// every incremental save compared with a full one, a difference counted and the full one kept)
bool save(Instance* in, std::vector<uint8_t>& out);
// the ppu section names the finished frame by hash; the instance keeps every frame a
// save named while it may be restored: those of its last 16 saves, the current one, and the live set a holder
// of snapshots gives here (the hashes its slots' blobs name, after every save), so a restore never
// depends on how many frames finished since. blob_frame_hash reads a blob's name; frames_kept counts.
void retain_frames(Instance* in, const uint64_t* hashes, size_t n);
bool blob_frame_hash(const uint8_t* blob, size_t size, uint64_t* hash);
// a blob's stats section as text, "[f.. c.. ..]" (a diagnostic: which counter a replay changed)
std::string blob_stats_text(const uint8_t* blob, size_t size);
size_t frames_kept(const Instance* in);
// the incremental saves' counters: saves, incremental ones, checked, check mismatches, 64-byte
// blocks taken from the base, blocks compared
void inc_counts(uint64_t out[6]);
// the mean time of one client's save by part, microseconds, as a JSON object (sections, the write
// watch, the base's copy, the whole save)
std::string save_profile();
// validates the framing, the instance and every section's length before changing anything
bool restore(Instance* in, const uint8_t* blob, size_t size);
// Whether restore() would take the blob (the same instance, at a snapshot point, its fiber's stack top
// unchanged); nothing changes (a restore refuses before it starts).
bool can_restore(Instance* in, const uint8_t* blob, size_t size);
// per-section digests (section_count() of them) and their fold; of a blob, or of the live state
bool digest_blob(const uint8_t* blob, size_t size, std::vector<uint64_t>& parts, uint64_t* master);
// The same fold, independent of the build (netplay's portable digest: a Windows and a Linux peer): the exec
// section's rel (the parked stack's depth above the idle park: a host frame size, 0x1b0 bytes in the
// Windows exe and 0x130 in the Linux ELF at one point of mp2_linkup) as whether it is 0; and without the ppu
// section (the picture: a quiet replayed field draws none, so two peers' pictures differ over one game
// state)
bool digest_blob_portable(const uint8_t* blob, size_t size, uint64_t* master);
bool digest(Instance* in, std::vector<uint64_t>& parts, uint64_t* master);
bool blob_section_sizes(const uint8_t* blob, size_t size, std::vector<size_t>& sizes);
// The parked stack's words that look like addresses, by where they point: the fiber's own stack,
// the instance, its modules, the host region's buffer, the exe's image, other images (system DLLs:
// the fiber's start frames), and anything else (heap or a mapping that could move: none expected)
struct StackScan {
    size_t bytes, words, to_stack, to_instance, to_module, to_host_buf, to_exe, to_dll, to_other, non_pointer;
    uint64_t first_other;   // the first "other" value, 0 none
};
StackScan scan_stack(Instance* in);
// the negative controls: restore leaves this section as it is (nullptr: off); restore puts the
// state back but not the parked stack (the fiber reset to its idle park: A8's "stack dropped")
void plant_skip_section(const char* name);
void plant_drop_stack(bool on);
// ---- the lockstep's observation -------------------------------------------------------
// Called at every frame boundary: line 160's start, after VBlank's DMAs ran and its IF bit was set,
// before its handler runs (mGBA's GBAFrameEnded, src/gba/video.c _startHdraw: the oracle's point).
// The main loop has then finished the frame's iteration (natively it ran at the previous VBlank).
using FrameHook = void (*)(Instance* in, void* ctx);
void set_frame_hook(Instance* in, FrameHook hook, void* ctx);
// Called when the main loop enters VBlankIntrWait (SWI 5), before it waits: the end of one of the
// program's own frames (its main-loop iteration), where the emulated core's SWI hook sees the same.
void set_wait_hook(Instance* in, FrameHook hook, void* ctx);
uint16_t peek16(Instance* in, uint32_t addr);
// The program's writable RAM objects both symbol tables name: rows of {GBA address, GBA size
// (symbols.txt), native address, native size (wasm-ld's map)}, sorted by GBA address.
const unsigned int* symtab(Program p, size_t* n);
// The connection-race fix as the loaded image carries it: the port's fix writes
// 24 bytes at image offset 0x2504 (port/sdk/gba.cpp port_gba_race_fix); natively the client's
// link.c takes it as a TARGET_PC option (game/gba/patches/src/cli/main/link.c.patch) that reads this
// flag: on when those bytes are not the disc's own.
bool race_fix(const Instance* in);
// The main-loop timing replay (comparison runs only; A4): natively the main loop runs in zero
// time at VBlank, while on the GBA an iteration can overrun a frame (the boot's init,
// a screen's loading: lag frames). `ends[k]`: the hardware frame boundaries (line 160) since the load
// at which the emulated client's k-th iteration ended (entered VBlankIntrWait), as tools/port/
// gba_lockstep.py measures them; natively the k-th VBlankIntrWait first waits, the iteration's work
// done, until that many boundaries have passed (the VBlank handlers run meanwhile, as they interrupt
// an overrunning main loop on the GBA), then waits for the next VBlank as always. Taken by the next
// load(); past the list's end, or with none, no wait (play).
void set_mainloop_replay(Instance* in, const uint32_t* ends, size_t n);
// The minigame's main-loop replay, per pass: its loop enters VBlankIntrWait once or twice per
// pass, so the k-th wait isn't a program point; a pass's last wait is the one entered with the u32 at
// `counter` (GBA address: gVBlankCounter) non-zero (natively exact: IRQs run only where the main loop
// blocks). That wait is held until the frame the emulated pass ended at (an mGBA pass overrunning
// VBlank: a lag frame, which the zero-time pass never has). Taken by the next load().
void set_pass_replay(Instance* in, uint32_t counter, const uint32_t* ends, size_t n);
// The key replay (comparison runs only): the emulated client's KEYINPUT reads,
// each as (its main-loop iteration: VBlankIntrWait entries since the load, the value read), in read
// order. Natively the k-th read within iteration i returns the emulated run's k-th read in iteration
// i (past them, or with none, the live keys): the key a GBA's main loop sees depends on where in the
// frame it reads (X1), which the zero-time main loop can't reproduce. Taken by the next load().
// offsets: the emulated read's cycles after line 160's start; natively the read waits until as many
// cycles have passed since this frame's (its iteration's work then lands where the emulated one's does)
// frames (non-null: by pass): each read's group, the frame its pass ended at (frames since the load;
// gba_lockstep.py key_groups). A read in frame f belongs to the first group ending at or after f and
// takes that group's reads in order, past them the last value read: the minigame, whose loop enters
// VBlankIntrWait once or twice per pass (iterations aren't the same point on both sides), ran a pass
// apart while unsynced (read order isn't either) and on mGBA reads a pass's third key (Camera::Update)
// in the next frame at times (frames aren't either), while its passes end on the same frames on both
void set_key_replay(Instance* in, const uint32_t* iters, const uint16_t* values, const uint32_t* offsets, size_t n,
                    const uint32_t* frames = nullptr);
// The connection-check replay (comparison runs only): the emulated client's main-loop
// Link_IsConnected reads (main.c AgbMain), each as (its main-loop iteration, the byte read). Natively the
// check of iteration i returns the emulated run's (gba_pc.h gba_pc_link_connected); past them, or with
// none, the client's own. Taken by the next load().
void set_conn_replay(Instance* in, const uint32_t* iters, const uint8_t* values, size_t n);
// every KEYINPUT read of the program (the value it got, its main-loop iteration): the lockstep's log
using KeyReadHook = void (*)(Instance* in, uint16_t value, uint32_t iter, uint32_t offset, uint32_t frame, void* ctx);
void set_key_read_hook(Instance* in, KeyReadHook hook, void* ctx);

// The intra-frame cost model: woken by VBlank, the main loop starts its work `cycles`
// after the line-160 start (0: at once, the zero-time model), where mGBA's client starts its link
// work (measured with FFCC_GBA_MEASURE_MAINLOOP, port/gba/core.cpp: the first IE <- 0 store after the
// frame's end: median and p10 1,287 cycles, p90 1,378, over mp2_dungeon's 26,013 frames). Its work still runs in zero time
// there, so a serial IRQ that lands after the start sees the work done, as mGBA holds it while the
// main loop masks IE. Global, for every instance.
void set_mainloop_offset(uint32_t cycles);
// A store watch (diagnosis): every store of the program or of a DMA into [lo, hi) of the GBA map goes
// to `fn` before it lands (`dma`: a DMA's). Global; nullptr: none.
using StoreWatch = void (*)(Instance* in, uint32_t addr, uint32_t value, int size, bool dma);
void set_store_watch(uint32_t lo, uint32_t hi, StoreWatch fn);
uint32_t mainloop_offset();

// The reset phase of a loaded program: mGBA's without a full BIOS (src/gba/video.c GBAVideoReset:
// VCOUNT 0x7E, the first HBlank 120 cycles in), which the emulated cores (skipBios) start at and the
// native ones copy so frame boundaries fall at the same cycles; with the BIOS mapped, line 0.
void set_full_bios_phase(bool full_bios);
// The next load() of this instance starts at this scanline position instead (one-shot): a program
// the emulated core's BIOS handed over (port/gba/backend.cpp) starts where the BIOS left the
// video timing, so its frame boundaries fall where the emulated program's do.
void set_load_phase(Instance* in, uint32_t vcount, uint32_t line_cycle);
// The registers the BIOS leaves (a 0x400-byte I/O page; the next load() takes them before the program
// starts): display and sound (VCOUNT excepted), the SIO block, POSTFLG. Set after load() returned they
// overwrote what the program's init had already written (the minigame's BLDCNT 0x1044,
// BLDALPHA 0x0F08 and m4a's SOUNDCNT_H lost for the whole race)
void set_load_io(Instance* in, const uint8_t* io);
// Called at the program's SWI 0x26 (HardReset) and SWI 0x03 (Stop) before the runtime acts on them,
// the program still loaded (the emulated core's SWI hook sees the same)
using SwiHook = void (*)(Instance* in, uint32_t swi, void* ctx);
void set_swi_hook(Instance* in, SwiHook hook, void* ctx);

// Planted faults for the checks (each off by default): a host-clock read in KEYINPUT
// (the determinism check must catch it), and writes of instance a leaking into instance b's EWRAM
// (the isolation check must catch it).
void plant_host_clock(bool on);
void plant_send_once(bool on);   // JOY_TRANS sets SEND only when its value changes (A3 (d)'s control)
void plant_cross_write(Instance* from, Instance* into);

}  // namespace ffcc::gba::native
