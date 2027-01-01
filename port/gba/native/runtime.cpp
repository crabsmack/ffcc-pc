// port/gba/native/runtime.cpp: the native GBA runtime: memory map, I/O registers,
// DMA, interrupts on virtual time, the main loop's fiber, the BIOS calls outside sound. See
// native.h for the model. References for the hardware's behaviour: GBATEK; mGBA (MPL-2.0, the
// oracle) read to learn where GBATEK is silent (its JOY-bus driver and register write masks) and
// cited at those places; no code copied.
#include "native.h"
#include "apu.h"
#include "mp2k.h"
#include "../ppu/ppu.h"
#include "../../debug/crc32.h"

#include <algorithm>
#include <atomic>
#include <csetjmp>
#include <memory>
#include <new>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

extern "C" {
#include "gba_bus.h"
void wasm_rt_init(void);   // wasm_rt_min.c
}

// ---- the linked programs (tools/p4/gba_build.py's generated glue) --------------------------------
extern "C" {
size_t gba_cli_instance_size(void);
void gba_cli_instantiate(void* m, struct w2c_env* env);
void gba_cli_free(void* m);
void gba_cli_set_sp(void* m, uint32_t sp);
uint32_t gba_cli_get_sp(void* m);
void gba_cli_main(void* m);
void gba_cli_intr(void* m);
unsigned long long gba_cli_image_digest(void);
unsigned long long gba_cli_image_size(void);
const unsigned int* gba_cli_symmap(size_t* n);
const unsigned int* gba_cli_symtab(size_t* n);
const unsigned char* gba_cli_race_bytes(void);
size_t gba_mgr_instance_size(void);
void gba_mgr_instantiate(void* m, struct w2c_env* env);
void gba_mgr_free(void* m);
void gba_mgr_set_sp(void* m, uint32_t sp);
uint32_t gba_mgr_get_sp(void* m);
void gba_mgr_main(void* m);
void gba_mgr_intr(void* m);
unsigned long long gba_mgr_image_digest(void);
unsigned long long gba_mgr_image_size(void);
const unsigned int* gba_mgr_symmap(size_t* n);
const unsigned int* gba_mgr_symtab(size_t* n);
const unsigned char* gba_mgr_race_bytes(void);
// the program's images (tools/p4/gba_build.py variant_glue; tools/p4/mgr_variants.py)
struct gba_variant {
    unsigned long long digest;
    unsigned int size;
    unsigned short players;
    const char* name;
    unsigned int ncopies;
    const unsigned int (*copies)[3];   // {native address, GBA address in the image, bytes}
    unsigned int nsym;
    const unsigned int (*symmap)[3];   // gba_to_native's table for this image (sorted by GBA address)
};
const struct gba_variant* gba_cli_variants(size_t* n);
unsigned int gba_cli_players_addr(void);
const struct gba_variant* gba_mgr_variants(size_t* n);
unsigned int gba_mgr_players_addr(void);
void gba_cli_call(void* m, uint32_t idx, int argc, uint32_t a0, uint32_t a1, uint32_t a2);
void gba_cli_song(void* m, uint32_t n);
void gba_mgr_call(void* m, uint32_t idx, int argc, uint32_t a0, uint32_t a1, uint32_t a2);
void gba_mgr_song(void* m, uint32_t n);
}

// P6 (port/p6/sim.cpp sets it): a quiet replayed field (a rollback's), the GBA pictures skipped; a
// pointer, so this library links without the port (P4's tests)
static int (*s_p6_quiet)(void) = nullptr;
extern "C" void port_gba_native_set_quiet(int (*fn)(void)) { s_p6_quiet = fn; }
static inline int port_p6_quiet() { return s_p6_quiet && s_p6_quiet(); }
// in a quiet replay, the virtual tick the live fields start at (-1: not a quiet replay).
// Set, it replaces the rule above: a replay draws a GBA frame only when it is the last to finish before the live
// fields or one after it (frame_quiet below); unset (FFCC_RB_GBA_FRAMES=0), the replay's last 2 fields draw
static int64_t (*s_p6_live_tick)(void) = nullptr;
extern "C" void port_gba_native_set_live_tick(int64_t (*fn)(void)) { s_p6_live_tick = fn; }
static uint64_t s_gba_frames_skipped = 0, s_gba_frames_drawn = 0;   // replayed frames finished undrawn / drawn
extern "C" void port_gba_native_replay_frames(uint64_t* skipped, uint64_t* drawn)
{
    *skipped = s_gba_frames_skipped;
    *drawn = s_gba_frames_drawn;
}

namespace {

using ffcc::gba::native::Program;

struct ProgramDef {
    Program id;
    const char* name;
    size_t (*size)(void);
    void (*instantiate)(void*, struct w2c_env*);
    void (*free)(void*);
    void (*set_sp)(void*, uint32_t);
    uint32_t (*get_sp)(void*);
    void (*main)(void*);
    void (*intr)(void*);
    unsigned long long (*digest)(void);
    unsigned long long (*image_size)(void);
    const unsigned int* (*symmap)(size_t*);   // {GBA address, size, native address} sorted
    const unsigned int* (*symtab)(size_t*);   // {GBA address, GBA size, native address, native size}
    const unsigned char* (*race_bytes)(void);   // the disc image's 24 bytes at 0x2504 (the race fix's site)
    void (*call)(void*, uint32_t, int, uint32_t, uint32_t, uint32_t);   // a function pointer of the program
    void (*song)(void*, uint32_t);   // m4aSongNumStart (the A6 song oracle)
    bool joybus_entry;   // crt0.s has joybus_entry at 0xE0 (the client); else 0xE0 is inside start_vector
                         // (the minigame, no multiboot header: the design notes), which goes on to AgbMain
    uint32_t init_cycles;   // the boot's init time model (0: off; see below)
    // the program's images (none: the client, its one image by digest above): the minigame's 18, each loaded with its own data copied over the module's (load())
    const gba_variant* (*variants)(size_t*);
    unsigned int (*players_addr)(void);   // m4a's music player count in the module (0: none)
};

// The boot's init time model. Natively the main loop runs in zero time. The
// minigame's InitGame takes ~600 ms of the GBA's time (clearing and filling memory, setting up the
// field and course, decompressing its map) with its interrupts off, and enables them at its end
// (main.cpp: REG_IE, then IME); the GameCube meanwhile resets it ~70 times (~30 ms) and then polls
// until it presents "AMGR" (p_minigame.cpp). In zero time the minigame takes those resets, and its
// Link_JoyIntr resets itself (SWI 0x26) at the 30th: it never connects. So for a program with the
// model, the init's first write to IE that enables an interrupt waits until `init_cycles` GBA cycles
// after the load (the init's duration on the oracle, measured: kMgrInitCycles); everything else of
// the init still runs at once. After the init, zero time again.
// The minigame's init on the emulated core (mgr00.bin, the harness, tools/port/link_tests.py
// --minigame; measured 2026-12-01 from the lockstep logs: the load or the BIOS's hand-over to
// the first VBlankIntrWait): 237 ms with the user's BIOS (the real route: the race scenario's),
// 303 ms on mGBA's HLE BIOS (its LZ77 slower). The real route's: 237 ms = 3,976,000 cycles (an upper
// bound of the interrupt enable's moment by the first iteration's work, a few ms).
constexpr uint32_t kMgrInitCycles = 3976000;

const ProgramDef kPrograms[] = {
    {Program::Cli, "cli", gba_cli_instance_size, gba_cli_instantiate, gba_cli_free, gba_cli_set_sp, gba_cli_get_sp,
     gba_cli_main, gba_cli_intr, gba_cli_image_digest, gba_cli_image_size, gba_cli_symmap, gba_cli_symtab,
     gba_cli_race_bytes, gba_cli_call, gba_cli_song, true, 0, gba_cli_variants, gba_cli_players_addr},
    {Program::Mgr, "mgr", gba_mgr_instance_size, gba_mgr_instantiate, gba_mgr_free, gba_mgr_set_sp, gba_mgr_get_sp,
     gba_mgr_main, gba_mgr_intr, gba_mgr_image_digest, gba_mgr_image_size, gba_mgr_symmap, gba_mgr_symtab,
     gba_mgr_race_bytes, gba_mgr_call, gba_mgr_song, false, kMgrInitCycles, gba_mgr_variants, gba_mgr_players_addr},
};
constexpr int kNumPrograms = (int)(sizeof kPrograms / sizeof kPrograms[0]);
constexpr uint32_t kRaceFixAt = 0x2504, kRaceFixLen = 24;   // port/sdk/gba.cpp kFixAt..kFixEnd

bool g_full_bios_phase = false;
uint32_t g_ml_offset = 0;   // set_mainloop_offset (cycles after line 160's start; 0 = at once)
// the store watch (diagnosis; native.h set_store_watch)
uint32_t g_nwatch_lo = 0, g_nwatch_hi = 0;
ffcc::gba::native::StoreWatch g_nwatch = nullptr;
bool g_in_dma = false;

constexpr uint64_t kHostSize = 0x40000;            // module data + bss + shadow stack (gba_build.py checks)
constexpr uint32_t kStackTop = GBA_HOST_BASE + 0x40000 - 16;
constexpr int64_t kTbHz = 40500000;
constexpr int64_t kGbaHz = 16777216;
constexpr uint32_t kLineCycles = 1232, kHblankAt = 1006, kLines = 228;
constexpr uint32_t kIntrCheck = 0x7FF8;            // IWRAM offset of the BIOS's IntrWait flags
constexpr int64_t kBudget = 50000000;               // bus accesses per resume or dispatch (runaway guard)
// The GBA's stack pointer at main.c's `mov %0, sp` (AgbMain's IWRAM clear bound): measured on the
// emulated client (mGBA, the same image): 0x03007E00 minus AgbMain's pushed registers and frame.
constexpr uint32_t kAgbMainSp = 0x03007DEC;

enum : int { kFiberNone = 0, kFiberRunning = 1, kFiberWaiting = 2, kFiberEnded = 3 };
enum : int { kUnwindNone = 0, kUnwindTrap = 1, kUnwindHardReset = 2, kUnwindHalt = 3 };

bool g_plant_host_clock = false;
bool g_plant_send_once = false;

}  // namespace

struct DmaState {
    uint32_t src, dst, count;
    bool armed;
};

namespace {
// the instance's memory is allocated with MEM_WRITE_WATCH, so a snapshot
// re-serializes only the pages written since the previous one (save's incremental path)
void* watch_alloc(size_t n)
{
    void* p = VirtualAlloc(nullptr, n, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (!p)
        throw std::bad_alloc();
    return p;
}
template <class T> struct WatchAlloc {
    using value_type = T;
    WatchAlloc() = default;
    template <class U> WatchAlloc(const WatchAlloc<U>&) {}
    T* allocate(size_t n) { return static_cast<T*>(watch_alloc(n * sizeof(T))); }
    void deallocate(T* p, size_t) { VirtualFree(p, 0, MEM_RELEASE); }
    template <class U> bool operator==(const WatchAlloc<U>&) const { return true; }
    template <class U> bool operator!=(const WatchAlloc<U>&) const { return false; }
};
}  // namespace

struct w2c_env {
    // page aligned (the memories below start on pages of their own), from VirtualAlloc with the write watch
    static void* operator new(size_t n) { return watch_alloc(n); }
    static void* operator new(size_t n, std::align_val_t) { return watch_alloc(n); }
    static void operator delete(void* p) { VirtualFree(p, 0, MEM_RELEASE); }
    static void operator delete(void* p, std::align_val_t) { VirtualFree(p, 0, MEM_RELEASE); }
    gba_bus bus;
    alignas(4096) uint8_t ewram[0x40000];
    alignas(4096) uint8_t iwram[0x8000];
    uint8_t io[0x400];
    uint8_t pltt[0x400];
    alignas(4096) uint8_t vram[0x18000];
    uint8_t oam[0x400];
    std::vector<uint8_t, WatchAlloc<uint8_t>> host;
    const ProgramDef* prog;
    void* module;
    bool loaded;
    int boot_stage;
    uint32_t game_code;
    // time
    int64_t synced_tick;
    int64_t rem;
    uint64_t cycles;
    uint32_t line_cycle;
    uint32_t vcount;
    uint64_t sync_cycle;   // the cycle synced_tick falls on (sync's target; frame_quiet), never saved
    bool hidden = false;   // set_hidden(): nobody sees its picture, so none is drawn; never saved
    // hardware
    DmaState dma[4];
    uint16_t tm_reload[4];
    uint64_t tm_start[4];
    uint16_t keys;
    // the main loop: one fiber for the instance's life, and one module per program, allocated at the
    // program's first load and kept (a reload puts the module's initial host region back), so the
    // addresses a parked loop's stack holds (the fiber's own, the instance's, the module's) never
    // move and a snapshot can copy that stack and put it back (the exec section)
    void* fiber;
    void* caller;
    int fstate;
    uint64_t park_sp;                  // the parked fiber's stack pointer (gba_park_switch's slot)
    uintptr_t stack_top;               // the fiber stack's base (one past its highest byte)
    uint64_t idle_sp;                  // the fiber parked idle (no program): its stack image
    std::vector<uint8_t> idle_stack;
    bool start_req;                    // the idle fiber starts the program when resumed
    alignas(16) uint8_t side_stack[8192];   // gba_park_switch's SwitchToFiber call runs here
    void* modules[kNumPrograms];
    int base_prog;                     // kPrograms index of the last loaded program (-1 none): the
                                       // baselines of EWRAM's and the host region's snapshot deltas
    uint16_t wait_mask;   // IntrWait's flags
    int wait_line;        // gba_pc_wait_vcount's line (-1: an IntrWait)
    bool wait_equal;
    uint16_t raised;      // IRQs raised since Stop began waiting
    ffcc::gba::native::IrqObserver bare_irq;   // load_bare: no program, IRQs to an observer
    void* bare_ctx;
    void (*bare_main)(w2c_env*, void*);        // run_main_bare: a test's main loop (no program)
    void* bare_main_ctx;
    bool in_irq;
    bool on_fiber;
    jmp_buf* jb_fiber;
    jmp_buf* jb_host;
    int unwind;
    ffcc::gba::native::Stats st;
    // the picture: port/gba/ppu's renderer on this instance's memory, a line at each HBlank
    // of lines 0-159 (before its HBlank DMAs, as mGBA draws), finish_frame at VBlank; the finished
    // frame copied to `done` there. A snapshot names the finished frame by hash (A8's ppu section: not
    // 150 KB per client per save); the instance keeps every frame a save named while a live snapshot may
    // name it (it used to keep the last 32 FINISHED frames, which a restore over a
    // catch-up burst outran). Frames are shared, not copied: a save names the buffer `done` points at.
    using Frame = std::shared_ptr<std::vector<uint32_t>>;
    std::unique_ptr<ffcc::gba::ppu::Renderer> ppu;
    uint8_t ppu_written;           // affine reference-point writes since the last line
    Frame done;                    // the last finished frame (240x160, the renderer's words)
    uint64_t done_frame;           // Stats.frames at its end (0: none yet)
    uint64_t done_hash;
    struct Named { uint64_t hash; Frame px; uint64_t seq; };
    std::vector<Named> named;      // the finished frames saves named: the last kNamedRecent saves' and the live set's
    std::vector<uint64_t> live;    // retain_frames: the frames the holder's live snapshots name
    bool live_set;                 // retain_frames was called (the slots): the live set is exact
    uint64_t save_seq;             // saves of this instance
    std::vector<Frame> spare;      // released frame buffers, reused by finish_frame
    bool race_fix;        // the loaded image carries the connection-race fix (link.c's TARGET_PC option)
    ffcc::gba::native::FrameHook frame_hook;   // the lockstep's observers, A6's capture
    void* frame_ctx;
    ffcc::gba::native::FrameHook wait_hook;
    void* wait_ctx;
    uint32_t frames_loaded;   // hardware frame boundaries since the load
    uint32_t iters;           // VBlankIntrWait entries since the load
    std::vector<uint32_t> ml_replay;   // set_mainloop_replay's list
    // set_pass_replay: the next load's and the loaded program's pass ends, the counter, the next pass
    std::vector<uint32_t> mp_next, mp;
    uint32_t mp_counter_next, mp_counter;
    uint64_t mp_k;
    // set_key_replay: the list for the next load, the loaded program's, and the next unread entry
    std::vector<uint8_t> load_io;   // set_load_io's page for the next load
    struct KeyRead { uint32_t iter; uint16_t value; uint32_t offset; uint32_t frame; };
    std::vector<KeyRead> kr_next, kr;
    bool kr_frame_next, kr_frame;   // set_key_replay by pass (the groups' end frames)
    std::vector<uint32_t> kr_groups;  // ... the distinct end frames, ascending
    uint16_t kr_last;               // by frame: the last emulated value up to this frame
    uint64_t kr_pos;
    // set_conn_replay: the list for the next load, the loaded program's, the next unread entry
    std::vector<std::pair<uint32_t, uint8_t>> cr_next, cr;
    uint64_t cr_pos;
    // The loaded program's replay lists by its load count (st.loads, in the stats section), kept from each load
    // a rollback to before a load the abandoned timeline made took the restored program's
    // cursors (kr_pos, mp_k, ml_target: in the time and exec sections) back, but left the lists the excursion's
    // load set, so the restored program read the next program's replay. restore() puts its own lists back.
    struct LoadReplays {
        std::vector<uint32_t> ml, mp;
        uint32_t mp_counter;
        std::vector<KeyRead> kr;
        bool kr_frame;
        std::vector<uint32_t> kr_groups;
        std::vector<std::pair<uint32_t, uint8_t>> cr;
    };
    std::map<uint64_t, LoadReplays> replays_by_load;
    ffcc::gba::native::KeyReadHook key_hook;
    void* key_ctx;
    uint32_t ml_target;
    // the boot's init time model (ProgramDef init_cycles): the cycle (since the load) the init's
    // interrupt enable waits for
    int64_t cost_until;
    const gba_variant* variant;        // the loaded image of a program with several (nullptr: its one)
    bool phase_set;                    // set_load_phase (one-shot, taken by the next load)
    uint32_t phase_vcount, phase_line_cycle;
    ffcc::gba::native::SwiHook swi_hook;
    void* swi_ctx;
    uint64_t vblank_cycle;    // the last line-160 start (the main loop's offset counts from it)
    // sound output (apu.h): the APU's state, the bytes the current I/O store wrote, the host
    ffcc::gba::native::Apu apu;
    uint16_t store_mask;
    void (*audio_hook)(w2c_env*, void*, const int16_t*, size_t, uint32_t);
    void* audio_ctx;
    // P6, the incremental save's base: the blob this instance's memory equalled when the write
    // watch was last reset (empty: none, the next save is a full one), and the baselines' program then
    std::vector<uint8_t> inc_blob;
    int inc_base_prog;
};

namespace {

thread_local gba_bus* t_instantiating = nullptr;
thread_local w2c_env* t_current = nullptr;   // the instance whose code runs on this thread

inline uint16_t io16(const w2c_env* in, uint32_t o) { return (uint16_t)(in->io[o] | in->io[o + 1] << 8); }
inline void set_io16(w2c_env* in, uint32_t o, uint16_t v) { in->io[o] = (uint8_t)v; in->io[o + 1] = (uint8_t)(v >> 8); }
inline uint32_t io32(const w2c_env* in, uint32_t o) { return io16(in, o) | (uint32_t)io16(in, o + 2) << 16; }

[[noreturn]] void unwind(w2c_env* in, int why)
{
    in->unwind = why;
    if (in->on_fiber && in->jb_fiber)
        longjmp(*in->jb_fiber, 1);
    if (in->jb_host)
        longjmp(*in->jb_host, 1);
    std::fprintf(stderr, "gba native: unwind %d with no entry to return to\n", why);
    std::abort();
}

void check_irq(w2c_env* in);
void resume_if_ready(w2c_env* in);
void finish_unwind(w2c_env* in);

void raise_irq(w2c_env* in, uint16_t bit)
{
    set_io16(in, 0x202, io16(in, 0x202) | bit);
    in->raised |= bit;
    check_irq(in);
}

// ---- memory ---------------------------------------------------------------------------------------
uint8_t* ram_byte(w2c_env* in, uint32_t a, bool* io)
{
    *io = false;
    switch (a >> 24) {
    case 0x02: return &in->ewram[a & 0x3FFFF];
    case 0x03: return &in->iwram[a & 0x7FFF];
    case 0x04:
        *io = true;
        return nullptr;
    case 0x05: return &in->pltt[a & 0x3FF];
    case 0x06: {
        uint32_t o = a & 0x1FFFF;
        if (o >= 0x18000) o -= 0x8000;
        return &in->vram[o];
    }
    case 0x07: return &in->oam[a & 0x3FF];
    default:
        if (a >= GBA_HOST_BASE && a - GBA_HOST_BASE < in->host.size())
            return &in->host[a - GBA_HOST_BASE];
        return nullptr;
    }
}

// I/O register reads (16-bit, offset < 0x400, even). `effects`: a program read (JOY_RECV clears
// JOYSTAT's RECV bit, mGBA io.c GBAIORead) rather than a peek.
bool write_only(uint32_t o)
{
    if (o >= 0x10 && o < 0x48) return true;                    // BG offsets, affine, windows
    if (o == 0x4C || o == 0x4E || o == 0x54 || o == 0x56) return true;   // MOSAIC, BLDY
    if (o >= 0xA0 && o < 0xA8) return true;                    // sound FIFOs
    if (o >= 0xB0 && o < 0xE0) {                               // DMA: only CNT_H reads back
        uint32_t r = (o - 0xB0) % 12;
        return r != 10;
    }
    return false;
}

uint16_t timer_count(const w2c_env* in, int n)
{
    // counting from the start write at the prescaler's rate; cascade and timer IRQs are not modelled
    // (neither program uses them: hwscan; the sound driver's TM0 only paces FIFO DMA)
    uint16_t cnt = io16(in, 0x102 + 4 * n);
    if (!(cnt & 0x80) || (cnt & 4))
        return in->tm_reload[n];
    static const uint32_t shift[4] = {0, 6, 8, 10};
    uint64_t ticks = (in->cycles - in->tm_start[n]) >> shift[cnt & 3];
    uint32_t period = 0x10000u - in->tm_reload[n];
    return (uint16_t)(in->tm_reload[n] + ticks % period);
}

void key_read_wait(w2c_env* in, uint32_t offset);

uint16_t io_read16(w2c_env* in, uint32_t o, bool effects)
{
    switch (o) {
    case 0x004: {
        uint16_t v = io16(in, 0x004) & 0xFFF8;
        if (in->vcount >= 160 && in->vcount < 227) v |= 1;
        if (in->line_cycle >= kHblankAt) v |= 2;
        if (in->vcount == (uint32_t)(io16(in, 0x004) >> 8)) v |= 4;
        return v;
    }
    case 0x006: return (uint16_t)in->vcount;
    case 0x100: case 0x104: case 0x108: case 0x10C: return timer_count(in, (int)(o - 0x100) / 4);
    case 0x130: {
        if (effects && in->kr_frame) {   // the key replay by frame (the minigame)
            const uint32_t f = in->frames_loaded;
            const auto g = std::lower_bound(in->kr_groups.begin(), in->kr_groups.end(), f);
            const uint32_t group = g == in->kr_groups.end() ? UINT32_MAX : *g;
            while (in->kr_pos < in->kr.size() && in->kr[in->kr_pos].frame < group)
                in->kr_last = in->kr[in->kr_pos++].value;
            if (in->kr_pos < in->kr.size() && in->kr[in->kr_pos].frame == group)
                in->kr_last = in->kr[in->kr_pos++].value;
            if (in->key_hook)
                in->key_hook(in, in->kr_last, in->iters, (uint32_t)(in->cycles - in->vblank_cycle), f, in->key_ctx);
            return in->kr_last;
        } else if (effects && !in->kr.empty()) {   // the key replay (comparison runs): the emulated read
            while (in->kr_pos < in->kr.size() && in->kr[in->kr_pos].iter < in->iters)
                in->kr_pos++;
            if (in->kr_pos < in->kr.size() && in->kr[in->kr_pos].iter == in->iters) {
                const auto e = in->kr[in->kr_pos++];
                key_read_wait(in, e.offset);
                if (in->key_hook) in->key_hook(in, e.value, in->iters, (uint32_t)(in->cycles - in->vblank_cycle), in->frames_loaded, in->key_ctx);
                return e.value;
            }
        }
        uint16_t v = (uint16_t)(~in->keys & 0x3FF);
        if (g_plant_host_clock) {   // planted: a host-clock read (the determinism check must catch it)
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            v ^= (uint16_t)(q.QuadPart & 0x3FF);   // all ten keys: a run can't miss it
        }
        if (effects && in->key_hook) in->key_hook(in, v, in->iters, (uint32_t)(in->cycles - in->vblank_cycle), in->frames_loaded, in->key_ctx);
        return v;
    }
    case 0x150: case 0x152:
        if (effects) in->io[0x158] &= (uint8_t)~2;   // JOYSTAT RECV
        return io16(in, o);
    default:
        return write_only(o) ? 0 : io16(in, o);
    }
}

void dma_run(w2c_env* in, int ch);

void dma_write_cnt(w2c_env* in, int ch, uint16_t v)
{
    uint32_t base = 0xB0 + 12u * (uint32_t)ch;
    uint16_t old = io16(in, base + 10);
    v &= ch == 3 ? 0xFFE0 : 0xF7E0;
    set_io16(in, base + 10, v);
    DmaState& d = in->dma[ch];
    if (!(v & 0x8000)) {
        d.armed = false;
        return;
    }
    if (old & 0x8000)
        return;   // already enabled: the new control applies on its next start (repeat)
    if ((ch == 1 || ch == 2) && ((v >> 12) & 3) == 3) {
        // a sound FIFO DMA: 32-bit, the destination fixed, whatever was written (GBATEK "DMA Transfers";
        // the control register as mGBA keeps it, src/gba/audio.c GBAAudioScheduleFifoDma). The FIFO's
        // timer-paced transfers are the.
        v = (uint16_t)((v & ~0x0060) | 0x0040 | 0x0400);
        set_io16(in, base + 10, v);
    }
    uint32_t sad = io32(in, base), dad = io32(in, base + 4);
    auto mask = [&](uint32_t a, uint32_t m) { return a >= GBA_HOST_BASE ? a : (a & m); };
    d.src = mask(sad, ch == 0 ? 0x07FFFFFF : 0x0FFFFFFF);
    d.dst = mask(dad, ch == 3 ? 0x0FFFFFFF : 0x07FFFFFF);
    uint32_t n = io16(in, base + 8) & (ch == 3 ? 0xFFFF : 0x3FFF);
    d.count = n ? n : (ch == 3 ? 0x10000 : 0x4000);
    d.armed = true;
    if (((v >> 12) & 3) == 0)
        dma_run(in, ch);
}

void dma_run(w2c_env* in, int ch)
{
    uint32_t base = 0xB0 + 12u * (uint32_t)ch;
    uint16_t cnt = io16(in, base + 10);
    DmaState& d = in->dma[ch];
    int width = (cnt & 0x400) ? 4 : 2;
    int step_of[4] = {width, -width, 0, width};
    int ss = step_of[(cnt >> 7) & 3], ds = step_of[(cnt >> 5) & 3];
    uint32_t src = d.src & ~(uint32_t)(width - 1), dst = d.dst & ~(uint32_t)(width - 1);
    in->st.dmas++;
    g_in_dma = true;
    for (uint32_t i = 0; i < d.count; i++) {
        uint32_t v = gba_bus_read(&in->bus, src, width);
        gba_bus_write(&in->bus, dst, width, v);
        src += (uint32_t)ss;
        dst += (uint32_t)ds;
    }
    g_in_dma = false;
    d.src = src;
    d.dst = dst;
    uint32_t timing = (cnt >> 12) & 3;
    if ((cnt & 0x200) && timing != 0) {   // repeat: the count reloads, the destination with mode 3
        uint32_t n = io16(in, base + 8) & (ch == 3 ? 0xFFFF : 0x3FFF);
        d.count = n ? n : (ch == 3 ? 0x10000 : 0x4000);
        if (((cnt >> 5) & 3) == 3)
            d.dst = io32(in, base + 4) & (ch == 3 ? 0x0FFFFFFF : 0x07FFFFFF);
    } else {
        set_io16(in, base + 10, cnt & 0x7FFF);
        d.armed = false;
    }
    if (cnt & 0x4000)
        raise_irq(in, (uint16_t)(0x100 << ch));
}

void dma_timed(w2c_env* in, uint32_t timing)
{
    for (int ch = 0; ch < 4; ch++) {
        uint16_t cnt = io16(in, 0xB0 + 12u * (uint32_t)ch + 10);
        if (in->dma[ch].armed && (cnt & 0x8000) && ((cnt >> 12) & 3) == timing)
            dma_run(in, ch);
    }
}

void keypad_check(w2c_env* in)
{
    uint16_t kc = io16(in, 0x132);
    if (!(kc & 0x4000))
        return;
    uint16_t sel = kc & 0x3FF, pressed = in->keys & 0x3FF;
    bool hit = (kc & 0x8000) ? sel && (pressed & sel) == sel : (pressed & sel) != 0;
    if (hit)
        raise_irq(in, 0x1000);
}

// ---- sound output (apu.h) ---------------------------------------------------------------------------
bool apu_timer(void* ctx, int n, uint64_t* period, uint64_t* start)
{
    w2c_env* in = static_cast<w2c_env*>(ctx);
    uint16_t cnt = io16(in, 0x102 + 4 * uint32_t(n));
    if (!(cnt & 0x80) || (cnt & 4))
        return false;
    static const uint32_t shift[4] = {0, 6, 8, 10};
    *period = uint64_t(0x10000u - in->tm_reload[n]) << shift[cnt & 3];
    *start = in->tm_start[n];
    return true;
}

// the FIFO's DMA: channel 1 or 2, enabled in special timing, aimed at FIFO A (0x040000A0) or B
// (0x040000A4): four words from its source (GBATEK "DMA Sound A/B": the count and destination
// control are ignored), its IRQ if asked
int apu_fifo_dma(void* ctx, int fifo, uint32_t words[4])
{
    w2c_env* in = static_cast<w2c_env*>(ctx);
    for (int ch = 1; ch <= 2; ch++) {
        uint32_t base = 0xB0 + 12u * uint32_t(ch);
        uint16_t cnt = io16(in, base + 10);
        DmaState& d = in->dma[ch];
        if (!d.armed || !(cnt & 0x8000) || ((cnt >> 12) & 3) != 3 ||
            (io32(in, base + 4) & 0x0FFFFFFF) != 0x040000A0u + 4u * uint32_t(fifo))
            continue;
        int step = ((cnt >> 7) & 3) == 1 ? -4 : ((cnt >> 7) & 3) == 2 ? 0 : 4;
        uint32_t src = d.src & ~3u;
        for (int i = 0; i < 4; i++) {
            words[i] = gba_bus_read(&in->bus, src, 4);
            src += uint32_t(step);
        }
        d.src = src;
        in->st.dmas++;
        if (cnt & 0x4000)
            raise_irq(in, uint16_t(0x100 << ch));
        return 4;
    }
    return 0;
}

void apu_post(void* ctx, const int16_t* lr, size_t n, uint32_t rate)
{
    w2c_env* in = static_cast<w2c_env*>(ctx);
    if (in->audio_hook)
        in->audio_hook(in, in->audio_ctx, lr, n, rate);
}

ffcc::gba::native::ApuHost apu_host(w2c_env* in) { return {in, in->io, apu_timer, apu_fifo_dma, apu_post}; }

void apu_sync(w2c_env* in)
{
    if (in->loaded && in->cycles > in->apu.cycle)
        ffcc::gba::native::apu_run(in->apu, apu_host(in), in->cycles);
}

// The sound registers as they read back (GBATEK "GBA Sound Control Registers": the length, initial and
// FIFO-reset bits are write-only; mGBA's src/gba/io.c GBAIOWrite keeps the same masks), and with the
// master enable (SOUNDCNT_X bit 7) off, 0x060-0x081 read-only, cleared when it is turned off. The
// PSG's own state (SOUNDCNT_X bits 0-3, the channels) is the.
bool sound_write(w2c_env* in, uint32_t o, uint16_t v)
{
    if (o < 0x60 || o > 0x88)
        return false;
    if (o <= 0x80 && !(in->io[0x84] & 0x80))
        return true;
    switch (o) {
    case 0x60: v &= 0x007F; break;
    case 0x62: case 0x68: v &= 0xFFC0; break;
    case 0x64: case 0x6C: case 0x74: v &= 0x4000; break;
    case 0x70: v &= 0x00E0; break;
    case 0x72: v &= 0xE000; break;
    case 0x78: v &= 0xFF00; break;
    case 0x7C: v &= 0x40FF; break;
    case 0x80: v &= 0xFF77; break;
    case 0x82: v &= 0x770F; break;
    case 0x84:
        v = (uint16_t)((v & 0x0080) | (io16(in, 0x84) & 0xF));
        if (!(v & 0x80)) {
            for (uint32_t r = 0x60; r < 0x82; r += 2) set_io16(in, r, 0);
            set_io16(in, 0x82, io16(in, 0x82) & 0xFF00);
        }
        break;
    case 0x88: v &= 0xC3FE; break;
    default: break;   // 0x066, 0x06A, 0x06E, 0x076, 0x07A, 0x07E, 0x086, 0x08A: unused
    }
    set_io16(in, o, v);
    return true;
}

void io_write16(w2c_env* in, uint32_t o, uint16_t v)
{
    if ((o >= 0x60 && o < 0xE0) || (o >= 0x100 && o < 0x110))
        apu_sync(in);   // sound, DMA and timer writes: the APU runs up to the store first
    if (o >= 0x60 && o < 0xB0) {
        const ffcc::gba::native::ApuHost h = apu_host(in);
        const bool ignored = o <= 0x80 && !(in->io[0x84] & 0x80);   // master enable off: the PSG registers read-only
        if (!sound_write(in, o, v))
            set_io16(in, o, v);   // wave RAM, the FIFOs
        if (o == 0xA2 || o == 0xA6)   // a FIFO word is complete with its high half
            ffcc::gba::native::apu_fifo_write(in->apu, o == 0xA6, io32(in, o - 2));
        else if (o < 0xA0 && !ignored)   // the APU sees the value written (the register keeps only what reads back)
            ffcc::gba::native::apu_write(in->apu, h, o, v, in->store_mask ? in->store_mask : 0xFFFF);
        return;
    }
    // the display registers' bits (GBATEK "LCD I/O"; as mGBA's renderer keeps them, src/gba/renderers/
    // video-software.c): BG0/BG1CNT's bit 13 unused, the scroll offsets 9 bits, the window and blend
    // controls their fields (measured: a negative BGxVOFS stored as 0xFFFC natively, 0x1FC on mGBA)
    if (o >= 0x10 && o <= 0x1E) {
        set_io16(in, o, v & 0x01FF);
        return;
    }
    switch (o) {
    case 0x008: case 0x00A: set_io16(in, o, v & 0xDFFF); return;
    case 0x048: case 0x04A: set_io16(in, o, v & 0x3F3F); return;
    case 0x050: set_io16(in, o, v & 0x3FFF); return;
    case 0x052: set_io16(in, o, v & 0x1F1F); return;
    case 0x054: set_io16(in, o, (v & 0x1F) > 0x10 ? 0x10 : (v & 0x1F)); return;
    default: break;
    }
    switch (o) {
    case 0x000: set_io16(in, o, v & 0xFFF7); return;
    case 0x004: set_io16(in, o, v & 0xFFF8); return;   // the flags are computed on read
    case 0x006: return;                                // VCOUNT: read only
    case 0x100: case 0x104: case 0x108: case 0x10C:
        in->tm_reload[(o - 0x100) / 4] = v;
        set_io16(in, o, v);
        return;
    case 0x102: case 0x106: case 0x10A: case 0x10E: {
        int n = (int)(o - 0x102) / 4;
        uint16_t old = io16(in, o);
        if (!(old & 0x80) && (v & 0x80))
            in->tm_start[n] = in->cycles;
        set_io16(in, o, v & 0xC7);
        return;
    }
    case 0x130: return;                                // KEYINPUT: read only
    case 0x132: set_io16(in, o, v & 0xC3FF); keypad_check(in); return;
    case 0x134:                                        // RCNT (mGBA sio.c GBASIOWriteRCNT, no driver hook)
        set_io16(in, o, (uint16_t)((v & 0xC000) | (v & 0x01F0) | (io16(in, o) & 0x000F)));
        return;
    case 0x140:                                        // JOYCNT: bits 0-2 write 1 to clear, bit 6 IRQ
        set_io16(in, o, (uint16_t)((v & 0x40) | (io16(in, o) & ~(v & 7) & ~0x40)));
        return;
    case 0x154: case 0x156: {                          // JOY_TRANS: a write sets JOYSTAT's SEND bit
        bool same = io16(in, o) == v;
        set_io16(in, o, v);
        if (!(g_plant_send_once && same))               // planted: only a changed value (the control)
            in->io[0x158] |= 8;
        return;
    }
    case 0x158: set_io16(in, o, (uint16_t)((v & 0x30) | (io16(in, o) & ~0x30))); return;
    case 0x200: set_io16(in, o, v & 0x3FFF); check_irq(in); return;
    case 0x202: set_io16(in, o, io16(in, o) & ~v); return;
    case 0x208: set_io16(in, o, v & 1); check_irq(in); return;
    default:
        break;
    }
    if (o >= 0xB0 && o < 0xE0 && (o - 0xB0) % 12 == 10) {
        dma_write_cnt(in, (int)(o - 0xB0) / 12, v);
        return;
    }
    if (o >= 0x28 && o < 0x30)        // BG2X / BG2Y: the renderer reloads its reference point
        in->ppu_written |= o < 0x2C ? ffcc::gba::ppu::kBg2X : ffcc::gba::ppu::kBg2Y;
    else if (o >= 0x38 && o < 0x40)   // BG3X / BG3Y
        in->ppu_written |= o < 0x3C ? ffcc::gba::ppu::kBg3X : ffcc::gba::ppu::kBg3Y;
    set_io16(in, o, v);
}

uint32_t mem_read(w2c_env* in, uint32_t a, int size, bool effects)
{
    if ((a >> 24) == 0x04) {
        uint32_t o = a & 0x00FFFFFF;
        if (o >= 0x400)
            return 0;
        if (size == 4)
            return io_read16(in, o & ~3u, effects) | (uint32_t)io_read16(in, (o & ~3u) + 2, effects) << 16;
        uint16_t h = io_read16(in, o & ~1u, effects);
        return size == 2 ? h : (uint32_t)(h >> ((o & 1) * 8)) & 0xFF;
    }
    uint32_t v = 0;
    for (int i = 0; i < size; i++) {
        bool io;
        uint8_t* p = ram_byte(in, a + (uint32_t)i, &io);
        if (!p) {
            const uint32_t b = a + (uint32_t)i;
            if ((b >> 24) >= 0x08 && (b >> 24) <= 0x0D) {
                // the GamePak ROM space with no cartridge: open bus, each halfword reads as its address
                // / 2 (GBATEK "GBA Unpredictable Things"; mGBA's out-of-bounds ROM loads). The minigame
                // reads the header's 0xAC and 0xB2 into its link context (MgJoyBus.cpp Link_InitState),
                // which the GameCube compares
                v |= (((b & ~1u) >> 1) >> ((b & 1) * 8) & 0xFFu) << (8 * i);
            } else if ((a >> 24) >= 0x08 || (a >> 24) == 0x00) {
                // BIOS (absent natively) and the cartridge's SRAM space (none): read as zero
            } else if (effects) {
                in->st.unmapped++;
            }
            continue;
        }
        v |= (uint32_t)*p << (8 * i);
    }
    return v;
}

void init_hold(w2c_env* in);

void mem_write(w2c_env* in, uint32_t a, int size, uint32_t v)
{
    if (g_nwatch && a >= g_nwatch_lo && a < g_nwatch_hi)
        g_nwatch(in, a, v, size, g_in_dma);
    uint32_t region = a >> 24;
    if (region == 0x04) {
        uint32_t o = a & 0x00FFFFFF;
        if (o >= 0x400)
            return;
        if ((o & ~3u) == 0x200) {   // IE: the init time model holds the init's first interrupt enable
            const uint32_t ie = size == 4 ? (o == 0x200 ? v & 0xFFFF : 0) : size == 2 ? (o == 0x200 ? v : 0)
                              : o == 0x200 ? (v & 0xFF) : o == 0x201 ? (v & 0xFF) << 8 : 0;
            if (ie & 0x1FFF)
                init_hold(in);
        }
        in->store_mask = size == 1 ? ((o & 1) ? 0xFF00 : 0x00FF) : 0xFFFF;
        struct Reset { w2c_env* in; ~Reset() { in->store_mask = 0; } } reset{in};
        if (size == 4) {
            io_write16(in, o & ~3u, (uint16_t)v);
            io_write16(in, (o & ~3u) + 2, (uint16_t)(v >> 16));
        } else if (size == 2) {
            io_write16(in, o & ~1u, (uint16_t)v);
        } else {
            uint32_t h = o & ~1u, sh = (o & 1) * 8;
            if (o == 0x300 || o == 0x301) {   // POSTFLG / HALTCNT (the BIOS's)
                if (o == 0x300) in->io[0x300] = (uint8_t)v;
                return;
            }
            bool w1c = h == 0x202 || h == 0x140;
            uint16_t merged = w1c ? (uint16_t)((v & 0xFF) << sh)
                                  : (uint16_t)((io16(in, h) & ~(0xFF << sh)) | ((v & 0xFF) << sh));
            io_write16(in, h, merged);
        }
        return;
    }
    if (size == 1 && (region == 0x05 || region == 0x06 || region == 0x07)) {
        // 8-bit writes: palette and BG VRAM store the byte in both halves of the halfword; OAM and
        // OBJ VRAM ignore them (GBATEK "GBA Memory Map")
        if (region == 0x07)
            return;
        if (region == 0x06) {
            uint32_t o = a & 0x1FFFF;
            uint32_t mode = io16(in, 0) & 7;
            if (o >= (mode >= 3 ? 0x14000u : 0x10000u))
                return;
        }
        mem_write(in, a & ~1u, 2, (v & 0xFF) * 0x0101u);
        return;
    }
    for (int i = 0; i < size; i++) {
        bool io;
        uint8_t* p = ram_byte(in, a + (uint32_t)i, &io);
        if (!p) {
            if (region != 0x00 && region < 0x08)
                in->st.unmapped++;
            else if (region >= 0x0E)
                in->st.unmapped++;
            continue;
        }
        *p = (uint8_t)(v >> (8 * i));
    }
}

// ---- interrupts, the main loop ------------------------------------------------------------------
// one IRQ: the program's intr_main, or for a bare instance (tests) intr_main's acknowledgement in C
// and the observer
void run_intr(w2c_env* in)
{
    if (in->module) {
        in->prog->intr(in->module);
        return;
    }
    static const uint16_t order[] = {0x80, 0x1, 0x2, 0x4, 0x8, 0x10, 0x20, 0x40, 0x100, 0x200, 0x400, 0x800, 0x1000, 0x2000};
    uint16_t pending = io16(in, 0x200) & io16(in, 0x202);
    for (uint16_t bit : order)
        if (pending & bit) {
            set_io16(in, 0x202, io16(in, 0x202) & ~bit);
            in->bare_irq(in, bit, in->bare_ctx);
            return;
        }
}

void dispatch(w2c_env* in)
{
    in->in_irq = true;
    if (in->on_fiber) {
        // nested in the main loop (it raised the IRQ itself): an unwind lands on the fiber's entry
        for (int k = 0; k < 16; k++) {
            if (!(io16(in, 0x208) & 1) || !(io16(in, 0x200) & io16(in, 0x202) & 0x3FFF))
                break;
            in->st.irqs++;
            run_intr(in);
        }
        in->in_irq = false;
        return;
    }
    jmp_buf jb;
    jmp_buf* saved = in->jb_host;
    w2c_env* prev = t_current;
    t_current = in;
    if (setjmp(jb) == 0) {
        in->jb_host = &jb;
        in->bus.budget = kBudget;
        for (int k = 0; k < 16; k++) {
            if (!(io16(in, 0x208) & 1) || !(io16(in, 0x200) & io16(in, 0x202) & 0x3FFF))
                break;
            in->st.irqs++;
            run_intr(in);
        }
    }
    in->jb_host = saved;
    t_current = prev;
    in->in_irq = false;
    if (in->unwind)
        finish_unwind(in);
}

void check_irq(w2c_env* in)
{
    if (!in->loaded || in->in_irq || (!in->module && !in->bare_irq))
        return;
    if ((io16(in, 0x208) & 1) && (io16(in, 0x200) & io16(in, 0x202) & 0x3FFF))
        dispatch(in);
}

}  // namespace

// The park: the fiber leaves for the host with every callee-saved register (rbx, rbp, rdi, rsi,
// r12-r15, xmm6-xmm15, MXCSR, the x87 control word) pushed on its own stack and its stack pointer in
// *slot, then calls SwitchToFiber on a side stack (the instance's, apart from the fiber's: the frame
// the OS returns through must not be in a span a restore overwrites, measured: a deeper snapshot put
// back over it crashed the return); when resumed, it takes its stack pointer from *slot again, not
// from where it left. So everything the parked main loop is, is the stack span [*slot, stack top):
// a snapshot copies it, and a restore copies it back and sets *slot. x64 Windows ABI: the slot
// in rcx, the fiber to switch to in rdx, SwitchToFiber in r8, the side stack's top (16-aligned) in r9.
extern "C" void gba_park_switch(uint64_t* slot, void* to, void(WINAPI* sw)(void*), void* side_top);
#if defined(__aarch64__)
#include "../../compat/linux/arm64_switch.h"
#endif
#if defined(__aarch64__)
FFCC_ARM64_PARK("gba_park_switch");   // the Android build
#elif defined(__linux__)
// The same park for the System V ABI (the Linux build; SwitchToFiber is
// port/compat/linux/win32_lite.cpp's): callee-saved rbx, rbp, r12-r15, MXCSR and the x87 control
// word; the slot in rdi, the fiber in rsi, SwitchToFiber in rdx, the side stack's top in rcx; no
// shadow space.
__asm__(".text\n"
        ".globl gba_park_switch\n"
        ".p2align 4\n"
        "gba_park_switch:\n"
        "  pushq %rbp\n  pushq %rbx\n  pushq %r12\n  pushq %r13\n  pushq %r14\n  pushq %r15\n"
        "  subq $8, %rsp\n"
        "  stmxcsr (%rsp)\n  fnstcw 4(%rsp)\n"
        "  movq %rsp, (%rdi)\n"
        "  movq %rdi, %rbx\n"
        "  movq %rsi, %rdi\n"
        "  movq %rcx, %rsp\n"
        "  callq *%rdx\n"
        "  movq (%rbx), %rsp\n"
        "  ldmxcsr (%rsp)\n  fldcw 4(%rsp)\n"
        "  addq $8, %rsp\n"
        "  popq %r15\n  popq %r14\n  popq %r13\n  popq %r12\n  popq %rbx\n  popq %rbp\n"
        "  retq\n");
#else
__asm__(".text\n"
        ".globl gba_park_switch\n"
        ".p2align 4\n"
        "gba_park_switch:\n"
        "  pushq %rbp\n  pushq %rbx\n  pushq %rdi\n  pushq %rsi\n"
        "  pushq %r12\n  pushq %r13\n  pushq %r14\n  pushq %r15\n"
        "  subq $168, %rsp\n"
        "  movaps %xmm6, 0(%rsp)\n  movaps %xmm7, 16(%rsp)\n  movaps %xmm8, 32(%rsp)\n"
        "  movaps %xmm9, 48(%rsp)\n  movaps %xmm10, 64(%rsp)\n  movaps %xmm11, 80(%rsp)\n"
        "  movaps %xmm12, 96(%rsp)\n  movaps %xmm13, 112(%rsp)\n  movaps %xmm14, 128(%rsp)\n"
        "  movaps %xmm15, 144(%rsp)\n"
        "  stmxcsr 160(%rsp)\n  fnstcw 164(%rsp)\n"
        "  movq %rsp, (%rcx)\n"
        "  movq %rcx, %rbx\n"
        "  movq %rdx, %rcx\n"
        "  movq %r9, %rsp\n"
        "  subq $32, %rsp\n"
        "  callq *%r8\n"
        "  movq (%rbx), %rsp\n"
        "  ldmxcsr 160(%rsp)\n  fldcw 164(%rsp)\n"
        "  movaps 0(%rsp), %xmm6\n  movaps 16(%rsp), %xmm7\n  movaps 32(%rsp), %xmm8\n"
        "  movaps 48(%rsp), %xmm9\n  movaps 64(%rsp), %xmm10\n  movaps 80(%rsp), %xmm11\n"
        "  movaps 96(%rsp), %xmm12\n  movaps 112(%rsp), %xmm13\n  movaps 128(%rsp), %xmm14\n"
        "  movaps 144(%rsp), %xmm15\n"
        "  addq $168, %rsp\n"
        "  popq %r15\n  popq %r14\n  popq %r13\n  popq %r12\n"
        "  popq %rsi\n  popq %rdi\n  popq %rbx\n  popq %rbp\n"
        "  retq\n");
#endif

namespace {

void park(w2c_env* in) { gba_park_switch(&in->park_sp, in->caller, &SwitchToFiber, in->side_stack + sizeof in->side_stack); }

// The fiber: parked idle until a program starts, the program's AgbMain (which never returns but by
// an unwind: a trap, HardReset, a halt), then idle again. Its first park is the idle image a drop
// puts back (reset_fiber_idle).
void CALLBACK fiber_proc(void* p)
{
    w2c_env* in = static_cast<w2c_env*>(p);
    in->stack_top = (uintptr_t)reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase;
    jmp_buf jb;
    for (;;) {
        do {
            if (in->fstate == kFiberRunning)   // resumed into the idle park (a stack dropped: the control)
                in->fstate = kFiberEnded;
            park(in);
        } while (!in->start_req);
        in->start_req = false;
        if (setjmp(jb) == 0) {
            in->jb_fiber = &jb;
            if (in->bare_main)
                in->bare_main(in, in->bare_main_ctx);   // a test's main loop (run_main_bare): it may return
            else
                in->prog->main(in->module);   // AgbMain never returns
        }
        in->fstate = kFiberEnded;
    }
}

// the fiber, created once per instance and run to its idle park
void ensure_fiber(w2c_env* in)
{
    if (in->fiber)
        return;
    in->fiber = CreateFiberEx(64 * 1024, 1024 * 1024, 0, fiber_proc, in);
    if (!in->fiber) {
        std::fprintf(stderr, "gba native: CreateFiberEx failed (%lu)\n", GetLastError());
        std::abort();
    }
    in->caller = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiber(nullptr);
    SwitchToFiber(in->fiber);
    in->idle_sp = in->park_sp;
    in->idle_stack.assign(reinterpret_cast<const uint8_t*>(in->park_sp), reinterpret_cast<const uint8_t*>(in->stack_top));
}

// a parked fiber back to its idle park (the program's frames dropped: C code, nothing to unwind)
void reset_fiber_idle(w2c_env* in)
{
    if (!in->fiber)
        return;
    std::memcpy(reinterpret_cast<void*>(in->idle_sp), in->idle_stack.data(), in->idle_stack.size());
    in->park_sp = in->idle_sp;
}

void switch_into(w2c_env* in)
{
    void* me = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiber(nullptr);
    in->caller = me;
    in->fstate = kFiberRunning;
    in->on_fiber = true;
    w2c_env* prev = t_current;
    t_current = in;
    in->st.main_resumes++;
    in->bus.budget = kBudget;
    SwitchToFiber(in->fiber);
    t_current = prev;
    in->on_fiber = false;
    if (in->unwind)
        finish_unwind(in);
}

void start_main(w2c_env* in)
{
    in->boot_stage = 0;
    ensure_fiber(in);
    in->start_req = true;
    switch_into(in);
}

bool wait_over(const w2c_env* in)
{
    if (in->wait_line == -4)   // the init time model: the init's interrupt enable (init_hold)
        return (int64_t)in->cycles >= in->cost_until;
    if (in->wait_line == -3)   // the main-loop timing replay: the emulated iteration's end frame
        return in->frames_loaded >= in->ml_target;
    if (in->wait_line == -5)   // gba_pc_wait_irq: any interrupt IE enables, raised (its handler has run)
        return (in->raised & io16(in, 0x200) & 0x3FFF) != 0;
    if (in->wait_line == -2)   // Stop: a keypad, serial or game pak IRQ requested and raised
        return (in->raised & io16(in, 0x200) & 0x3080) != 0;
    if (in->wait_line >= 0)
        return ((int)in->vcount == in->wait_line) != in->wait_equal;
    return ((in->iwram[kIntrCheck] | in->iwram[kIntrCheck + 1] << 8) & in->wait_mask) != 0;
}

// The main loop's place in the frame (the cost model, set_mainloop_offset): woken by
// VBlank (its IntrWait, or the main-loop replay's wait), it starts its work `g_ml_offset` cycles after
// the line-160 start, where mGBA's client starts its link work (measured); other waits are not gated.
bool gate_open(const w2c_env* in)
{
    if (!g_ml_offset || (in->wait_line != -1 && in->wait_line != -3))
        return true;
    return in->cycles >= in->vblank_cycle + g_ml_offset;
}

void resume_if_ready(w2c_env* in)
{
    if (in->loaded && in->fstate == kFiberWaiting && !in->on_fiber && wait_over(in) && gate_open(in))
        switch_into(in);
}

// the main loop blocks (on its fiber) until wait_over(): the scheduler resumes it
void block(w2c_env* in)
{
    in->fstate = kFiberWaiting;
    in->on_fiber = false;
    park(in);
    in->on_fiber = true;
    in->fstate = kFiberRunning;
}

// the boot's init time model (ProgramDef init_cycles): the main loop, still in its init (before its
// first VBlankIntrWait), about to enable an interrupt, waits until the init's measured duration since
// the load has passed (interrupts stay as the init left them meanwhile: off)
void init_hold(w2c_env* in)
{
    if (!in->on_fiber || in->in_irq || !in->loaded || !in->prog || !in->prog->init_cycles || in->iters != 0 ||
        (int64_t)in->cycles >= (int64_t)in->prog->init_cycles)
        return;
    const uint64_t from = in->cycles;
    in->cost_until = (int64_t)in->prog->init_cycles;
    in->wait_line = -4;
    while (!wait_over(in))
        block(in);
    in->wait_line = -1;
    in->st.init_held += in->cycles - from;
    if (std::getenv("FFCC_GBA_INIT_TRACE"))
        std::fprintf(stderr, "gba native: %s init: interrupt enable held from cycle %llu to %llu (tick %lld)\n",
                     in->prog->name, (unsigned long long)from, (unsigned long long)in->cycles, (long long)in->synced_tick);
}

// the key replay: the main loop's KEYINPUT read waits until `offset` cycles after this frame's line 160
// (the emulated read's place in its frame), so the iteration's work after it lands where the emulated
// one's does; only on the main loop (a handler's read is not held), never past a frame
void key_read_wait(w2c_env* in, uint32_t offset)
{
    if (!in->on_fiber || in->in_irq || offset >= kLineCycles * kLines)
        return;
    const uint64_t target = in->vblank_cycle + offset;
    if (in->cycles >= target)
        return;
    in->cost_until = (int64_t)target;
    in->wait_line = -4;
    while (!wait_over(in))
        block(in);
    in->wait_line = -1;
}

void drop_program(w2c_env* in)
{
    if (in->fstate == kFiberWaiting)
        reset_fiber_idle(in);   // the program's frames dropped; the fiber and its stack stay
    in->module = nullptr;       // the module stays allocated for the program's next load
    in->loaded = false;
    in->fstate = kFiberNone;
    in->in_irq = false;
    in->on_fiber = false;
    in->boot_stage = 0;
}

void finish_unwind(w2c_env* in)
{
    int why = in->unwind;
    in->unwind = kUnwindNone;
    if (why == kUnwindHardReset)
        in->st.hard_resets++;
    if (why == kUnwindTrap)
        std::fprintf(stderr, "gba native: %s trapped (%d) at cycle %llu: back to no program\n", in->prog ? in->prog->name : "bare",
                     in->st.last_trap, (unsigned long long)in->cycles);
    drop_program(in);   // HardReset: "back to no program"; a trap or halt: the same
}

// ---- the picture ------------------------------------------------------------------------------
constexpr size_t kFramePx = (size_t)ffcc::gba::ppu::kWidth * ffcc::gba::ppu::kHeight;

uint64_t frame_hash(const uint32_t* px)
{
    uint64_t h = 0xCBF29CE484222325ull;
    const uint64_t* w = reinterpret_cast<const uint64_t*>(px);
    for (size_t i = 0; i < kFramePx / 2; i++)
        h = (h ^ w[i]) * 0x100000001B3ull;
    return h;
}

// the frames saves named. Kept: those the last kNamedRecent saves named (a holder that never
// calls retain_frames: the P4 probes, a test's save-run-restore), every frame of the live set retain_frames
// gave (its slots' blobs, exact however many frames finished since), and the current one.
constexpr uint64_t kNamedRecent = 16;
w2c_env::Named* find_named(w2c_env* in, uint64_t hash)
{
    for (auto& n : in->named)
        if (n.hash == hash)
            return &n;
    return nullptr;
}
void prune_named(w2c_env* in)
{
    size_t k = 0;
    for (size_t i = 0; i < in->named.size(); i++) {
        w2c_env::Named& n = in->named[i];
        const bool keep = n.seq + kNamedRecent > in->save_seq || n.hash == in->done_hash ||
                          (in->live_set && std::find(in->live.begin(), in->live.end(), n.hash) != in->live.end());
        if (keep) {
            if (k != i) in->named[k] = std::move(n);
            k++;
        } else if (n.px.use_count() == 1 && in->spare.size() < 4) {
            in->spare.push_back(std::move(n.px));
        }
    }
    in->named.resize(k);
}
void name_frame(w2c_env* in)   // a save names the current finished frame
{
    ++in->save_seq;
    if (w2c_env::Named* n = find_named(in, in->done_hash))
        n->seq = in->save_seq;
    else
        in->named.push_back({in->done_hash, in->done, in->save_seq});
    prune_named(in);
}

// whether the frame finishing at cycle `finish` goes undrawn in a quiet replay. The picture
// a client shows is its last finished frame, so the live fields start from the last frame finished before them and
// finish the one in progress: those two are drawn, every earlier one is never seen. A frame is needed when the next
// one finishes after the live fields' start (finish + one frame > E, E in this client's cycles, with 4 lines' margin
// for the tick-to-cycle rounding). Before this fix the replay's last 2 fields drew (~2 frames, of which 1-1.3 seen)
bool frame_quiet(const w2c_env* in, uint64_t finish)
{
    if (in->hidden)
        return true;
    if (!s_p6_live_tick)
        return port_p6_quiet() != 0;
    const int64_t e = s_p6_live_tick();
    if (e < 0)
        return false;   // live (or a replayed field that draws everything)
    constexpr uint64_t kFrame = uint64_t(kLineCycles) * kLines, kMargin = 4ull * kLineCycles;
    const double ec = double(in->sync_cycle) + double(e - in->synced_tick) * double(kGbaHz) / double(kTbHz);
    return double(finish + kFrame + kMargin) <= ec;
}
uint64_t frame_finish(const w2c_env* in)   // the cycle the frame now drawn finishes at (line 160 starts)
{
    const uint64_t lines = in->vcount < 160 ? 160 - in->vcount : kLines - in->vcount + 160;
    return in->cycles + lines * kLineCycles - in->line_cycle;
}

void draw_line(w2c_env* in)
{
    if (frame_quiet(in, frame_finish(in))) return;   // a quiet replay draws no GBA picture nobody sees
    const ffcc::gba::ppu::Line l{in->vram, in->pltt, in->oam, reinterpret_cast<const uint16_t*>(in->io), in->ppu_written};
    in->ppu->draw_line((int)in->vcount, l);
    in->ppu_written = 0;
}

void finish_frame(w2c_env* in)
{
    const bool replay = s_p6_live_tick && s_p6_live_tick() >= 0;   // counted under the rule only
    static const bool s_log = std::getenv("FFCC_RB_GBA_LOG") != nullptr;   // a diagnostic
    if (s_log && replay)
        std::fprintf(stderr, "[gbaframe] %p cycles %llu synced_tick %lld sync_cycle %llu live_tick %lld quiet %d\n",
                     (const void*)in, (unsigned long long)in->cycles, (long long)in->synced_tick,
                     (unsigned long long)in->sync_cycle, (long long)s_p6_live_tick(), int(frame_quiet(in, in->cycles)));
    if (frame_quiet(in, in->cycles)) {   // the frame count moves; the finished picture and its hashes stay the last drawn
        in->done_frame = in->st.frames;
        if (replay) ++s_gba_frames_skipped;
        return;
    }
    if (replay) ++s_gba_frames_drawn;
    in->ppu->finish_frame(reinterpret_cast<const uint16_t*>(in->io));
    if (in->done.use_count() > 1) {   // a save named this buffer: the new frame gets another
        if (!in->spare.empty()) {
            in->done = std::move(in->spare.back());
            in->spare.pop_back();
        } else {
            in->done = std::make_shared<std::vector<uint32_t>>(kFramePx);
        }
    }
    std::memcpy(in->done->data(), in->ppu->frame(), kFramePx * 4);
    in->done_frame = in->st.frames;
    in->done_hash = frame_hash(in->done->data());
}

// ---- time -----------------------------------------------------------------------------------------
// a line start, in mGBA's order (src/gba/video.c _startHdraw): the VCount match's IF bit, then at line
// 160 the VBlank DMAs, VBlank's IF bit and the frame's end (the lockstep's hook); the handlers run
// after, as the ARM7 takes the IRQ once the event is processed
void new_line(w2c_env* in)
{
    apu_sync(in);
    in->vcount = (in->vcount + 1) % kLines;
    uint16_t ds = io16(in, 0x004);
    uint16_t bits = 0;
    if ((ds & 0x20) && in->vcount == (uint32_t)(ds >> 8))
        bits |= 0x0004;
    if (in->vcount == 160) {
        in->st.frames++;
        finish_frame(in);
        in->frames_loaded++;
        in->vblank_cycle = in->cycles;
        ffcc::gba::native::apu_flush(in->apu, apu_host(in));   // the frame's sound output to the host
        dma_timed(in, 1);
        if (ds & 0x08)
            bits |= 0x0001;
    }
    if (bits) {
        set_io16(in, 0x202, io16(in, 0x202) | bits);
        in->raised |= bits;
    }
    if (in->vcount == 160 && in->frame_hook)
        in->frame_hook(in, in->frame_ctx);
    if (bits)
        check_irq(in);
    resume_if_ready(in);
}

void hblank(w2c_env* in)
{
    if (in->vcount < 160) {
        draw_line(in);
        dma_timed(in, 2);
    }
    if (io16(in, 0x004) & 0x10)
        raise_irq(in, 0x0002);
    resume_if_ready(in);
}

void advance(w2c_env* in, uint64_t n)
{
    uint64_t target = in->cycles + n;
    while (in->loaded) {
        uint32_t next = in->line_cycle < kHblankAt ? kHblankAt : kLineCycles;
        uint64_t ev = in->cycles + (next - in->line_cycle);
        const uint64_t gate = in->vblank_cycle + g_ml_offset;   // the main loop's start (gate_open)
        if (g_ml_offset && gate > in->cycles && gate < ev && gate <= target) {
            in->line_cycle += (uint32_t)(gate - in->cycles);
            in->cycles = gate;
            resume_if_ready(in);
            continue;
        }
        if (ev > target) {
            in->line_cycle += (uint32_t)(target - in->cycles);
            in->cycles = target;
            break;
        }
        in->cycles = ev;
        if (next == kHblankAt) {
            in->line_cycle = kHblankAt;
            hblank(in);
        } else {
            in->line_cycle = 0;
            new_line(in);
        }
    }
    if (!in->loaded)
        in->cycles = target;
}

// ---- joybus_entry (crt0.s) -----------------------------------------------------------------------
void boot_step(w2c_env* in)
{
    for (;;) {
        switch (in->boot_stage) {
        case 1:   // wait for JOYSTAT SEND clear, then present the game code
            if (in->io[0x158] & 8)
                return;
            mem_write(in, 0x04000154, 4, in->game_code);
            in->boot_stage = 2;
            break;
        case 2:   // wait for the GameCube's read (JOYCNT & 7 == 4), acknowledge
            if ((io16(in, 0x140) & 7) != 4)
                return;
            io_write16(in, 0x140, 4);
            in->boot_stage = 3;
            break;
        case 3: {   // wait for the GameCube's write (JOYCNT & 7 == 2), acknowledge, compare
            if ((io16(in, 0x140) & 7) != 2)
                return;
            io_write16(in, 0x140, 2);
            uint32_t got = mem_read(in, 0x04000150, 4, true);
            if (got != in->game_code) {
                in->boot_stage = 4;   // crt0.s: `bne 4b`, a loop forever
                return;
            }
            start_main(in);
            return;
        }
        default:
            return;
        }
    }
}

}  // namespace

// ---- the bus, for the generated code ------------------------------------------------------------
extern "C" uint32_t gba_bus_read(gba_bus* b, uint64_t addr, int size)
{
    w2c_env* in = static_cast<w2c_env*>(b->env);
    if (addr >> 32) {
        in->st.unmapped++;
        return 0;
    }
    return mem_read(in, (uint32_t)addr, size, true);
}

extern "C" void gba_bus_write(gba_bus* b, uint64_t addr, int size, uint32_t value)
{
    w2c_env* in = static_cast<w2c_env*>(b->env);
    if (addr >> 32) {
        in->st.unmapped++;
        return;
    }
    mem_write(in, (uint32_t)addr, size, value);
}

extern "C" void gba_bus_load_data(gba_bus* b, uint64_t addr, const uint8_t* src, uint32_t n)
{
    w2c_env* in = static_cast<w2c_env*>(b->env);
    for (uint32_t i = 0; i < n; i++) {
        bool io;
        uint8_t* p = ram_byte(in, (uint32_t)addr + i, &io);
        if (!p || (uint32_t)addr + i < GBA_HOST_BASE) {
            std::fprintf(stderr, "gba native: a data segment outside the host region at %#llx\n",
                         (unsigned long long)addr + i);
            std::abort();
        }
        *p = src[i];
    }
}

extern "C" gba_bus* gba_native_current_bus(void) { return t_instantiating; }

extern "C" void gba_bus_runaway(gba_bus* b, uint64_t addr)
{
    w2c_env* in = static_cast<w2c_env*>(b->env);
    std::fprintf(stderr, "gba native: %s ran %lld accesses without waiting (last at %#llx, cycle %llu, vcount %u, "
                 "%s): a busy-wait the zero-time main loop never ends\n", in->prog ? in->prog->name : "?",
                 (long long)kBudget, (unsigned long long)addr, (unsigned long long)in->cycles, in->vcount,
                 in->on_fiber ? "main loop" : "handler");
    in->st.traps++;
    in->st.last_trap = 100;
    b->budget = kBudget;
    unwind(in, kUnwindTrap);
}

extern "C" [[noreturn]] void gba_native_trap(int code)
{
    w2c_env* in = t_current;
    if (!in) {
        std::fprintf(stderr, "gba native: trap %d outside any instance\n", code);
        std::abort();
    }
    in->st.traps++;
    in->st.last_trap = code;
    unwind(in, kUnwindTrap);
}

// ---- the imports: BIOS calls and the port's hooks ---------------------------------------------------
namespace {
w2c_env* env_of(struct w2c_env* e) { return e; }

uint32_t rd(w2c_env* in, uint32_t a, int n) { return mem_read(in, a, n, true); }
void wr(w2c_env* in, uint32_t a, int n, uint32_t v) { mem_write(in, a, n, v); }

// The BIOS refuses sources in its own area (GBATEK "BIOS Functions": CpuSet/CpuFastSet/
// decompression with a source below 0x02000000 do nothing; mGBA bios.c logs "Cannot CpuSet from
// BIOS"). The host region stands for GBA RAM.
bool bios_source_ok(uint32_t src) { return src >= GBA_HOST_BASE || (src & 0x0E000000) != 0; }
}  // namespace

extern "C" void w2c_env_VBlankIntrWait(struct w2c_env* e)
{
    w2c_env* in = env_of(e);
    if (!in->on_fiber) {
        std::fprintf(stderr, "gba native: VBlankIntrWait outside the main loop\n");
        std::abort();
    }
    // the main-loop timing replay (comparison runs; native.h): the k-th iteration ends at the hardware
    // frame the emulated one ended at. An overrunning iteration is held at its start (below, on the
    // way out of the previous wait), so the VBlank handlers it overran run before its work, as they
    // run before its end on the GBA (the OAM buffer it commits last, Oam_Commit, then pairs with the
    // same VBlank's Oam_Transfer); the boot's init (k = 0) is held at its end.
    auto replay_wait = [in](uint32_t target) {
        if (in->frames_loaded >= target)
            return;
        in->ml_target = target;
        in->wait_line = -3;
        while (!wait_over(in))
            block(in);
        in->wait_line = -1;
    };
    const uint32_t k = in->iters++;
    if (k == 0 && !in->ml_replay.empty())
        replay_wait(in->ml_replay[0]);
    // a pass's last wait (set_pass_replay): the counter read where the native object lives (gba_to_native)
    if (in->mp_counter && mem_read(in, ffcc::gba::native::gba_to_native(in, in->mp_counter), 4, false) != 0) {
        if (in->mp_k < in->mp.size())
            replay_wait(in->mp[in->mp_k]);
        in->mp_k++;
    }
    if (in->wait_hook)
        in->wait_hook(in, in->wait_ctx);
    // IntrWait(1, 1): discard the old flag, IME on, halt until the handler sets INTR_CHECK bit 0
    uint16_t flags = (uint16_t)(in->iwram[kIntrCheck] | in->iwram[kIntrCheck + 1] << 8);
    flags &= (uint16_t)~1u;
    in->iwram[kIntrCheck] = (uint8_t)flags;
    in->iwram[kIntrCheck + 1] = (uint8_t)(flags >> 8);
    set_io16(in, 0x208, 1);
    in->wait_mask = 1;
    in->wait_line = -1;
    check_irq(in);   // an IRQ already pending runs now, as the halt ends at once on the GBA
    for (;;) {
        flags = (uint16_t)(in->iwram[kIntrCheck] | in->iwram[kIntrCheck + 1] << 8);
        if (flags & in->wait_mask) {
            flags &= (uint16_t)~in->wait_mask;
            in->iwram[kIntrCheck] = (uint8_t)flags;
            in->iwram[kIntrCheck + 1] = (uint8_t)(flags >> 8);
            if (k + 1 < in->ml_replay.size())
                replay_wait(in->ml_replay[k + 1]);
            return;
        }
        block(in);
    }
}

extern "C" void w2c_env_gba_pc_wait_vcount(struct w2c_env* e, uint32_t line, uint32_t equal)
{
    w2c_env* in = env_of(e);
    if (!in->on_fiber) {
        std::fprintf(stderr, "gba native: a VCOUNT wait outside the main loop\n");
        std::abort();
    }
    in->wait_line = (int)line;
    in->wait_equal = equal != 0;
    while (!wait_over(in))
        block(in);
    in->wait_line = -1;
}

extern "C" void w2c_env_CpuSet(struct w2c_env* e, uint32_t src, uint32_t dst, uint32_t ctl)
{
    w2c_env* in = env_of(e);
    if (!bios_source_ok(src))
        return;
    uint32_t n = ctl & 0x1FFFFF;
    bool fill = ctl & (1u << 24), word = ctl & (1u << 26);
    int w = word ? 4 : 2;
    // 32-bit: both addresses aligned; 16-bit: the store forced to a halfword, the load from an odd
    // source the ARM7's rotated halfword (measured against the BIOS on mGBA: bios_tests)
    if (word)
        src &= ~3u;
    dst &= ~(uint32_t)(w - 1);
    auto load = [&](uint32_t a) {
        if (word || !(a & 1))
            return rd(in, a, w);
        uint32_t h = rd(in, a & ~1u, 2);
        return h >> 8;   // ROR #8 of the halfword in 32 bits: its high byte lands in bits 24-31
    };
    uint32_t v = fill ? load(src) : 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!fill)
            v = load(src + i * (uint32_t)w);
        wr(in, dst + i * (uint32_t)w, w, v);
    }
}

extern "C" void w2c_env_CpuFastSet(struct w2c_env* e, uint32_t src, uint32_t dst, uint32_t ctl)
{
    w2c_env* in = env_of(e);
    if (!bios_source_ok(src))
        return;
    uint32_t n = ((ctl & 0x1FFFFF) + 7) & ~7u;   // whole blocks of 8 words
    bool fill = ctl & (1u << 24);
    src &= ~3u;
    dst &= ~3u;
    uint32_t v = fill ? rd(in, src, 4) : 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!fill)
            v = rd(in, src + i * 4, 4);
        wr(in, dst + i * 4, 4, v);
    }
}

namespace {
// LZ77 (BIOS SWI 0x11/0x12, GBATEK "Decompression Functions"): header 0x10 | size << 8, then
// flag bytes, MSB first: 0 = one literal byte, 1 = a back-reference (2 bytes, big-endian:
// length - 3 in the top 4 bits, distance - 1 in the low 12). The VRAM variant writes halfwords:
// an even byte waits for its odd partner, and a back-reference reads from the destination memory
// (so a byte still waiting reads as what memory held).
void lz77(w2c_env* in, uint32_t src, uint32_t dst, bool vram)
{
    if (!bios_source_ok(src))
        return;
    uint32_t hdr = rd(in, src, 4);
    int32_t remaining = (int32_t)(hdr >> 8);
    src += 4;
    uint32_t half = 0;
    auto put = [&](uint8_t b) {
        if (!vram) {
            wr(in, dst, 1, b);
        } else if (dst & 1) {
            half |= (uint32_t)b << 8;
            wr(in, dst ^ 1, 2, half);
        } else {
            half = b;
        }
        dst++;
    };
    while (remaining > 0) {
        uint8_t flags = (uint8_t)rd(in, src++, 1);
        for (int k = 0; k < 8 && remaining > 0; k++, flags <<= 1) {
            if (flags & 0x80) {
                uint32_t block = rd(in, src, 1) << 8 | rd(in, src + 1, 1);
                src += 2;
                uint32_t from = dst - (block & 0xFFF) - 1;
                int len = (int)(block >> 12) + 3;
                for (int i = 0; i < len; i++) {
                    uint8_t b;
                    if (vram) {
                        uint32_t h = rd(in, from & ~1u, 2);
                        b = (uint8_t)(h >> ((from & 1) * 8));
                    } else {
                        b = (uint8_t)rd(in, from, 1);
                    }
                    put(b);
                    from++;
                    remaining--;
                }
            } else {
                put((uint8_t)rd(in, src++, 1));
                remaining--;
            }
        }
    }
}
}  // namespace

extern "C" void w2c_env_LZ77UnCompWram(struct w2c_env* e, uint32_t src, uint32_t dst) { lz77(env_of(e), src, dst, false); }
extern "C" void w2c_env_LZ77UnCompVram(struct w2c_env* e, uint32_t src, uint32_t dst) { lz77(env_of(e), src, dst, true); }

extern "C" uint32_t w2c_env_gba_pc_agbmain_sp(struct w2c_env*) { return kAgbMainSp; }

// ---- the minigame's BIOS calls (A3(c); GBATEK "BIOS Arithmetic Functions", "BIOS Reset Functions")
extern "C" uint32_t w2c_env_Sqrt(struct w2c_env*, uint32_t v)
{
    uint32_t r = 0;   // floor(sqrt(v)), bit by bit
    for (uint32_t bit = 1u << 30; bit; bit >>= 2) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
    }
    return r & 0xFFFF;
}

namespace {
// ArcTan's polynomial (GBATEK "ArcTan"): fixed point 1.14, a signed 32-bit evaluation
int32_t arctan(int32_t t)
{
    int32_t a = -((t * t) >> 14);
    int32_t b = ((0xA9 * a) >> 14) + 0x390;
    b = ((b * a) >> 14) + 0x91C;
    b = ((b * a) >> 14) + 0xFB6;
    b = ((b * a) >> 14) + 0x16AA;
    b = ((b * a) >> 14) + 0x2081;
    b = ((b * a) >> 14) + 0x3651;
    b = ((b * a) >> 14) + 0xA2F9;
    return (t * b) >> 16;
}
}  // namespace

// ArcTan2(x, y) (SWI 0x0A): the angle 0-0xFFFF of (x, y), by octant (GBATEK "ArcTan2")
extern "C" uint32_t w2c_env_ArcTan2(struct w2c_env*, uint32_t ux, uint32_t uy)
{
    int32_t x = (int16_t)ux, y = (int16_t)uy;
    int32_t r;
    if (y == 0) r = x >= 0 ? 0 : 0x8000;
    else if (x == 0) r = y >= 0 ? 0x4000 : 0xC000;
    else if (y >= 0) {
        if (x >= 0 && x >= y) r = arctan((y << 14) / x);
        else if (x < 0 && -x >= y) r = arctan((y << 14) / x) + 0x8000;
        else r = 0x4000 - arctan((x << 14) / y);
    } else {
        if (x <= 0 && -x > -y) r = arctan((y << 14) / x) + 0x8000;
        else if (x > 0 && x >= -y) r = arctan((y << 14) / x) + 0x10000;
        else r = 0xC000 - arctan((x << 14) / y);
    }
    return (uint32_t)r & 0xFFFF;
}

// RegisterRamReset(flags) (SWI 0x01): bit 0 EWRAM, 1 IWRAM but its last 0x200 bytes, 2 palette,
// 3 VRAM, 4 OAM cleared; 5 the SIO registers, 6 the sound registers, 7 the other I/O registers
// reset (GBATEK "RegisterRamReset"; the register values the BIOS leaves are A3(c)'s unit test's)
extern "C" void w2c_env_RegisterRamReset(struct w2c_env* e, uint32_t flags)
{
    w2c_env* in = env_of(e);
    if (flags & 0x01) std::memset(in->ewram, 0, sizeof in->ewram);
    if (flags & 0x02) std::memset(in->iwram, 0, sizeof in->iwram - 0x200);
    if (flags & 0x04) std::memset(in->pltt, 0, sizeof in->pltt);
    if (flags & 0x08) std::memset(in->vram, 0, sizeof in->vram);
    if (flags & 0x10) std::memset(in->oam, 0, sizeof in->oam);
    if (flags & 0x20) {   // SIO: general purpose mode, the registers written 0 (JOY_TRANS's write sets
                          // JOYSTAT's SEND bit, as the BIOS's writes do on mGBA: bios_tests)
        for (uint32_t o = 0x120; o < 0x15C; o += 2) io_write16(in, o, 0);
        io_write16(in, 0x134, 0x8000);
    }
    if (flags & 0x40) {   // sound: the channel and control registers, then the wave RAM
        for (uint32_t o = 0x60; o < 0xA8; o += 2) set_io16(in, o, 0);
        set_io16(in, 0x88, 0x200);   // SOUNDBIAS
    }
    if (flags & 0x80) {   // the rest: display, DMA, timers, interrupts, wait states
        for (uint32_t o = 0x00; o < 0x60; o += 2) set_io16(in, o, 0);
        set_io16(in, 0x00, 0x80);    // DISPCNT: forced blank
        set_io16(in, 0x20, 0x100);   // BG2PA, BG2PD, BG3PA, BG3PD: identity
        set_io16(in, 0x26, 0x100);
        set_io16(in, 0x30, 0x100);
        set_io16(in, 0x36, 0x100);
        in->ppu_written |= ffcc::gba::ppu::kAffineAll;   // the reference points written (0)
        for (uint32_t o = 0xB0; o < 0x110; o += 2) set_io16(in, o, 0);
        std::memset(in->dma, 0, sizeof in->dma);
        for (uint32_t o = 0x200; o < 0x20A; o += 2) set_io16(in, o, 0);
    }
}

// SoundBias (SWI 0x19; libagbsyscall's SoundBiasReset r0 = 0, SoundBiasSet r0 = 1: the minigame's
// calls around its Stop): GBATEK "SoundBias": the BIOS moves SOUNDBIAS's level (bits 0-9) one step at
// a time, with a delay between steps, to 0x000 (r0 = 0) or 0x200; the other bits stay. Measured
// against the user's BIOS on mGBA (tools/p4/bios_tests.py): the set only ramps up, a level
// above 0x200 is left as it is (0x3FE stays 0x3FE). Natively in zero time: the final value (the main
// loop runs in zero time)
namespace {
void sound_bias(w2c_env* in, bool set)
{
    const uint16_t v = io16(in, 0x088);
    const uint16_t level = v & 0x3FE;
    if (set && level >= 0x200)
        return;
    io_write16(in, 0x088, (uint16_t)((v & ~0x3FFu) | (set ? 0x200u : 0u)));
}
}  // namespace
extern "C" void w2c_env_SoundBiasReset(struct w2c_env* e) { sound_bias(env_of(e), false); }
extern "C" void w2c_env_SoundBiasSet(struct w2c_env* e) { sound_bias(env_of(e), true); }

// Stop (SWI 0x03; the minigame's `swi 3`): sound and video off until a keypad, serial or game pak
// IRQ; natively the main loop blocks until one of those is requested (IE) and raised
extern "C" void w2c_env_gba_pc_Stop(struct w2c_env* e)
{
    w2c_env* in = env_of(e);
    if (!in->on_fiber) {
        std::fprintf(stderr, "gba native: Stop outside the main loop\n");
        std::abort();
    }
    if (in->swi_hook)
        in->swi_hook(in, 0x03, in->swi_ctx);
    in->wait_line = -2;
    in->raised = 0;
    while (!(in->raised & io16(in, 0x200) & 0x3080))
        block(in);
    in->wait_line = -1;
}

// a busy-wait on what an interrupt handler changes (gba_pc.h gba_pc_wait_irq; the minigame's wait for
// the GameCube's next pad packet): the main loop blocks until an interrupt IE enables is raised; on
// the GBA it spins meanwhile, natively it would spin forever (the runaway guard)
extern "C" void w2c_env_gba_pc_wait_irq(struct w2c_env* e)
{
    w2c_env* in = env_of(e);
    if (!in->on_fiber) {
        std::fprintf(stderr, "gba native: wait_irq outside the main loop\n");
        std::abort();
    }
    in->wait_line = -5;
    in->raised = 0;
    while (!wait_over(in))
        block(in);
    in->wait_line = -1;
}

// The client's main-loop connection check (main.c AgbMain, TARGET_PC: gba_pc.h gba_pc_link_connected):
// in a comparison run with the emulated run's checks (set_conn_replay), the check of
// iteration i returns the byte the emulated client read there, as the key replay returns its keys.
// On mGBA the check runs some thousand cycles after VBlank, natively at once: a JoyBus reset landing
// between them (a stall row's link re-boot, mp2_shop row 1,784) was a disconnect on one side only, and
// the notice it sets (gMsgScreenId) stayed apart for good. Otherwise (play) the client's own byte.
extern "C" uint32_t w2c_env_gba_pc_link_connected(struct w2c_env* e, uint32_t connected)
{
    w2c_env* in = env_of(e);
    while (in->cr_pos < in->cr.size() && in->cr[in->cr_pos].first < in->iters)
        in->cr_pos++;
    if (in->cr_pos < in->cr.size() && in->cr[in->cr_pos].first == in->iters)
        return in->cr[in->cr_pos++].second;
    return connected;
}

// link.c's connection-race fix (game/gba/patches/src/cli/main/link.c.patch): on
// when the image the game sent carries the port's fix bytes (as the emulated client runs them)
extern "C" uint32_t w2c_env_gba_pc_race_fix(struct w2c_env* e) { return env_of(e)->race_fix ? 1u : 0u; }

extern "C" void w2c_env_gba_pc_HardReset(struct w2c_env* e)
{
    w2c_env* in = env_of(e);
    if (in->swi_hook)
        in->swi_hook(in, 0x26, in->swi_ctx);
    // the planted control of link_tests.py --minigame (as core.cpp's for the emulated cores):
    // FFCC_GBA_PLANT_NO_HARDRESET=1 makes SWI 0x26 return (HLE's stub), so the client keeps running
    static const bool planted = [] {
        const char* p = std::getenv("FFCC_GBA_PLANT_NO_HARDRESET");
        return p && *p && std::strcmp(p, "0") != 0;
    }();
    if (planted)
        return;
    unwind(in, kUnwindHardReset);
}
extern "C" void w2c_env_gba_pc_halt_forever(struct w2c_env* e) { unwind(env_of(e), kUnwindHalt); }

// Sound: the BIOS's MP2K half (mp2k.cpp) on the instance's bus; its calls into the program
// (MPlayMainHead, CgbSound) through the module's function table
namespace {
namespace mp2k = ffcc::gba::mp2k;
static_assert(int(mp2k::Fn::Clear64) == 25 && int(mp2k::Fn::Vol) == 9, "gba_pc.h's GBA_PC_FN_* follow mp2k::Fn");

uint32_t program_call(void* ctx, uint32_t fn, int argc, uint32_t a0, uint32_t a1, uint32_t a2)
{
    w2c_env* in = static_cast<w2c_env*>(ctx);
    if (!in->module)
        return 0;
    in->prog->call(in->module, fn, argc, a0, a1, a2);
    return 0;
}

mp2k::Env sound_env(w2c_env* in) { return mp2k::Env{&in->bus, program_call, in}; }
}  // namespace

extern "C" void w2c_env_gba_pc_SoundDriverMain(struct w2c_env* e)
{
    mp2k::Env s = sound_env(e);
    mp2k::sound_main(s);
}
extern "C" void w2c_env_gba_pc_bios_ply(struct w2c_env* e, uint32_t fn, uint32_t a0, uint32_t a1)
{
    mp2k::Env s = sound_env(e);
    if (fn < uint32_t(mp2k::Fn::Count))
        mp2k::run(s, mp2k::Fn(fn), a0, a1);
}
extern "C" uint32_t w2c_env_gba_pc_MidiKey2Freq(struct w2c_env* e, uint32_t wav, uint32_t key, uint32_t fine)
{
    mp2k::Env s = sound_env(e);
    return mp2k::midi_key_to_freq(s, wav, key, fine);
}
extern "C" uint32_t w2c_env_MidiKey2Freq(struct w2c_env* e, uint32_t wav, uint32_t key, uint32_t fine)
{
    return w2c_env_gba_pc_MidiKey2Freq(e, wav, key, fine);
}
extern "C" void w2c_env_gba_pc_MusicPlayerContinue(struct w2c_env* e, uint32_t mp)
{
    mp2k::Env s = sound_env(e);
    mp2k::music_player_continue(s, mp);
}
extern "C" void w2c_env_MusicPlayerContinue(struct w2c_env* e, uint32_t mp) { w2c_env_gba_pc_MusicPlayerContinue(e, mp); }
extern "C" void w2c_env_gba_pc_MusicPlayerFadeOut(struct w2c_env* e, uint32_t mp, uint32_t speed)
{
    mp2k::Env s = sound_env(e);
    mp2k::music_player_fade_out(s, mp, speed & 0xFFFF);
}
extern "C" void w2c_env_MusicPlayerFadeOut(struct w2c_env* e, uint32_t mp, uint32_t speed)
{
    w2c_env_gba_pc_MusicPlayerFadeOut(e, mp, speed);
}

// ---- snapshot baselines: what the delta sections are relative to ------------------------------
namespace {
std::vector<uint8_t> g_host_base[kNumPrograms];    // the host region as the program's module instantiates it
std::vector<uint8_t> g_ewram_base[kNumPrograms];   // EWRAM as the program's first load (anywhere) left it

const std::vector<uint8_t>& host_baseline(int idx) { return g_host_base[idx]; }

// at every load, after the module is in place: the program's baselines once, and the instance's
// baseline program (it stays after an unload: the memory it left is relative to it)
void note_baselines(w2c_env* in, int idx, const uint8_t* image, size_t size)
{
    if (g_host_base[idx].empty())
        g_host_base[idx].assign(in->host.begin(), in->host.end());
    if (g_ewram_base[idx].empty()) {
        g_ewram_base[idx].assign(sizeof in->ewram, 0);
        std::memcpy(g_ewram_base[idx].data(), image, size < sizeof in->ewram ? size : sizeof in->ewram);
    }
    in->base_prog = idx;
}
}  // namespace

// ---- the public interface ---------------------------------------------------------------------------
namespace ffcc::gba::native {

static uint64_t image_digest(const uint8_t* p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) {
        if (i < 4 || (i >= 0xA0 && i < 0x100) || (i >= 0x2504 && i < 0x251C))   // the entry word the BIOS
            // rewrites to `b 0xE0`; the header; the race fix
            continue;
        h = (h ^ p[i]) * 0x100000001B3ull;
    }
    return h;
}

// the program and its image an image is (the client: its one image; the minigame: one of its 18)
static bool match(const uint8_t* image, size_t size, const ProgramDef** def, const gba_variant** var)
{
    for (const ProgramDef& d : kPrograms) {
        size_t n = 0;
        const gba_variant* v = d.variants(&n);
        for (size_t i = 0; i < n; i++)
            if (size >= v[i].size && image_digest(image, v[i].size) == v[i].digest) {
                *def = &d;
                *var = &v[i];
                return true;
            }
        if (!n && size >= d.image_size() && image_digest(image, (size_t)d.image_size()) == d.digest()) {
            *def = &d;
            *var = nullptr;
            return true;
        }
    }
    return false;
}

Program identify(const uint8_t* image, size_t size)
{
    const ProgramDef* d = nullptr;
    const gba_variant* v = nullptr;
    return match(image, size, &d, &v) ? d->id : Program::None;
}

size_t matched_size(const uint8_t* image, size_t size)
{
    const ProgramDef* d = nullptr;
    const gba_variant* v = nullptr;
    if (!match(image, size, &d, &v))
        return 0;
    return v ? v->size : (size_t)d->image_size();
}

const char* image_name(const uint8_t* image, size_t size)
{
    const ProgramDef* d = nullptr;
    const gba_variant* v = nullptr;
    if (!match(image, size, &d, &v))
        return "none";
    return v ? v->name : d->name;
}

const char* program_name(Program p)
{
    for (const ProgramDef& d : kPrograms)
        if (d.id == p)
            return d.name;
    return "none";
}

Instance* create()
{
    wasm_rt_init();
    // the planted control (tools/port/m4a_tests.py): FFCC_GBA_PLANT_M4A=track_cmd, VOL off by one
    char plant[64] = {};
    if (GetEnvironmentVariableA("FFCC_GBA_PLANT_M4A", plant, sizeof plant) && std::strstr(plant, "track_cmd"))
        ffcc::gba::mp2k::plant_track_cmd(true);
    w2c_env* in = new w2c_env();
    in->host.assign(kHostSize, 0);
    in->bus.host = in->host.data();
    in->bus.host_size = kHostSize;
    in->bus.ewram = in->ewram;
    in->bus.iwram = in->iwram;
    in->bus.env = in;
    in->bus.budget = kBudget;
    in->base_prog = -1;
    in->ppu = std::make_unique<ffcc::gba::ppu::Renderer>();
    in->done = std::make_shared<std::vector<uint32_t>>(kFramePx, 0u);
    in->done_hash = frame_hash(in->done->data());
    in->live_set = false;
    in->save_seq = 0;
    return in;
}

void destroy(Instance* in)
{
    if (!in)
        return;
    drop_program(in);
    if (in->fiber)
        DeleteFiber(in->fiber);
    for (int i = 0; i < kNumPrograms; i++)
        if (in->modules[i]) {
            kPrograms[i].free(in->modules[i]);
            std::free(in->modules[i]);
        }
    delete in;
}

bool load(Instance* in, const uint8_t* image, size_t size, uint32_t entry, int64_t tick, bool joy_mode)
{
    const ProgramDef* def = nullptr;
    const gba_variant* var = nullptr;
    if (!match(image, size, &def, &var))
        return false;
    drop_program(in);
    std::memset(in->ewram, 0, sizeof in->ewram);
    std::memset(in->iwram, 0, sizeof in->iwram);
    std::memset(in->io, 0, sizeof in->io);
    std::memset(in->pltt, 0, sizeof in->pltt);
    std::memset(in->vram, 0, sizeof in->vram);
    std::memset(in->oam, 0, sizeof in->oam);
    std::fill(in->host.begin(), in->host.end(), 0);
    std::memset(in->dma, 0, sizeof in->dma);
    std::memset(in->tm_reload, 0, sizeof in->tm_reload);
    std::memset(in->tm_start, 0, sizeof in->tm_start);
    std::memcpy(in->ewram, image, size < sizeof in->ewram ? size : sizeof in->ewram);
    in->ppu->reset();   // a program load is a GBA reset for the picture too (mGBA: the frame white)
    in->ppu_written = 0;
    // the I/O registers' reset values (GBATEK "I/O Map"; as mGBA's src/gba/io.c GBAIOInit sets them,
    // the emulated cores' state when a program starts): forced blank, the BG2/BG3 affine identity,
    // SOUNDBIAS's level; POSTFLG set as the BIOS leaves it after its boot (absent a full BIOS)
    set_io16(in, 0x000, 0x0080);
    set_io16(in, 0x020, 0x0100);
    set_io16(in, 0x026, 0x0100);
    set_io16(in, 0x030, 0x0100);
    set_io16(in, 0x036, 0x0100);
    set_io16(in, 0x088, 0x0200);
    if (!g_full_bios_phase)
        in->io[0x300] = 1;
    in->prog = def;
    in->bare_irq = nullptr;
    in->bare_main = nullptr;
    int idx = (int)(def - kPrograms);
    if (!in->modules[idx]) {   // the program's first load here: instantiate (its data into the host region)
        in->modules[idx] = std::calloc(1, def->size());
        t_instantiating = &in->bus;
        def->instantiate(in->modules[idx], in);
        t_instantiating = nullptr;
    } else {                    // a reload: the module as instantiated (data segments, nothing else written)
        const std::vector<uint8_t>& h = host_baseline(idx);
        std::memcpy(in->host.data(), h.data(), h.size());
    }
    in->module = in->modules[idx];
    if (var) {   // this image's data over the module's (tools/p4/mgr_variants.py), from the image in EWRAM
        for (unsigned int i = 0; i < var->ncopies; i++) {
            const uint32_t na = var->copies[i][0], ga = var->copies[i][1], n = var->copies[i][2];
            if (na - GBA_HOST_BASE + n <= in->host.size() && ga - 0x02000000u + n <= sizeof in->ewram)
                std::memcpy(in->host.data() + (na - GBA_HOST_BASE), in->ewram + (ga - 0x02000000u), n);
        }
        if (const uint32_t pa = def->players_addr ? def->players_addr() : 0; pa && pa - GBA_HOST_BASE + 2 <= in->host.size()) {
            in->host[pa - GBA_HOST_BASE] = (uint8_t)var->players;
            in->host[pa - GBA_HOST_BASE + 1] = (uint8_t)(var->players >> 8);
        }
    }
    in->variant = var;
    note_baselines(in, idx, image, size);
    def->set_sp(in->module, kStackTop);
    in->synced_tick = tick;
    in->rem = 0;
    in->cycles = 0;
    in->sync_cycle = 0;
    // the reset phase (set_full_bios_phase): mGBA's skip-BIOS start, VCOUNT 0x7E with its HBlank 120
    // cycles away, unless a full BIOS is mapped (line 0)
    in->line_cycle = g_full_bios_phase ? 0 : kHblankAt - 120;
    in->vcount = g_full_bios_phase ? 0 : 0x7E;
    if (in->phase_set) {   // where the emulated core's BIOS handed over (set_load_phase)
        in->phase_set = false;
        in->vcount = in->phase_vcount % kLines;
        in->line_cycle = in->phase_line_cycle % kLineCycles;
    }
    in->frames_loaded = 0;
    in->iters = 0;
    in->vblank_cycle = 0;
    in->cost_until = 0;
    in->st.init_held = 0;
    in->mp = std::move(in->mp_next);   // set_pass_replay's, or none
    in->mp_next.clear();
    in->mp_counter = in->mp.empty() ? 0 : in->mp_counter_next;
    in->mp_counter_next = 0;
    in->mp_k = 0;
    in->kr = std::move(in->kr_next);   // set_key_replay's, or none
    in->kr_next.clear();
    in->kr_frame = in->kr_frame_next && !in->kr.empty();
    in->kr_groups.clear();
    if (in->kr_frame) {
        for (const auto& e : in->kr)
            if (in->kr_groups.empty() || in->kr_groups.back() != e.frame)
                in->kr_groups.push_back(e.frame);
        std::sort(in->kr_groups.begin(), in->kr_groups.end());
        in->kr_groups.erase(std::unique(in->kr_groups.begin(), in->kr_groups.end()), in->kr_groups.end());
    }
    in->kr_frame_next = false;
    in->kr_last = 0x3FF;   // no key held
    in->kr_pos = 0;
    in->cr = std::move(in->cr_next);   // set_conn_replay's, or none
    in->cr_next.clear();
    in->cr_pos = 0;
    const unsigned char* race = def->race_bytes ? def->race_bytes() : nullptr;   // none: the minigame
    in->race_fix = size >= kRaceFixAt + kRaceFixLen && race && std::memcmp(image + kRaceFixAt, race, kRaceFixLen) != 0;
    in->loaded = true;
    in->unwind = kUnwindNone;
    in->wait_line = -1;
    in->st.loads++;
    in->replays_by_load[in->st.loads] = {in->ml_replay, in->mp, in->mp_counter, in->kr, in->kr_frame, in->kr_groups, in->cr};
    in->st.entry = entry;
    in->game_code = (uint32_t)(in->ewram[0xAC] | in->ewram[0xAD] << 8 | in->ewram[0xAE] << 16 |
                               (uint32_t)in->ewram[0xAF] << 24);
    // sound: the APU at rest, SOUNDBIAS as the BIOS leaves it (level 0x200, 32,768 Hz: GBATEK
    // "SOUNDBIAS"; the BIOS's start-up and mGBA's reset both set it)
    ffcc::gba::native::apu_reset(in->apu, 0);
    set_io16(in, 0x88, 0x200);
    set_io16(in, 0x134, joy_mode ? 0xC000 : 0x8000);
    if (in->load_io.size() == 0x400) {   // set_load_io: the registers the BIOS left, before the program runs
        // settings only, as stored (their flag bits the runtime derives on read): display and sound
        // (DISPSTAT's flags, VCOUNT and the FIFOs excepted), the SIO block, POSTFLG; not DMA, timers,
        // keys or IE/IF/IME, whose state lives here (the BIOS hands over with IME off, nothing pending)
        for (uint32_t o = 0; o < 0x0A0; ++o)
            if (o != 0x006 && o != 0x007) in->io[o] = in->load_io[o];
        std::memcpy(in->io + 0x120, in->load_io.data() + 0x120, 0x40);
        in->io[0x300] = in->load_io[0x300];
    }
    in->load_io.clear();
    in->apu.master_on = (in->io[0x84] & 0x80) ? 1 : 0;   // sound on as the BIOS left it: no sequencer restart
    // where the program starts: entry 0x020000E0 (joybus_entry) or 0x020000C0 (start_vector), or
    // 0x02000000, which runs the image's word 0: an ARM `b` (the disc's EA00002E to 0xC0, or the
    // EA000036 to 0xE0 that the real BIOS writes before it hands over, port/sdk/gba.cpp
    // kBiosJoyBranch). Measured: taking 0x02000000 as "AgbMain at once" skipped joybus_entry's
    // echo of the game code, so play-mode native clients linked a row before the emulated ones.
    uint32_t start = entry & 0xFF;
    if (start == 0) {
        const uint32_t w = (uint32_t)in->ewram[0] | in->ewram[1] << 8 | (uint32_t)in->ewram[2] << 16 |
                           (uint32_t)in->ewram[3] << 24;
        if ((w & 0xFF000000u) == 0xEA000000u)
            start = (8u + ((w & 0x00FFFFFFu) << 2)) & 0xFF;
    }
    if (start == 0xE0 && def->joybus_entry) {
        // joybus_entry: RCNT 0xC000 (JOY bus), JOYCNT 0, then the waits
        io_write16(in, 0x134, 0xC000);
        io_write16(in, 0x140, 0);
        in->boot_stage = 1;
        boot_step(in);
    } else {
        start_main(in);
    }
    return true;
}

void unload(Instance* in) { drop_program(in); }
bool has_program(const Instance* in) { return in && in->loaded; }
Program program(const Instance* in) { return in && in->loaded && in->prog ? in->prog->id : Program::None; }
bool link_enabled(const Instance* in) { return in && in->loaded && (io16(in, 0x134) & 0xC000) == 0xC000; }

void sync(Instance* in, int64_t tick)
{
    if (!in || !in->loaded || tick <= in->synced_tick)
        return;
    int64_t num = (tick - in->synced_tick) * kGbaHz + in->rem;
    uint64_t n = (uint64_t)(num / kTbHz);
    in->rem = num % kTbHz;
    in->synced_tick = tick;
    in->sync_cycle = in->cycles + n;
    advance(in, n);
}

int joy(Instance* in, int cmd, uint8_t data[5], int64_t tick)
{
    sync(in, tick);
    if (!link_enabled(in))
        return 0;
    // the GBA side of the JOY bus (GBATEK "GBA Communication Ports: JOY BUS"; mGBA sio.c
    // GBASIOJOYSendCommand read to learn the flag order): the response is taken before the IRQ
    int n = 0;
    switch (cmd) {
    case 0xFF:   // reset
        in->io[0x140] |= 1;
        [[fallthrough]];
    case 0x00:   // poll
        data[0] = 0x00;
        data[1] = 0x04;
        data[2] = in->io[0x158];
        n = 3;
        break;
    case 0x15:   // the GameCube writes: JOY_RECV, JOYCNT bit 1, JOYSTAT RECV
        in->io[0x140] |= 2;
        in->io[0x158] |= 2;
        in->io[0x150] = data[0], in->io[0x151] = data[1], in->io[0x152] = data[2], in->io[0x153] = data[3];
        data[0] = in->io[0x158];
        n = 1;
        break;
    case 0x14:   // the GameCube reads: JOY_TRANS, JOYCNT bit 2, JOYSTAT SEND cleared
        data[0] = in->io[0x154], data[1] = in->io[0x155], data[2] = in->io[0x156], data[3] = in->io[0x157];
        data[4] = in->io[0x158];
        in->io[0x140] |= 4;
        in->io[0x158] &= (uint8_t)~8;
        n = 5;
        break;
    default:
        return 0;
    }
    // reset, receive and transmit raise the serial IRQ (JOYCNT bit 6); a poll does not (GBATEK "JOY
    // BUS": the status command leaves JOYCNT's flags; mGBA's GBASIOJOYSendCommand raises none for
    // JOY_POLL). Found: the minigame counts its serial IRQs (gJoyIntrCount) and its link
    // watchdog counts idle ones, twice the emulated count natively
    if ((in->io[0x140] & 0x40) && cmd != 0x00)
        raise_irq(in, 0x0080);
    if (in->loaded && in->boot_stage)
        boot_step(in);
    if (in->loaded)
        resume_if_ready(in);
    return n;
}

void set_keys(Instance* in, uint16_t keys)
{
    if (!in)
        return;
    in->keys = keys & 0x3FF;
    if (in->loaded)
        keypad_check(in);
}

void sound_debug(Instance* in, uint32_t out[4])
{
    out[0] = in->dma[1].src;
    out[1] = in->apu.fifo_n[0];
    out[2] = in->apu.cur_left[0];
    out[3] = uint32_t(in->apu.cycle);
}

bool call_song(Instance* in, uint32_t n)
{
    if (!in || !in->loaded || !in->module || in->on_fiber || in->in_irq)
        return false;
    // as an interrupt handler runs (dispatch): on the host stack, an unwind lands here
    jmp_buf jb;
    jmp_buf* saved = in->jb_host;
    w2c_env* prev = t_current;
    t_current = in;
    in->in_irq = true;
    if (setjmp(jb) == 0) {
        in->jb_host = &jb;
        in->bus.budget = kBudget;
        in->prog->song(in->module, n);
    }
    in->jb_host = saved;
    t_current = prev;
    in->in_irq = false;
    if (in->unwind)
        finish_unwind(in);
    return in->loaded;
}

uint8_t peek8(Instance* in, uint32_t addr) { return (uint8_t)mem_read(in, addr, 1, false); }
uint32_t peek32(Instance* in, uint32_t addr) { return mem_read(in, addr, 4, false); }

uint32_t gba_to_native(const Instance* in, uint32_t addr)
{
    if (!in || !in->prog)
        return addr;
    size_t n = 0;
    const unsigned int* m = in->prog->symmap(&n);
    if (in->variant && in->variant->symmap) {   // a minigame image: its own addresses
        m = &in->variant->symmap[0][0];
        n = in->variant->nsym;
    }
    size_t lo = 0, hi = n;   // the last entry whose GBA address <= addr
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (m[3 * mid] <= addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0)
        return addr;
    const unsigned int* e = &m[3 * (lo - 1)];
    return addr - e[0] < e[1] ? e[2] + (addr - e[0]) : addr;
}

uint8_t* mem(Instance* in, Mem m, size_t* size)
{
    switch (m) {
    case Mem::Ewram: *size = sizeof in->ewram; return in->ewram;
    case Mem::Iwram: *size = sizeof in->iwram; return in->iwram;
    case Mem::Io: *size = sizeof in->io; return in->io;
    case Mem::Pltt: *size = sizeof in->pltt; return in->pltt;
    case Mem::Vram: *size = sizeof in->vram; return in->vram;
    case Mem::Oam: *size = sizeof in->oam; return in->oam;
    case Mem::Host: *size = in->host.size(); return in->host.data();
    }
    *size = 0;
    return nullptr;
}

uint64_t state_hash(Instance* in)
{
    uint64_t h = 0xCBF29CE484222325ull;
    auto mix = [&](const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; i++)
            h = (h ^ b[i]) * 0x100000001B3ull;
    };
    mix(in->ewram, sizeof in->ewram);
    mix(in->iwram, sizeof in->iwram);
    mix(in->io, sizeof in->io);
    mix(in->pltt, sizeof in->pltt);
    mix(in->vram, sizeof in->vram);
    mix(in->oam, sizeof in->oam);
    mix(in->host.data(), in->host.size());
    mix(&in->cycles, sizeof in->cycles);
    mix(&in->vcount, sizeof in->vcount);
    mix(&in->line_cycle, sizeof in->line_cycle);
    mix(in->dma, sizeof in->dma);
    mix(&in->boot_stage, sizeof in->boot_stage);
    uint32_t sp = in->module ? in->prog->get_sp(in->module) : 0;
    mix(&sp, sizeof sp);
    return h;
}

const uint32_t* frame(const Instance* in) { return in->ppu->frame(); }
const uint32_t* finished_frame(const Instance* in, uint64_t* f)
{
    if (f) *f = in->done_frame;
    return in->done->data();
}
void set_hidden(Instance* in, bool hidden) { in->hidden = hidden; }
uint32_t frame_crc(const Instance* in)   // made when asked for (a trace's gba_diag): each frame's was 5 % of a slow PC's CPU
{
    return in->done_frame ? ffcc::trace::Crc32{}.bytes(in->done->data(), kFramePx * 4).value : 0;
}

Stats stats(const Instance* in)
{
    Stats s = in->st;
    s.cycles = in->cycles;
    s.synced_tick = in->synced_tick;
    s.boot_stage = in->boot_stage;
    s.fiber_state = in->fstate;
    return s;
}

void set_frame_hook(Instance* in, FrameHook hook, void* ctx)
{
    in->frame_hook = hook;
    in->frame_ctx = ctx;
}

void set_audio_hook(Instance* in, void (*hook)(Instance*, void*, const int16_t*, size_t, uint32_t), void* ctx)
{
    in->audio_hook = hook;
    in->audio_ctx = ctx;
}

void set_wait_hook(Instance* in, FrameHook hook, void* ctx)
{
    in->wait_hook = hook;
    in->wait_ctx = ctx;
}

uint16_t peek16(Instance* in, uint32_t addr) { return (uint16_t)mem_read(in, addr, 2, false); }

const unsigned int* symtab(Program p, size_t* n)
{
    for (const ProgramDef& d : kPrograms)
        if (d.id == p)
            return d.symtab(n);
    *n = 0;
    return nullptr;
}

bool race_fix(const Instance* in) { return in && in->loaded && in->race_fix; }

void set_mainloop_replay(Instance* in, const uint32_t* ends, size_t n)
{
    if (in)
        in->ml_replay.assign(ends, ends + n);
}
void set_full_bios_phase(bool full_bios) { g_full_bios_phase = full_bios; }
void set_mainloop_offset(uint32_t cycles) { g_ml_offset = cycles; }
void set_store_watch(uint32_t lo, uint32_t hi, StoreWatch fn)
{
    g_nwatch_lo = lo;
    g_nwatch_hi = hi;
    g_nwatch = fn;
}
uint32_t mainloop_offset() { return g_ml_offset; }

void set_key_read_hook(Instance* in, KeyReadHook hook, void* ctx)
{
    in->key_hook = hook;
    in->key_ctx = ctx;
}

void set_key_replay(Instance* in, const uint32_t* iters, const uint16_t* values, const uint32_t* offsets, size_t n,
                    const uint32_t* frames)
{
    in->kr_frame_next = frames != nullptr;
    in->kr_next.clear();
    for (size_t i = 0; i < n; i++)
        in->kr_next.push_back({iters[i], values[i], offsets ? offsets[i] : 0u, frames ? frames[i] : 0u});
}

void set_conn_replay(Instance* in, const uint32_t* iters, const uint8_t* values, size_t n)
{
    in->cr_next.clear();
    for (size_t i = 0; i < n; i++)
        in->cr_next.push_back({iters[i], values[i]});
}

void set_pass_replay(Instance* in, uint32_t counter, const uint32_t* ends, size_t n)
{
    in->mp_counter_next = counter;
    in->mp_next.assign(ends, ends + n);
}

void set_load_io(Instance* in, const uint8_t* io)
{
    in->load_io.assign(io, io + 0x400);
}

void set_load_phase(Instance* in, uint32_t vcount, uint32_t line_cycle)
{
    in->phase_set = true;
    in->phase_vcount = vcount;
    in->phase_line_cycle = line_cycle;
}

void set_swi_hook(Instance* in, SwiHook hook, void* ctx)
{
    in->swi_hook = hook;
    in->swi_ctx = ctx;
}

size_t image_size(Program p)
{
    for (const ProgramDef& d : kPrograms)
        if (d.id == p)
            return (size_t)d.image_size();
    return 0;
}

void plant_host_clock(bool on) { g_plant_host_clock = on; }
void plant_send_once(bool on) { g_plant_send_once = on; }

void load_bare(Instance* in, int64_t tick, IrqObserver observer, void* ctx)
{
    drop_program(in);
    std::memset(in->io, 0, sizeof in->io);
    std::memset(in->dma, 0, sizeof in->dma);
    in->ppu->reset();
    in->ppu_written = 0;
    in->prog = nullptr;
    in->bare_irq = observer;
    in->bare_ctx = ctx;
    in->synced_tick = tick;
    in->rem = 0;
    in->cycles = 0;
    in->sync_cycle = 0;
    in->line_cycle = 0;
    in->vcount = 0;
    in->wait_line = -1;
    in->unwind = kUnwindNone;
    in->bare_main = nullptr;
    ffcc::gba::native::apu_reset(in->apu, 0);   // the sound hardware at rest (the FIFO cases: bios_test.cpp)
    in->loaded = true;
    set_io16(in, 0x134, 0x8000);
}

::gba_bus* bus(Instance* in) { return &in->bus; }

// a test's main loop on a bare instance's fiber (as a program's AgbMain runs), until it blocks or returns
bool run_main_bare(Instance* in, void (*fn)(Instance* in, void* ctx), void* ctx)
{
    if (!in || !in->loaded || in->prog || !in->bare_irq || in->on_fiber || in->fstate == kFiberWaiting)
        return false;
    in->bare_main = fn;
    in->bare_main_ctx = ctx;
    start_main(in);
    return true;
}

// the FIFO's state (bios_test.cpp's timer0_fifo cases): its DMA channel's (1 + fifo) next
// source, the words in it, the bytes left of the word playing, that word (shifted as it plays)
void fifo_state(Instance* in, int fifo, uint32_t out[4])
{
    const int f = fifo & 1;
    out[0] = in->dma[1 + f].src;
    out[1] = in->apu.fifo_n[f];
    out[2] = in->apu.cur_left[f];
    out[3] = in->apu.cur_word[f];
}

// planted: instance `from` writing (and reading) its EWRAM through `into`'s buffer, the class of a
// state shared between instances (the side-by-side check must catch it)
void plant_cross_write(Instance* from, Instance* into) { from->bus.ewram = into->ewram; }

// ---- snapshots: the section table ---------------------------------------------------------------
void SnapWriter::put(const void* p, size_t n)
{
    const uint8_t* b = static_cast<const uint8_t*>(p);
    out->insert(out->end(), b, b + n);
}

bool SnapReader::get(void* d, size_t n)
{
    if (n > left)
        return false;
    std::memcpy(d, p, n);
    p += n;
    left -= n;
    return true;
}

namespace {

constexpr uint32_t kSnapMagic = 0x314E4247;   // "GBN1"
constexpr size_t kBlock = 64;
int g_skip_section = -1;
bool g_drop_stack = false;

uint64_t fnv(const uint8_t* b, size_t n, uint64_t h)
{
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}

template <class T> void put(SnapWriter& w, const T& v) { w.put(&v, sizeof v); }
template <class T> bool get(SnapReader& r, T& v) { return r.get(&v, sizeof v); }

// the incremental save. When the instance has a base (the blob its memory equalled
// when the write watch was last reset, the same baselines), a section made only of memory deltas
// (ewram, iwram, video, host) takes every 64-byte block whose pages were not written since from the
// base's delta (its bit and its bytes), and compares only the blocks of written pages with the
// baseline. The blob is byte-identical to a full save's (FFCC_GBA_SNAPSHOT_INC_CHECK=1: every
// incremental save is checked against a full one).
struct IncCtx {
    bool on = false;                     // this save is incremental
    SnapReader prev{nullptr, 0};         // the base's bytes of the section being written
    bool prev_ok = false;                // prev is aligned with this section's deltas
    uintptr_t lo[2] = {}, hi[2] = {};    // the watched allocations: the instance, its host region
    std::vector<uintptr_t> dirty;        // the pages written since the base (sorted)
    uint64_t blocks_taken = 0, blocks_compared = 0;
};
thread_local IncCtx g_inc;
// the save runs the clients' saves at once, one client a thread (port/p6/state.cpp g_pool), so
// what every save shares is atomic; the rest of a save is its instance's own, and IncCtx is per thread
std::atomic<uint64_t> g_inc_saves{0}, g_inc_incremental{0}, g_inc_checked{0}, g_inc_mismatch{0}, g_inc_taken{0},
    g_inc_compared{0};
std::atomic<int> g_inc_mode{-1};   // -1 unread; FFCC_GBA_SNAPSHOT_FULL=1: 0 (every save full); else 1; INC_CHECK: 2
// a save's time by part (QPC ticks, summed over every save): [0, 15) the sections in table order,
// 15 the write watch, 16 the base's copy, 17 the whole save
std::atomic<uint64_t> g_prof_ticks[18] = {};

// a memory region as the 64-byte blocks that differ from its baseline (null: zero): u32 size,
// u32 blocks written, the bitmap, the blocks
void put_delta(SnapWriter& w, const uint8_t* cur, const uint8_t* base, size_t n)
{
    std::vector<uint8_t>& o = *w.out;
    const uint32_t nb = (uint32_t)(n / kBlock);
    const size_t head = o.size(), bitmap = head + 8;
    o.resize(head + 8 + (nb + 7) / 8, 0);
    uint32_t changed = 0;
    // the incremental path: the base's delta of this region, and which of its pages were written
    const uint8_t* pbits = nullptr;
    const uint8_t* pblocks = nullptr;
    std::vector<uint8_t> pdirty;
    uintptr_t p0 = 0;
    if (g_inc.on && g_inc.prev_ok) {
        const uintptr_t a = (uintptr_t)cur;
        bool watched = false;
        for (int k = 0; k < 2; k++)
            watched = watched || (a >= g_inc.lo[k] && a + n <= g_inc.hi[k]);
        uint32_t psize = 0, pchanged = 0;
        const size_t bm = (nb + 7) / 8;
        if (watched && g_inc.prev.get(&psize, 4) && g_inc.prev.get(&pchanged, 4) && psize == n &&
            g_inc.prev.left >= bm + (size_t)pchanged * kBlock) {
            pbits = g_inc.prev.p;
            pblocks = g_inc.prev.p + bm;
            g_inc.prev.p += bm + (size_t)pchanged * kBlock;
            g_inc.prev.left -= bm + (size_t)pchanged * kBlock;
            p0 = a >> 12;
            pdirty.assign(((a + n - 1) >> 12) - p0 + 1, 0);
            for (uintptr_t pg : g_inc.dirty)
                if ((pg >> 12) >= p0 && (pg >> 12) - p0 < pdirty.size())
                    pdirty[(pg >> 12) - p0] = 1;
        } else {
            g_inc.prev_ok = false;   // out of step: this section and the rest of it in full
        }
    }
    // the blocks written through a pointer into a scratch with room for all of them (no zero fill),
    // appended in one copy at the end
    static thread_local std::vector<uint8_t> scratch;
    if (scratch.size() < (size_t)nb * kBlock)
        scratch.resize((size_t)nb * kBlock);
    uint8_t* const bits = o.data() + bitmap;
    uint8_t* dst = scratch.data();
    // a page-aligned region: a page's 64 blocks are 8 bitmap bytes, and the base's blocks of an
    // unwritten page are contiguous in its delta: taken in one copy
    const bool aligned = pbits && ((uintptr_t)cur & 4095) == 0;
    uint32_t k = 0;   // the base's next block
    for (uint32_t b = 0; b < nb;) {
        const uint8_t* c = cur + (size_t)b * kBlock;
        if (aligned && (b & 63) == 0 && b + 64 <= nb && !pdirty[((uintptr_t)c >> 12) - p0]) {
            uint64_t word;
            std::memcpy(&word, pbits + b / 8, 8);
            std::memcpy(bits + b / 8, &word, 8);
            const uint32_t cnt = (uint32_t)__builtin_popcountll(word);
            std::memcpy(dst, pblocks + (size_t)k * kBlock, (size_t)cnt * kBlock);
            dst += (size_t)cnt * kBlock;
            k += cnt, changed += cnt;
            g_inc.blocks_taken += 64;
            b += 64;
            continue;
        }
        if (pbits) {
            const bool pbit = (pbits[b / 8] >> (b & 7)) & 1;
            const uint8_t* pb = pbit ? pblocks + (size_t)k++ * kBlock : nullptr;
            const uintptr_t a = (uintptr_t)c;
            if (!pdirty[(a >> 12) - p0] && !pdirty[((a + kBlock - 1) >> 12) - p0]) {   // not written since the base
                if (pbit) {
                    bits[b / 8] |= (uint8_t)(1u << (b & 7));
                    std::memcpy(dst, pb, kBlock);
                    dst += kBlock;
                    changed++;
                }
                g_inc.blocks_taken++;
                b++;
                continue;
            }
            g_inc.blocks_compared++;
        }
        bool same;
        if (base) {
            same = std::memcmp(c, base + (size_t)b * kBlock, kBlock) == 0;
        } else {
            uint64_t x = 0;
            for (int i = 0; i < 8; i++) {
                uint64_t v;
                std::memcpy(&v, c + 8 * i, 8);
                x |= v;
            }
            same = x == 0;
        }
        if (!same) {
            bits[b / 8] |= (uint8_t)(1u << (b & 7));
            std::memcpy(dst, c, kBlock);
            dst += kBlock;
            changed++;
        }
        b++;
    }
    o.insert(o.end(), scratch.data(), dst);
    const uint32_t size = (uint32_t)n;
    std::memcpy(&o[head], &size, 4);
    std::memcpy(&o[head + 4], &changed, 4);
}

bool get_delta(SnapReader& r, uint8_t* cur, const uint8_t* base, size_t n)
{
    uint32_t size = 0, changed = 0;
    if (!get(r, size) || !get(r, changed) || size != n)
        return false;
    const uint32_t nb = (uint32_t)(n / kBlock);
    const size_t bm = (nb + 7) / 8;
    if (r.left < bm + (size_t)changed * kBlock)
        return false;
    const uint8_t* bits = r.p;
    const uint8_t* blocks = r.p + bm;
    uint32_t used = 0;
    for (uint32_t b = 0; b < nb; b++) {
        uint8_t* c = cur + (size_t)b * kBlock;
        if (bits[b / 8] >> (b & 7) & 1) {
            if (used == changed)
                return false;
            std::memcpy(c, blocks + (size_t)used++ * kBlock, kBlock);
        } else if (base) {
            std::memcpy(c, base + (size_t)b * kBlock, kBlock);
        } else {
            std::memset(c, 0, kBlock);
        }
    }
    if (used != changed)
        return false;
    r.p += bm + (size_t)changed * kBlock;
    r.left -= bm + (size_t)changed * kBlock;
    return true;
}

const uint8_t* ewram_base(const w2c_env* in) { return in->base_prog >= 0 ? g_ewram_base[in->base_prog].data() : nullptr; }
const uint8_t* host_base(const w2c_env* in) { return in->base_prog >= 0 ? g_host_base[in->base_prog].data() : nullptr; }

// ppu: the renderer's between-lines state, the finished frame by its hash, and the frame being drawn as
// its delta from the finished one (the lines not yet drawn this frame are the finished frame's).
// the instance used to find the named frame again in a ring of its last
// 32 FINISHED frames; a restore over more than that refused ("older than the last 32"), measured
// in mp2_shop/perturb (an 8-field probe over a load's stall row, whose catch-up runs many GBA frames in one
// field), after P6 had restored the GameCube side. Now every frame a save names is kept while a live
// snapshot may name it (name_frame, retain_frames), shared, not copied; can_restore asks the same lookup
// first. (Carrying the frame in the blob instead was measured: 4 clients' save 100 -> 280 us median, the
// blobs 131 -> 748 KB, against R4's 1 ms p99 for the whole save + digest at 0.95 ms.)
void sec_ppu_save(w2c_env* in, SnapWriter& w)
{
    uint8_t st[ffcc::gba::ppu::Renderer::kStateBytes];
    in->ppu->get_state(st);
    w.put(st, sizeof st);
    put(w, in->ppu_written), put(w, in->done_frame), put(w, in->done_hash);
    put_delta(w, reinterpret_cast<const uint8_t*>(in->ppu->frame()), reinterpret_cast<const uint8_t*>(in->done->data()),
              kFramePx * 4);
}
constexpr size_t kPpuHashAt = ffcc::gba::ppu::Renderer::kStateBytes + 1 + 8;   // the hash's offset in the section
bool sec_ppu_load(w2c_env* in, SnapReader& r)
{
    uint8_t st[ffcc::gba::ppu::Renderer::kStateBytes];
    uint8_t written;
    uint64_t frame, hash;
    if (!r.get(st, sizeof st) || !get(r, written) || !get(r, frame) || !get(r, hash))
        return false;
    if (hash != in->done_hash) {
        const w2c_env::Named* n = find_named(in, hash);
        if (!n) {
            std::fprintf(stderr, "gba native: restore: the snapshot's finished frame is not kept (%zu kept, %s)\n",
                         in->named.size(), in->live_set ? "a live set given" : "the last saves' only");
            return false;
        }
        in->done = n->px;   // shared: the next finish_frame takes another buffer
    }
    in->ppu->set_state(st);
    in->ppu_written = written;
    in->done_frame = frame;
    in->done_hash = hash;
    return get_delta(r, reinterpret_cast<uint8_t*>(in->ppu->frame()), reinterpret_cast<const uint8_t*>(in->done->data()),
                     kFramePx * 4);
}
bool sec_ppu_check(w2c_env* in, SnapReader& r)
{
    uint64_t hash;
    if (r.left < kPpuHashAt + 8)
        return false;
    std::memcpy(&hash, r.p + kPpuHashAt, 8);
    return hash == in->done_hash || find_named(in, hash);
}

// prog
void sec_prog_save(w2c_env* in, SnapWriter& w)
{
    const int32_t prog = in->prog ? (int32_t)(in->prog - kPrograms) : -1, base = in->base_prog;
    const uint8_t loaded = in->loaded;
    const int32_t boot = in->boot_stage;
    const uint32_t sp = in->module ? in->prog->get_sp(in->module) : 0;
    const uint8_t race = in->race_fix;   // the loaded image carries the race fix
    int32_t var = -1;   // which of the program's images (the minigame's 18)
    if (in->prog && in->variant) {
        size_t n = 0;
        const gba_variant* v = in->prog->variants(&n);
        var = (int32_t)(in->variant - v);
    }
    // (race stays last: the mutation self-test flips the section's last byte)
    put(w, prog), put(w, base), put(w, loaded), put(w, boot), put(w, in->game_code), put(w, sp), put(w, var), put(w, race);
}
// the prog section's fields, and whether this instance can take them (its modules, the baselines)
struct ProgFields {
    int32_t prog, base, boot;
    uint8_t loaded, race;
    uint32_t code, sp;
    int32_t var;
    const gba_variant* variant;
};
bool prog_read(w2c_env* in, SnapReader& r, ProgFields& f)
{
    if (!get(r, f.prog) || !get(r, f.base) || !get(r, f.loaded) || !get(r, f.boot) || !get(r, f.code) || !get(r, f.sp) ||
        !get(r, f.var) || !get(r, f.race))
        return false;
    if (f.prog < -1 || f.prog >= kNumPrograms || f.base < -1 || f.base >= kNumPrograms || (f.loaded && f.prog < 0) ||
        (f.loaded && !in->modules[f.prog]) || (f.base >= 0 && g_ewram_base[f.base].empty()))
        return false;
    f.variant = nullptr;
    if (f.prog >= 0 && f.var >= 0) {
        size_t n = 0;
        const gba_variant* v = kPrograms[f.prog].variants(&n);
        if ((size_t)f.var >= n)
            return false;
        f.variant = &v[f.var];
    }
    return true;
}
bool sec_prog_check(w2c_env* in, SnapReader& r)
{
    ProgFields f;
    return prog_read(in, r, f);
}
bool sec_prog_load(w2c_env* in, SnapReader& r)
{
    ProgFields f;
    if (!prog_read(in, r, f))
        return false;
    const int32_t prog = f.prog, base = f.base, boot = f.boot;
    const uint8_t loaded = f.loaded, race = f.race;
    const uint32_t code = f.code, sp = f.sp;
    const gba_variant* variant = f.variant;
    in->prog = prog >= 0 ? &kPrograms[prog] : nullptr;
    in->variant = variant;
    in->race_fix = race != 0;
    in->base_prog = base;
    in->loaded = loaded != 0;
    in->module = loaded ? in->modules[prog] : nullptr;
    if (in->module)
        in->prog->set_sp(in->module, sp);
    in->boot_stage = boot;
    in->game_code = code;
    in->start_req = false;
    in->unwind = kUnwindNone;
    return true;
}

// exec: the fiber, parked
// No implicit padding: the digest hashes the bytes before `depth` raw. `rel` is the program's stack
// above the idle park (address-free: the same build parks at the same depths); `depth` is the span
// from the stack top, which differs per fiber (Windows starts each fiber's stack pointer at its own
// offset under the top: measured 464 bytes apart between two instances), so it isn't digested.
struct ExecHead {
    uint8_t has_fiber, wait_equal;
    uint16_t wait_mask, raised, pad;
    int32_t fstate, wait_line;
    uint32_t ml_target, pad2;   // the main-loop replay's wait (wait_line -3)
    uint64_t rel, depth;
};
static_assert(sizeof(ExecHead) == 40, "ExecHead: review its padding (the exec digest hashes it raw)");
void sec_exec_save(w2c_env* in, SnapWriter& w)
{
    ExecHead h{};
    h.has_fiber = in->fiber != nullptr;
    h.wait_equal = in->wait_equal;
    h.wait_mask = in->wait_mask;
    h.raised = in->raised;
    h.fstate = in->fstate;
    h.wait_line = in->wait_line;
    h.ml_target = in->ml_target;
    h.depth = in->fiber ? in->stack_top - in->park_sp : 0;
    h.rel = in->fiber ? in->idle_sp - in->park_sp : 0;
    put(w, h);
    if (h.depth)
        w.put(reinterpret_cast<const void*>(in->park_sp), (size_t)h.depth);
}
// whether this instance's fiber can take the parked span (every page of it touched before: the same
// fiber parked there)
bool exec_span_ok(w2c_env* in, const ExecHead& h)
{
    if (!h.has_fiber)
        return true;
    if (!in->fiber || h.depth < 8 || h.depth > 1024 * 1024)
        return false;
    if (g_drop_stack)
        return true;
    const uint64_t sp = in->stack_top - h.depth;
    MEMORY_BASIC_INFORMATION mbi;
    for (uint64_t a = sp & ~0xFFFull; a < in->stack_top; a += 0x1000)
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & PAGE_GUARD))
            return false;
    return true;
}
bool sec_exec_check(w2c_env* in, SnapReader& r)
{
    ExecHead h;
    return get(r, h) && r.left >= h.depth && exec_span_ok(in, h);
}
bool sec_exec_load(w2c_env* in, SnapReader& r)
{
    ExecHead h;
    if (!get(r, h) || r.left < h.depth || !exec_span_ok(in, h))
        return false;
    if (h.has_fiber) {
        if (g_drop_stack) {   // planted (the control): the state restored, the parked stack not
            reset_fiber_idle(in);
            r.p += h.depth;
            r.left -= (size_t)h.depth;
            goto fields;
        }
        const uint64_t sp = in->stack_top - h.depth;
        std::memcpy(reinterpret_cast<void*>(sp), r.p, (size_t)h.depth);
        in->park_sp = sp;
        r.p += h.depth;
        r.left -= (size_t)h.depth;
    } else {
        reset_fiber_idle(in);   // no fiber then: the fiber made since is idle, as if never made
    }
fields:
    in->fstate = h.fstate;
    in->wait_equal = h.wait_equal != 0;
    in->wait_mask = h.wait_mask;
    in->raised = h.raised;
    in->wait_line = h.wait_line;
    in->ml_target = h.ml_target;
    in->on_fiber = false;
    in->in_irq = false;
    return true;
}
uint64_t sec_exec_digest(const uint8_t* b, size_t n, uint64_t h)
{
    // address-free: the state, the wait, the program's stack depth above the idle park
    const size_t k = offsetof(ExecHead, depth);
    return fnv(b, n < k ? n : k, h);
}

// time
void sec_time_save(w2c_env* in, SnapWriter& w)
{
    put(w, in->synced_tick), put(w, in->rem), put(w, in->cycles), put(w, in->line_cycle), put(w, in->vcount);
    put(w, in->frames_loaded), put(w, in->iters);   // frame boundaries and main-loop iterations since the load
    put(w, in->vblank_cycle);                        // the last line-160 start (the cost model's gate)
    put(w, in->cost_until);   // the init time model's wait (wait_line -4)
    put(w, in->kr_pos);       // the key replay's next entry (comparison runs)
    put(w, in->mp_k);         // the pass replay's next pass
    // the connection check replay's next entry (nw5b's) and the by-frame key replay's last value;
    // neither was saved, so a rollback replayed the checks the abandoned timeline had already taken
    put(w, in->cr_pos), put(w, in->kr_last);
}
bool sec_time_load(w2c_env* in, SnapReader& r)
{
    return get(r, in->synced_tick) && get(r, in->rem) && get(r, in->cycles) && get(r, in->line_cycle) &&
           get(r, in->vcount) && get(r, in->frames_loaded) && get(r, in->iters) && get(r, in->vblank_cycle) &&
           get(r, in->cost_until) && get(r, in->kr_pos) && get(r, in->mp_k) && get(r, in->cr_pos) && get(r, in->kr_last);
}

// hw
void sec_hw_save(w2c_env* in, SnapWriter& w)
{
    for (const DmaState& d : in->dma) {
        const uint8_t armed = d.armed;
        put(w, d.src), put(w, d.dst), put(w, d.count), put(w, armed);
    }
    w.put(in->tm_reload, sizeof in->tm_reload);
    w.put(in->tm_start, sizeof in->tm_start);
    put(w, in->keys);
}
bool sec_hw_load(w2c_env* in, SnapReader& r)
{
    for (DmaState& d : in->dma) {
        uint8_t armed;
        if (!get(r, d.src) || !get(r, d.dst) || !get(r, d.count) || !get(r, armed))
            return false;
        d.armed = armed != 0;
    }
    return r.get(in->tm_reload, sizeof in->tm_reload) && r.get(in->tm_start, sizeof in->tm_start) && get(r, in->keys);
}

void sec_io_save(w2c_env* in, SnapWriter& w) { w.put(in->io, sizeof in->io); }
bool sec_io_load(w2c_env* in, SnapReader& r) { return r.get(in->io, sizeof in->io); }
void sec_ewram_save(w2c_env* in, SnapWriter& w) { put_delta(w, in->ewram, ewram_base(in), sizeof in->ewram); }
bool sec_ewram_load(w2c_env* in, SnapReader& r) { return get_delta(r, in->ewram, ewram_base(in), sizeof in->ewram); }
void sec_iwram_save(w2c_env* in, SnapWriter& w) { put_delta(w, in->iwram, nullptr, sizeof in->iwram); }
bool sec_iwram_load(w2c_env* in, SnapReader& r) { return get_delta(r, in->iwram, nullptr, sizeof in->iwram); }
void sec_video_save(w2c_env* in, SnapWriter& w)
{
    put_delta(w, in->pltt, nullptr, sizeof in->pltt);
    put_delta(w, in->vram, nullptr, sizeof in->vram);
    put_delta(w, in->oam, nullptr, sizeof in->oam);
}
bool sec_video_load(w2c_env* in, SnapReader& r)
{
    return get_delta(r, in->pltt, nullptr, sizeof in->pltt) && get_delta(r, in->vram, nullptr, sizeof in->vram) &&
           get_delta(r, in->oam, nullptr, sizeof in->oam);
}
void sec_host_save(w2c_env* in, SnapWriter& w) { put_delta(w, in->host.data(), host_base(in), in->host.size()); }
bool sec_host_load(w2c_env* in, SnapReader& r) { return get_delta(r, in->host.data(), host_base(in), in->host.size()); }
void sec_stats_save(w2c_env* in, SnapWriter& w) { put(w, in->st); }
bool sec_stats_load(w2c_env* in, SnapReader& r) { return get(r, in->st); }
// the APU: FIFOs, the PSG channels, the output grid and the samples not yet handed to the
// host (the host's mix ring is not state); the BIOS's MP2K keeps all its state in program memory
void sec_apu_save(w2c_env* in, SnapWriter& w) { put(w, in->apu); }
bool sec_apu_load(w2c_env* in, SnapReader& r) { return get(r, in->apu); }

std::vector<ffcc::gba::native::Section>& sections()
{
    static std::vector<ffcc::gba::native::Section> t = {
        {"ppu", sec_ppu_save, sec_ppu_load, nullptr, sec_ppu_check},
        {"prog", sec_prog_save, sec_prog_load, nullptr, sec_prog_check},
        {"exec", sec_exec_save, sec_exec_load, sec_exec_digest, sec_exec_check},
        {"time", sec_time_save, sec_time_load, nullptr},
        {"hw", sec_hw_save, sec_hw_load, nullptr},
        {"io", sec_io_save, sec_io_load, nullptr},
        {"ewram", sec_ewram_save, sec_ewram_load, nullptr},   // after prog: its baseline is prog's
        {"iwram", sec_iwram_save, sec_iwram_load, nullptr},
        {"video", sec_video_save, sec_video_load, nullptr},
        {"host", sec_host_save, sec_host_load, nullptr},
        {"stats", sec_stats_save, sec_stats_load, nullptr},
        {"apu", sec_apu_save, sec_apu_load, nullptr},   // the sound output (apu.h): one POD struct
    };
    return t;
}

bool at_snapshot_point(const w2c_env* in)
{
    return !in->on_fiber && !in->in_irq && in->fstate != kFiberRunning && !in->bare_irq && !in->unwind;
}

// the blob's sections: (offset, length) each; false on any framing error
bool frame(const uint8_t* blob, size_t size, std::vector<std::pair<size_t, size_t>>& at, uint64_t* inst,
           uint64_t* top)
{
    SnapReader r{blob, size};
    uint32_t magic, n;
    uint64_t a, b;
    if (!get(r, magic) || magic != kSnapMagic || !get(r, n) || n != sections().size() || !get(r, a) || !get(r, b))
        return false;
    at.clear();
    for (uint32_t i = 0; i < n; i++) {
        uint32_t len;
        if (!get(r, len) || len > r.left)
            return false;
        at.emplace_back((size_t)(r.p - blob), (size_t)len);
        r.p += len;
        r.left -= len;
    }
    if (inst) *inst = a;
    if (top) *top = b;
    return r.left == 0;
}

}  // namespace

int add_section(const Section& s)
{
    sections().push_back(s);
    return (int)sections().size() - 1;
}
int section_count() { return (int)sections().size(); }
const char* section_name(int i) { return i >= 0 && i < section_count() ? sections()[(size_t)i].name : "?"; }

namespace {
// the sections made only of memory deltas (the incremental path's; ppu's delta is against the
// finished frame, which moves, and its frame is not watched)
bool delta_only(const char* name)
{
    return !std::strcmp(name, "ewram") || !std::strcmp(name, "iwram") || !std::strcmp(name, "video") ||
           !std::strcmp(name, "host");
}
// the written pages of the instance and its host region since the last reset (and reset them);
// false: the write watch is not available (a full save)
bool take_written(w2c_env* in, std::vector<uintptr_t>* pages)
{
    static thread_local std::vector<void*> addrs;
    const std::pair<void*, size_t> r[2] = {{in, sizeof(w2c_env)}, {in->host.data(), in->host.size()}};
    if (pages) pages->clear();
    for (const auto& [p, n] : r) {
        if (!pages) {
            if (ResetWriteWatch(p, n) != 0) return false;
            continue;
        }
        addrs.resize(n / 4096 + 2);
        ULONG_PTR count = addrs.size();
        ULONG gran = 0;
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, p, n, addrs.data(), &count, &gran) != 0 || count >= addrs.size())
            return false;
        for (ULONG_PTR i = 0; i < count; i++) pages->push_back((uintptr_t)addrs[i]);
    }
    return true;
}
void inc_mode_read()
{
    const char* f = std::getenv("FFCC_GBA_SNAPSHOT_FULL");
    const char* c = std::getenv("FFCC_GBA_SNAPSHOT_INC_CHECK");
    g_inc_mode = (f && *f && std::strcmp(f, "0")) ? 0 : (c && *c && std::strcmp(c, "0")) ? 2 : 1;
}
void write_blob(w2c_env* in, std::vector<uint8_t>& out, const std::vector<std::pair<size_t, size_t>>* prev_at)
{
    SnapWriter w{&out};
    const uint32_t n = (uint32_t)sections().size();
    const uint64_t id = (uint64_t)(uintptr_t)in, top = in->stack_top;
    put(w, kSnapMagic), put(w, n), put(w, id), put(w, top);
    for (size_t i = 0; i < sections().size(); i++) {
        const Section& s = sections()[i];
        const size_t at = out.size();
        out.resize(at + 4);
        g_inc.prev_ok = prev_at && delta_only(s.name);
        if (g_inc.prev_ok)
            g_inc.prev = SnapReader{in->inc_blob.data() + (*prev_at)[i].first, (*prev_at)[i].second};
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        s.save(in, w);
        QueryPerformanceCounter(&t1);
        if (i < 15) g_prof_ticks[i] += (uint64_t)(t1.QuadPart - t0.QuadPart);
        const uint32_t len = (uint32_t)(out.size() - at - 4);
        std::memcpy(&out[at], &len, 4);
    }
    g_inc.prev_ok = false;
}
}  // namespace

bool save(Instance* in, std::vector<uint8_t>& out)
{
    out.clear();
    if (!in || !at_snapshot_point(in))
        return false;
    name_frame(in);   // the finished frame this blob names is kept while it may be restored
    if (g_inc_mode < 0)
        inc_mode_read();
    ++g_inc_saves;
    LARGE_INTEGER q0, q1, q2, q3;
    QueryPerformanceCounter(&q0);
    // incremental when the instance has a base with today's baselines and the watch reports
    std::vector<std::pair<size_t, size_t>> prev_at;
    const bool inc = g_inc_mode > 0 && !in->inc_blob.empty() && in->inc_base_prog == in->base_prog &&
                     frame(in->inc_blob.data(), in->inc_blob.size(), prev_at, nullptr, nullptr) &&
                     take_written(in, &g_inc.dirty);
    if (!inc)
        take_written(in, nullptr);   // the base starts here
    QueryPerformanceCounter(&q1);
    g_prof_ticks[15] += (uint64_t)(q1.QuadPart - q0.QuadPart);
    g_inc.on = inc;
    g_inc.lo[0] = (uintptr_t)in, g_inc.hi[0] = (uintptr_t)in + sizeof(w2c_env);
    g_inc.lo[1] = (uintptr_t)in->host.data(), g_inc.hi[1] = g_inc.lo[1] + in->host.size();
    g_inc.blocks_taken = g_inc.blocks_compared = 0;
    out.reserve(in->inc_blob.size() + 4096);
    write_blob(in, out, inc ? &prev_at : nullptr);
    g_inc.on = false;
    if (inc) {
        ++g_inc_incremental;
        g_inc_taken += g_inc.blocks_taken, g_inc_compared += g_inc.blocks_compared;
        if (g_inc_mode == 2) {   // the check: a full save of the same state, byte for byte
            static thread_local std::vector<uint8_t> full;
            full.clear();
            write_blob(in, full, nullptr);
            ++g_inc_checked;
            if (full != out) {
                if (!g_inc_mismatch++)
                    std::fprintf(stderr, "gba native: incremental save differs from a full one (%zu vs %zu bytes)\n",
                                 out.size(), full.size());
                out.swap(full);   // the full one is right
            }
        }
    }
    QueryPerformanceCounter(&q2);
    in->inc_blob.assign(out.begin(), out.end());
    in->inc_base_prog = in->base_prog;
    QueryPerformanceCounter(&q3);
    g_prof_ticks[16] += (uint64_t)(q3.QuadPart - q2.QuadPart);
    g_prof_ticks[17] += (uint64_t)(q3.QuadPart - q0.QuadPart);
    return true;
}

void retain_frames(Instance* in, const uint64_t* hashes, size_t n)
{
    if (!in)
        return;
    in->live.assign(hashes, hashes + n);
    in->live_set = true;
    prune_named(in);
}

bool blob_frame_hash(const uint8_t* blob, size_t size, uint64_t* hash)
{
    std::vector<std::pair<size_t, size_t>> at;
    if (!frame(blob, size, at, nullptr, nullptr) || at.empty() || at[0].second < kPpuHashAt + 8)
        return false;
    std::memcpy(hash, blob + at[0].first + kPpuHashAt, 8);
    return true;
}

std::string blob_stats_text(const uint8_t* blob, size_t size)
{
    std::vector<std::pair<size_t, size_t>> at;
    if (!frame(blob, size, at, nullptr, nullptr))
        return {};
    for (size_t i = 0; i < at.size() && i < sections().size(); i++)
        if (!std::strcmp(sections()[i].name, "stats") && at[i].second == sizeof(Stats)) {
            Stats st;
            std::memcpy(&st, blob + at[i].first, sizeof(Stats));
            char v[320];
            std::snprintf(v, sizeof v, "[f%llu c%llu l%llu hr%llu i%llu d%llu u%llu t%llu mr%llu ih%llu e%x st%lld bs%d fs%d lt%d]",
                          (unsigned long long)st.frames, (unsigned long long)st.cycles, (unsigned long long)st.loads,
                          (unsigned long long)st.hard_resets, (unsigned long long)st.irqs, (unsigned long long)st.dmas,
                          (unsigned long long)st.unmapped, (unsigned long long)st.traps,
                          (unsigned long long)st.main_resumes, (unsigned long long)st.init_held, unsigned(st.entry),
                          (long long)st.synced_tick, st.boot_stage, st.fiber_state, st.last_trap);
            return v;
        }
    return {};
}

size_t frames_kept(const Instance* in) { return in ? in->named.size() : 0; }

void inc_counts(uint64_t out[6])
{
    out[0] = g_inc_saves, out[1] = g_inc_incremental, out[2] = g_inc_checked, out[3] = g_inc_mismatch;
    out[4] = g_inc_taken, out[5] = g_inc_compared;
}

std::string save_profile()
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const double n = g_inc_saves ? (double)g_inc_saves : 1.0, us = 1e6 / (double)f.QuadPart;
    std::string s = "{";
    char b[96];
    for (int i = 0; i < 18; i++) {
        const char* name = i < section_count() && i < 15 ? section_name(i) : i == 15 ? "write_watch" : i == 16 ? "base_copy" : i == 17 ? "whole" : nullptr;
        if (!name) continue;
        std::snprintf(b, sizeof b, "%s\"%s\": %.2f", s.size() > 1 ? ", " : "", name, (double)g_prof_ticks[i] * us / n);
        s += b;
    }
    return s + "}";   // mean microseconds per client save
}

bool can_restore(Instance* in, const uint8_t* blob, size_t size)
{
    std::vector<std::pair<size_t, size_t>> at;
    uint64_t id = 0, top = 0;
    if (!in || !at_snapshot_point(in) || !frame(blob, size, at, &id, &top) || id != (uint64_t)(uintptr_t)in)
        return false;
    if (in->fiber && top != in->stack_top)
        return false;
    // every refusal restore() can make on this instance's state, asked here first: P6 asks
    // can_restore before it changes anything and restores the clients last, so a section refused only in
    // restore() left the GameCube side restored and the client not ("GBA client 1 not restored")
    for (size_t i = 0; i < at.size(); i++) {
        const Section& s = sections()[i];
        SnapReader r{blob + at[i].first, at[i].second};
        if (s.check && (int)i != g_skip_section && !s.check(in, r))
            return false;
    }
    return true;
}

bool restore(Instance* in, const uint8_t* blob, size_t size)
{
    std::vector<std::pair<size_t, size_t>> at;
    uint64_t id = 0, top = 0;
    if (!in || !at_snapshot_point(in) || !frame(blob, size, at, &id, &top) || id != (uint64_t)(uintptr_t)in) {
        std::fprintf(stderr, "gba native: restore refused: %s\n", !in ? "no instance" : !at_snapshot_point(in) ? "not at a snapshot point"
                                                                  : id != (uint64_t)(uintptr_t)in ? "another instance's blob" : "bad frame");
        return false;
    }
    if (in->fiber && top != in->stack_top) {
        std::fprintf(stderr, "gba native: restore refused: the stack top moved\n");
        return false;
    }
    in->inc_blob.clear();   // memory is about to change outside a save: no base until it is the blob's
    for (size_t i = 0; i < at.size(); i++) {
        if ((int)i == g_skip_section)
            continue;   // planted: the control
        SnapReader r{blob + at[i].first, at[i].second};
        if (!sections()[i].load(in, r) || r.left != 0) {
            std::fprintf(stderr, "gba native: restore: section %s failed\n", sections()[i].name);
            return false;
        }
    }
    // the restored program's own replay lists, by its load count (the stats section's), not the lists
    // a load after the save point set (none before the first load)
    const auto lr = in->replays_by_load.find(in->st.loads);
    const w2c_env::LoadReplays none{};
    const w2c_env::LoadReplays& l = lr != in->replays_by_load.end() ? lr->second : none;
    in->ml_replay = l.ml, in->mp = l.mp, in->mp_counter = l.mp_counter, in->kr = l.kr, in->kr_frame = l.kr_frame;
    in->kr_groups = l.kr_groups, in->cr = l.cr;
    // the memory is now exactly the blob's (a planted control leaves a section out: no base then)
    if (g_skip_section < 0 && !g_drop_stack && take_written(in, nullptr)) {
        in->inc_blob.assign(blob, blob + size);
        in->inc_base_prog = in->base_prog;
    }
    return true;
}

bool digest_blob(const uint8_t* blob, size_t size, std::vector<uint64_t>& parts, uint64_t* master)
{
    std::vector<std::pair<size_t, size_t>> at;
    if (!frame(blob, size, at, nullptr, nullptr))
        return false;
    parts.assign(at.size(), 0);
    uint64_t m = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < at.size(); i++) {
        const Section& s = sections()[i];
        const uint64_t h0 = fnv(reinterpret_cast<const uint8_t*>(s.name), std::strlen(s.name), 0xCBF29CE484222325ull);
        parts[i] = s.digest ? s.digest(blob + at[i].first, at[i].second, h0) : fnv(blob + at[i].first, at[i].second, h0);
        m = fnv(reinterpret_cast<const uint8_t*>(&parts[i]), 8, m);
    }
    if (master) *master = m;
    return true;
}

bool digest_blob_portable(const uint8_t* blob, size_t size, uint64_t* master)
{
    std::vector<std::pair<size_t, size_t>> at;
    if (!frame(blob, size, at, nullptr, nullptr))
        return false;
    static thread_local std::vector<uint8_t> copy;
    copy.assign(blob, blob + size);
    for (size_t i = 0; i < at.size(); i++)
        if (!std::strcmp(sections()[i].name, "exec") && at[i].second >= sizeof(ExecHead)) {
            ExecHead h;
            std::memcpy(&h, copy.data() + at[i].first, sizeof h);
            h.rel = h.rel != 0;
            std::memcpy(copy.data() + at[i].first, &h, sizeof h);
        }
    std::vector<uint64_t> parts;
    if (!digest_blob(copy.data(), copy.size(), parts, master))
        return false;
    // the ppu section is the picture (the renderer's between-lines state and the
    // finished frame), which the program never reads back. A quiet replayed field doesn't draw, so a
    // peer that replayed a tick quietly (far from its tip) and one that drew it (its last 2 fields,
    // FFCC_RB_DRAW_LAST) hold different pictures over the same game state until the next drawn frame:
    // measured, a 2-seat session's POST FORK at tick 2650 with every other section equal (the follower
    // 7 ticks back replayed quietly, the initiator 1 back drew). The portable digest leaves it out; the
    // snapshot keeps it (the restore puts the picture back), P4's digest_blob still covers it.
    uint64_t m = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < parts.size(); i++) {
        if (!std::strcmp(sections()[i].name, "ppu")) parts[i] = 0;
        m = fnv(reinterpret_cast<const uint8_t*>(&parts[i]), 8, m);
    }
    if (master) *master = m;
    return true;
}

bool digest(Instance* in, std::vector<uint64_t>& parts, uint64_t* master)
{
    static thread_local std::vector<uint8_t> scratch;
    return save(in, scratch) && digest_blob(scratch.data(), scratch.size(), parts, master);
}

bool blob_section_sizes(const uint8_t* blob, size_t size, std::vector<size_t>& sizes)
{
    std::vector<std::pair<size_t, size_t>> at;
    if (!frame(blob, size, at, nullptr, nullptr))
        return false;
    sizes.clear();
    for (auto& p : at) sizes.push_back(p.second);
    return true;
}

StackScan scan_stack(Instance* in)
{
    StackScan s{};
    if (!in || !in->fiber || !at_snapshot_point(in))
        return s;
    const uintptr_t lo = in->park_sp, top = in->stack_top, stack_lo = top - 1024 * 1024;
    const uintptr_t me = (uintptr_t)in, me_end = me + sizeof(w2c_env);
    const uintptr_t hb = (uintptr_t)in->host.data(), he = hb + in->host.size();
    HMODULE exe = GetModuleHandleW(nullptr);
    MEMORY_BASIC_INFORMATION mbi;
    uintptr_t exe_lo = (uintptr_t)exe, exe_hi = exe_lo;
    {   // the exe image's extent: its allocation's regions
        uintptr_t a = exe_lo;
        while (VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi) && mbi.AllocationBase == exe) {
            a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
            exe_hi = a;
        }
    }
    s.bytes = top - lo;
    for (uintptr_t p = lo; p + 8 <= top; p += 8) {
        uint64_t v;
        std::memcpy(&v, reinterpret_cast<const void*>(p), 8);
        s.words++;
        if (v >= stack_lo && v <= top) { s.to_stack++; continue; }
        if (v >= me && v < me_end) { s.to_instance++; continue; }
        if (v >= hb && v < he) { s.to_host_buf++; continue; }
        bool mod = false;
        for (int i = 0; i < kNumPrograms; i++)
            if (in->modules[i] && v >= (uintptr_t)in->modules[i] && v < (uintptr_t)in->modules[i] + kPrograms[i].size())
                mod = true;
        if (mod) { s.to_module++; continue; }
        if (v >= exe_lo && v < exe_hi) { s.to_exe++; continue; }
        if (v < 0x10000 || v > 0x7FFFFFFFFFFFull || !VirtualQuery(reinterpret_cast<void*>(v), &mbi, sizeof mbi) ||
            mbi.State != MEM_COMMIT) {
            s.non_pointer++;
            continue;
        }
        if (mbi.Type == MEM_IMAGE) { s.to_dll++; continue; }
        s.to_other++;
        if (!s.first_other) s.first_other = v;
    }
    return s;
}

void plant_drop_stack(bool on) { g_drop_stack = on; }

void plant_skip_section(const char* name)
{
    g_skip_section = -1;
    if (name)
        for (int i = 0; i < section_count(); i++)
            if (!std::strcmp(section_name(i), name))
                g_skip_section = i;
}

}  // namespace ffcc::gba::native
