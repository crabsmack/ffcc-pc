// port/gba/core.cpp: the embedded mGBA cores (see core.h). Own code on mGBA's public and internal
// API (MPL-2.0, linked, never copied). Dolphin's GBA integration (GPL) was read to learn how it
// drives the same API; nothing of it is here. Compiled with mGBA's include dirs and defines
// (tools/port/build.py's "portgba" flags).
#include "core.h"

#include <mgba-util/vfs.h>   // first: its common.h brings winsock2.h before anything brings windows.h
#include <mgba/core/config.h>
#include <mgba/core/core.h>
#include <mgba/core/log.h>
#include <mgba/core/sync.h>
#include <mgba/core/timing.h>
#include <mgba/gba/interface.h>
#include <mgba/internal/arm/arm.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/sio.h>

#include "../debug/crc32.h"   // zlib's CRC-32 (the trace's; mGBA's crc32.c clashes with another crc32 at link)
#include "../status.h"
#include "audio.h"            // GBA sound: the capture and the play mix
#include "ppu/ppu.h"          // the native renderer

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

extern "C" void ffcc_gba_write_pc(ARMCore* cpu, uint32_t pc);   // mgba_glue.c (ARMWritePC is C-only)

#ifdef FFCC_GBA_BACKENDS   // the port: core.h over this (emulated) and the native GBA, port/gba/backend.cpp
namespace ffcc::gba::emu {
#else
namespace ffcc::gba {
#endif
namespace {

constexpr int kWidth = 240, kHeight = 160;
constexpr uint32_t kSwiHardReset = 0x26;

struct Core;

// The JOY-bus SIO driver: it only tracks whether the program has SIO in JOY-bus mode (no JOY
// response otherwise, which is what a console GBA without a JOY-bus program gives) and lets
// GBASIOJOYSendCommand do the rest (JOYCNT/JOYSTAT/JOY_RECV/JOY_TRANS, the SIO IRQ).
struct Driver {
    GBASIODriver d;   // first: mGBA hands back the GBASIODriver*
    Core* owner;
};

// GBA sound (audio.h): the core's mAVStream, mGBA hands back the mAVStream*.
struct AvStream {
    mAVStream s;
    Core* owner;
};

struct Core {
    mCore* core = nullptr;
    Driver drv{};
    bool program = false;
    bool bios_on = false;      // the BIOS is mapped (set_bios before create)
    bool bios_runs = false;    // powered on with the BIOS: the core runs even with no program
    bool link = false;
    bool hard_reset = false;   // SWI 0x26 seen during the current run
    int64_t t = 0;             // virtual tick run to
    uint64_t rem = 0;          // remainder of the tick -> cycle conversion
    int64_t t_cpu = 0;         // sync_cpu's clock (GameCube CPU ticks) and its remainder (cycles x 486 MHz)
    uint64_t rem_cpu = 0;
    mCoreSync sync{};          // Dolphin's (use_dolphin_sync): no audio or video wait
    bool sync_on = false;
    int64_t debt = 0;          // cycles run past the last target (carried)
    mTimingEvent ev{};
    bool waiting = false;
    uint16_t keys = 0;
    Stats st{};
    std::vector<uint8_t> expect;              // expect_image's bytes, compared at the next hand-over
    uint32_t fb_crc = 0;                      // the latest finished frame's CRC
    uint32_t wire_count = 0, wire_crc = 0;    // the wire log (diag)
    std::vector<uint8_t> image;   // the loaded program (mGBA's VFile reads from its own copy)
    void (*swi16)(ARMCore*, int) = nullptr;
    void (*swi32)(ARMCore*, int) = nullptr;
    uint32_t video[kWidth * kHeight] = {};
    uint32_t done[kWidth * kHeight] = {};   // the last finished frame (finished_frame)
    uint64_t done_frame = 0;
    AvStream av{};   // GBA sound
    // the native renderer on this core's memory (FFCC_GBA_PPU): drawn line by line beside
    // mGBA's, its frame compared with mGBA's and/or presented in mGBA's place
    std::unique_ptr<ppu::Renderer> ppu;
    uint8_t ppu_written = 0;            // affine reference-point writes since the last line
    uint64_t ppu_frames = 0, ppu_equal = 0, ppu_equal_full = 0;
    bool ppu_diff_reported = false;
    int32_t run_begin_clock = 0;   // the key log's (below): the sync_cpu run in progress's start
    int64_t run_begin_cpu = 0;
    bool halted_at_sync = false;
};

Core g_cores[kChans];

// The key log (FFCC_GBA_KEY_LOG=path; observing only): the records the oracle's
// 2609b-t4 SI log (version 5, tools/dolphin/si_log.py) has, from this side, in the same 32-byte format
// behind an FFCSILOG header (version 5): 0xF5 each sync_cpu run (type 0; flags bit 0 halted when the
// sync point fired, bit 2 halted on return; the cycles scheduled, the GameCube CPU tick targeted and
// reached, the cycles past, the clock), 0xF3 a change of the core's keys (set_keys: the keys, before,
// the core's GameCube tick and clock), 0xF2 a KEYINPUT read (the keys set, the GameCube tick estimated
// from the run's start, the run's start, the cycles since it, the clock).
FILE* g_klog = nullptr;
const bool g_klog_on = [] {
    const char* p = std::getenv("FFCC_GBA_KEY_LOG");
    if (!(p && *p)) return false;
    g_klog = std::fopen(p, "wb");
    if (!g_klog) return false;
    std::setvbuf(g_klog, nullptr, _IOFBF, 1 << 20);
    uint8_t h[32] = {'F', 'F', 'C', 'S', 'I', 'L', 'O', 'G', 5, 0, 32, 0, 32, 0, 0, 0};
    const uint64_t tps = 486000000;
    std::memcpy(h + 16, &tps, 8);
    std::memcpy(h + 24, "GCCE01\0\0", 8);
    std::fwrite(h, 1, 32, g_klog);
    std::atexit([] { std::fclose(g_klog); });
    return true;
}();
void klog(uint8_t kind, int chan, uint16_t keys, uint32_t w4, uint64_t a, uint64_t b, uint32_t w24, uint32_t w28) {
    uint8_t r[32] = {kind, uint8_t(chan)};
    std::memcpy(r + 2, &keys, 2);
    std::memcpy(r + 4, &w4, 4);
    std::memcpy(r + 8, &a, 8);
    std::memcpy(r + 16, &b, 8);
    std::memcpy(r + 24, &w24, 4);
    std::memcpy(r + 28, &w28, 4);
    std::fwrite(r, 1, 32, g_klog);
}
bool g_early_exit = [] { const char* p = std::getenv("FFCC_GBA_EARLY_EXIT"); return !(p && *p == '0'); }();

uint32_t doCrc32(const void* p, size_t n) { return ffcc::trace::Crc32{}.bytes(p, n).value; }
uint32_t crc32(uint32_t crc, const void* p, size_t n) { return ffcc::trace::Crc32{crc}.bytes(p, n).value; }
Core* g_running = nullptr;   // the core inside runLoop (mGBA's logger has no per-core context)
void (*g_frame_hook)(int, uint64_t, const uint32_t*) = nullptr;

// ---- the native renderer beside mGBA's ----------------------------------------------------
// FFCC_GBA_PPU: unset/0 off; "check": every core's lines are also drawn by port/gba/ppu from the
// core's own VRAM/PLTT/OAM and I/O registers at the moment mGBA draws them, and each finished frame
// is compared with mGBA's (status gba_ppu_frames / gba_ppu_equal / gba_ppu_equal_full per channel,
// gba_ppu_first_diff); "1" (or "native"): the same, and the panes present the native frame in
// place of mGBA's. FFCC_GBA_PPU_PLANT=N: the native renderer reads palette entry N off by one (A5's
// control). mGBA's own frame still gives the trace's fb_crc either way.
enum class PpuMode { Off, Check, Present };
PpuMode ppu_mode() {
    static const PpuMode m = [] {
        const char* p = std::getenv("FFCC_GBA_PPU");
        if (!p || !*p || !std::strcmp(p, "0")) return PpuMode::Off;
        return !std::strcmp(p, "check") ? PpuMode::Check : PpuMode::Present;
    }();
    return m;
}

GBAVideoRenderer g_sw{};   // mGBA's software renderer's own entry points (the same for every core)

Core* by_renderer(GBAVideoRenderer* r) {
    for (Core& c : g_cores)
        if (c.core && static_cast<GBA*>(c.core->board)->video.renderer == r) return &c;
    return nullptr;
}

ppu::Line ppu_line(Core& c) {
    const GBA* gba = static_cast<GBA*>(c.core->board);
    return {reinterpret_cast<const uint8_t*>(gba->video.vram), reinterpret_cast<const uint8_t*>(gba->video.palette),
            reinterpret_cast<const uint8_t*>(gba->video.oam.raw), gba->memory.io, c.ppu_written};
}

uint16_t ppu_write_reg(GBAVideoRenderer* r, uint32_t address, uint16_t value) {
    if (Core* c = by_renderer(r)) {
        switch (address) {
        case GBA_REG_BG2X_LO: case GBA_REG_BG2X_HI: c->ppu_written |= ppu::kBg2X; break;
        case GBA_REG_BG2Y_LO: case GBA_REG_BG2Y_HI: c->ppu_written |= ppu::kBg2Y; break;
        case GBA_REG_BG3X_LO: case GBA_REG_BG3X_HI: c->ppu_written |= ppu::kBg3X; break;
        case GBA_REG_BG3Y_LO: case GBA_REG_BG3Y_HI: c->ppu_written |= ppu::kBg3Y; break;
        default: break;
        }
    }
    return g_sw.writeVideoRegister(r, address, value);
}
void ppu_draw(GBAVideoRenderer* r, int y) {
    g_sw.drawScanline(r, y);
    if (Core* c = by_renderer(r); c && c->ppu) {
        c->ppu->draw_line(y, ppu_line(*c));
        c->ppu_written = 0;
    }
}
void ppu_finish(GBAVideoRenderer* r) {
    g_sw.finishFrame(r);
    if (Core* c = by_renderer(r); c && c->ppu) c->ppu->finish_frame(static_cast<GBA*>(c->core->board)->memory.io);
}
void ppu_reset_core(GBAVideoRenderer* r) {
    if (Core* c = by_renderer(r); c && c->ppu) {
        c->ppu->reset();
        c->ppu_written = 0;
    }
}
void ppu_init(GBAVideoRenderer* r) {
    g_sw.init(r);
    ppu_reset_core(r);
}
void ppu_reset(GBAVideoRenderer* r) {
    g_sw.reset(r);
    ppu_reset_core(r);
}

// After a core's reset has given it mGBA's software renderer: its entry points wrapped (once; the
// renderer is the core's own and keeps them across later resets) and the native renderer created.
void ppu_attach(Core& c) {
    if (ppu_mode() == PpuMode::Off) return;
    GBAVideoRenderer* r = static_cast<GBA*>(c.core->board)->video.renderer;
    if (r->drawScanline != ppu_draw) {
        if (!g_sw.drawScanline) g_sw = *r;
        r->writeVideoRegister = ppu_write_reg;
        r->drawScanline = ppu_draw;
        r->finishFrame = ppu_finish;
        r->init = ppu_init;
        r->reset = ppu_reset;
    }
    if (!c.ppu) {
        c.ppu = std::make_unique<ppu::Renderer>();
        if (const char* p = std::getenv("FFCC_GBA_PPU_PLANT"); p && *p) c.ppu->plant_palette(std::atoi(p), 1);
    }
    c.ppu->reset();
    c.ppu_written = 0;
}

// A finished frame: the native one against mGBA's (color: the low 24 bits; full: the whole word).
void ppu_compare(Core& c) {
    if (!c.ppu) return;
    const int chan = int(&c - g_cores);
    const uint32_t* mine = c.ppu->frame();
    int first = -1;
    bool full = true;
    for (int i = 0; i < kWidth * kHeight; ++i) {
        if (first < 0 && ((mine[i] ^ c.video[i]) & ppu::kColorMask)) first = i;
        if (mine[i] != c.video[i]) full = false;
    }
    char key[8];
    std::snprintf(key, sizeof key, "%d", chan);
    ++c.ppu_frames;
    status::count("gba_ppu_frames", key);
    if (first < 0) {
        ++c.ppu_equal;
        status::count("gba_ppu_equal", key);
    }
    if (full) {
        ++c.ppu_equal_full;
        status::count("gba_ppu_equal_full", key);
    }
    if (first >= 0 && !c.ppu_diff_reported) {
        c.ppu_diff_reported = true;
        char buf[160];
        std::snprintf(buf, sizeof buf, "chan %d frame %llu x %d y %d: native %08x mGBA %08x", chan,
                      static_cast<unsigned long long>(c.st.frames), first % kWidth, first / kWidth, mine[first],
                      c.video[first]);
        status::push("gba_ppu_first_diff", buf);
    }
}

void quiet_log(mLogger*, int, mLogLevel, const char*, va_list) {}
mLogger g_logger = {quiet_log, nullptr};

bool drv_init(GBASIODriver*) { return true; }
void drv_reset(GBASIODriver* d) { reinterpret_cast<Driver*>(d)->owner->link = false; }
void drv_set_mode(GBASIODriver* d, GBASIOMode m) { reinterpret_cast<Driver*>(d)->owner->link = m == GBA_SIO_JOYBUS; }
bool drv_handles(GBASIODriver*, GBASIOMode m) { return m == GBA_SIO_JOYBUS; }
int drv_connected(GBASIODriver*) { return 1; }

Core* by_cpu(ARMCore* cpu) {
    for (Core& c : g_cores)
        if (c.core && c.core->cpu == cpu) return &c;
    return nullptr;
}

// HardReset is a stub under the HLE BIOS: the core keeps running. The port marks it
// and the run loop puts the core back to "no program" right after the SWI returns.
// the planted control (link_tests.py --minigame): FFCC_GBA_PLANT_NO_HARDRESET=1 leaves SWI
// 0x26 the HLE stub it is in mGBA (the client keeps running), so no manager image can boot.
bool hard_reset_modelled() {
    static const bool on = [] {
        const char* p = std::getenv("FFCC_GBA_PLANT_NO_HARDRESET");
        return !(p && *p && std::strcmp(p, "0") != 0);
    }();
    return on;
}
// With the BIOS the SWI runs the BIOS's own HardReset (mGBA raises the exception into the mapped
// BIOS): the core reboots into the BIOS and keeps running; only "a program runs" ends here.
void (*g_swi_hook)(int, uint32_t) = nullptr;
void note_swi(Core* c, uint32_t n) {
    if (g_swi_hook) g_swi_hook(int(c - g_cores), n);
    if (n != kSwiHardReset) return;
    if (c->bios_on) {
        c->program = false;
        ++c->st.hard_resets;
        c->st.hard_reset_at = c->st.frames * 280896ull +
                              uint64_t(uint8_t(c->core->rawRead8(c->core, 0x04000006, -1))) * 1232ull;
    } else if (hard_reset_modelled()) {
        c->hard_reset = true;
    }
}
void swi16(ARMCore* cpu, int imm) {
    Core* c = by_cpu(cpu);
    if (c) note_swi(c, uint32_t(imm));
    if (c) c->swi16(cpu, imm);
}
void swi32(ARMCore* cpu, int imm) {
    Core* c = by_cpu(cpu);
    if (c) note_swi(c, uint32_t(imm) >> 16);
    if (c) c->swi32(cpu, imm);
}

// The POSTFLG byte store: the BIOS's boot path
// stores the byte 1 to POSTFLG (0x04000300). mGBA (the [mgba] pin, src/gba/io.c) turns a byte store
// into a halfword I/O write and treats any POSTFLG write while POSTFLG is already set as a HALTCNT
// write: harmless at power-on (POSTFLG 0), but after a HardReset POSTFLG is still 1 and the core
// halts with IE = 0, forever. On the hardware a byte store to 0x04000300 reaches POSTFLG only, not
// HALTCNT at 0x301 (GBATEK; inferred, not measured on a GBA: the shipped game's minigame relies on
// it). So a byte store to POSTFLG from the BIOS sets POSTFLG (bit 0 of the byte, the high byte kept)
// and nothing else, as the oracle's tools/dolphin/patches/mgba-postflg.diff does; HALTCNT stores and
// stores from outside the BIOS go on as before; mGBA's files are untouched (the port's own wrap of
// the CPU's store8). FFCC_GBA_POSTFLG_FIX=0: mGBA's behaviour
// (the control: the core halts after a HardReset).
void (*g_store8)(ARMCore*, uint32_t, int8_t, int*) = nullptr;
void watch_hit(ARMCore* cpu, uint32_t a, uint32_t v, int size);   // the store watch (below)
bool postflg_fix() {
    static const bool on = [] { const char* p = std::getenv("FFCC_GBA_POSTFLG_FIX"); return !(p && *p == '0'); }();
    return on;
}
void store8(ARMCore* cpu, uint32_t address, int8_t value, int* cycles) {
    if (address == 0x04000300 && postflg_fix()) {
        GBA* gba = reinterpret_cast<GBA*>(cpu->master);
        if (gba->memory.activeRegion == GBA_REGION_BIOS) {
            // the oracle's behaviour exactly (tools/dolphin/patches/mgba-postflg.diff, 2609b-t3: POSTFLG
            // = its high byte kept | bit 0 of the byte), through mGBA's own store so the bus timing is
            // the same: with POSTFLG 0 during the store its halt case does nothing
            uint16_t& r = gba->memory.io[GBA_REG(POSTFLG)];
            const uint16_t old = r;
            r = 0;
            g_store8(cpu, address, value, cycles);
            r = uint16_t((old & 0xFF00) | (uint8_t(value) & 1));
            if (Core* c = by_cpu(cpu)) ++c->st.postflg_fixes;
            return;
        }
    }
    g_store8(cpu, address, value, cycles);
    watch_hit(cpu, address, uint8_t(value), 1);
}

// The BIOS's hand-over: with no program, the first jump out of the BIOS into EWRAM is the BIOS
// starting the program it took over the JOY bus (at 0x02000000, whose word it rewrote into `b 0xE0`:
// the design notes). From there a
// program runs; Stats.entry records where. (The CPU's region switch, mGBA's GBASetActiveRegion,
// called at every PC write; the port's wrap only looks.)
void (*g_set_region)(ARMCore*, uint32_t) = nullptr;
void set_region(ARMCore* cpu, uint32_t address) {
    const bool from_bios = reinterpret_cast<GBA*>(cpu->master)->memory.activeRegion == GBA_REGION_BIOS;
    g_set_region(cpu, address);
    if (from_bios && (address >> 24) == 0x02) {
        Core* c = by_cpu(cpu);
        if (c && c->bios_runs && !c->program) {
            c->program = true;
            c->st.entry = address;
            if (!c->expect.empty()) {   // the bytes the BIOS took, before the program runs
                const uint8_t* ew = reinterpret_cast<const uint8_t*>(reinterpret_cast<GBA*>(cpu->master)->memory.wram);
                long long diff = 0;
                for (size_t i = 4; ew && i < c->expect.size() && i < GBA_SIZE_EWRAM; ++i)
                    if ((i < 0xC4 || i >= 0xC8) && ew[i] != c->expect[i]) ++diff;
                c->st.handover_diff = ew ? diff : -1;
                c->expect.clear();
            }
            ++c->st.loads;
        }
    }
}

// The main loop's place in the frame (the cost model; FFCC_GBA_MEASURE_MAINLOOP=1):
// per core, GBA cycles from a frame's end (line 160, GBAFrameEnded) to the program's first IE <- 0
// store after it (the client's main loop: Link_ProcessRecv's `REG_IE = 0`, or Reply_Tick's
// Link_Write, its first link work after VBlankIntrWait) and to its first KEYINPUT load (Input_Update).
// Status gba_ml_{ie,key}_{n,min,p10,median,p90,max}, all cores pooled, refreshed every 60 frames.
struct MlMeasure {
    bool on = [] { const char* p = std::getenv("FFCC_GBA_MEASURE_MAINLOOP"); return p && *p == '1'; }();
    std::vector<int32_t> ie, key;
} g_ml;
struct MlCore { int32_t vblank = 0; bool arm_ie = false, arm_key = false; };
MlCore g_ml_core[kChans];
void (*g_store16)(ARMCore*, uint32_t, int16_t, int*) = nullptr;
uint32_t (*g_load16)(ARMCore*, uint32_t, int*) = nullptr;
int ml_chan(ARMCore* cpu) {
    Core* c = by_cpu(cpu);
    return c ? int(c - g_cores) : -1;
}
int32_t ml_now(ARMCore* cpu) { return mTimingCurrentTime(&reinterpret_cast<GBA*>(cpu->master)->timing); }
// A store watch (diagnosis; set_store_watch): every CPU or DMA store into [lo, hi) reported
// with the size and the CPU's PC (a DMA's: the code around its start).
uint32_t g_watch_lo = 0, g_watch_hi = 0;
void (*g_watch)(int, uint32_t, uint32_t, int, uint32_t) = nullptr;
void (*g_store32)(ARMCore*, uint32_t, int32_t, int*) = nullptr;
void watch_hit(ARMCore* cpu, uint32_t a, uint32_t v, int size) {
    if (g_watch && a >= g_watch_lo && a < g_watch_hi) g_watch(ml_chan(cpu), a, v, size, uint32_t(cpu->gprs[ARM_PC]));
}
void w_store32(ARMCore* cpu, uint32_t address, int32_t value, int* cycles) {
    g_store32(cpu, address, value, cycles);
    watch_hit(cpu, address, uint32_t(value), 4);
}
// STM's words (the watch; mGBA's GBAStoreMultiple's addressing), size reported as 8
uint32_t (*g_store_multiple)(ARMCore*, uint32_t, int, enum LSMDirection, int*) = nullptr;
uint32_t w_store_multiple(ARMCore* cpu, uint32_t base, int mask, enum LSMDirection dir, int* cycles) {
    uint32_t vals[16];
    for (int i = 0; i < 16; ++i) vals[i] = uint32_t(cpu->gprs[i]);
    const uint32_t r = g_store_multiple(cpu, base, mask, dir, cycles);
    uint32_t a = base;
    int n = 0;
    for (int i = 0; i < 16; ++i) n += mask >> i & 1;
    if (dir & LSM_D) a -= uint32_t(n * 4 - 4);
    if (dir & LSM_B) a += (dir & LSM_D) ? uint32_t(-4) : 4u;
    for (int i = 0; i < 16; ++i)
        if (mask >> i & 1) watch_hit(cpu, a & ~3u, vals[i], 8), a += 4;
    return r;
}
void ml_store16(ARMCore* cpu, uint32_t address, int16_t value, int* cycles) {
    g_store16(cpu, address, value, cycles);
    watch_hit(cpu, address, uint16_t(value), 2);
    if (!g_ml.on) return;
    if (address == 0x04000200 && value == 0) {
        const int k = ml_chan(cpu);
        if (k >= 0 && g_ml_core[k].arm_ie) {
            g_ml_core[k].arm_ie = false;
            g_ml.ie.push_back(ml_now(cpu) - g_ml_core[k].vblank);
        }
    }
}
// nw5b: the client's main-loop connection check (main.c AgbMain's `value =
// Link_IsConnected()`), each with the byte it read: the load of sLinkWork.connected (0x03000070) from
// Link_IsConnected (USA .text 0x02002594, 0xC bytes; mGBA's PC runs a Thumb fetch ahead) called from
// AgbMain (0x0200025C, 0x39C bytes; LR). The client's symbols at the pin (gba/config/GCCE01/cli).
void (*g_conn_read)(int chan, uint8_t value, uint32_t offset) = nullptr;
uint32_t (*g_load8)(ARMCore*, uint32_t, int*) = nullptr;
constexpr uint32_t kConnAddr = 0x03000070, kIsConnLo = 0x02002594, kIsConnHi = 0x020025A8;
constexpr uint32_t kAgbMainLo = 0x0200025C, kAgbMainHi = 0x0200025C + 0x39C;
uint32_t conn_load8(ARMCore* cpu, uint32_t address, int* cycles) {
    const uint32_t v = g_load8(cpu, address, cycles);
    if (address == kConnAddr && g_conn_read) {
        const uint32_t pc = uint32_t(cpu->gprs[ARM_PC]), lr = uint32_t(cpu->gprs[ARM_LR]) & ~1u;
        if (pc >= kIsConnLo && pc < kIsConnHi && lr >= kAgbMainLo && lr < kAgbMainHi) {
            const int k = ml_chan(cpu);
            g_conn_read(k, uint8_t(v), k >= 0 ? uint32_t(ml_now(cpu) - g_ml_core[k].vblank) : 0u);
        }
    }
    return v;
}
// the emulated program's KEYINPUT reads, each with the value it got
void (*g_key_read)(int chan, uint16_t value, uint32_t offset) = nullptr;
uint32_t ml_load16(ARMCore* cpu, uint32_t address, int* cycles) {
    if (address == 0x04000130 && g_klog_on) {   // the key log (above): every read, as the oracle's keysRead
        if (Core* c = by_cpu(cpu)) {
            const uint32_t clock = uint32_t(ml_now(cpu)), since = clock - uint32_t(c->run_begin_clock);
            const int64_t est = c->run_begin_cpu + int64_t(uint64_t(since) * 486000000ull / uint64_t(kGbaHz));
            klog(0xF2, int(c - g_cores), c->keys, 0, uint64_t(est), uint64_t(c->run_begin_cpu), since, clock);
        }
    }
    if (address == 0x04000130 && g_key_read) {
        const uint32_t v = g_load16(cpu, address, cycles);
        const int k = ml_chan(cpu);
        // the read's place in the frame: cycles since the last line 160's start (frame_end)
        g_key_read(k, uint16_t(v), k >= 0 ? uint32_t(ml_now(cpu) - g_ml_core[k].vblank) : 0u);
        if (!g_ml.on) return v;
        if (k >= 0 && g_ml_core[k].arm_key) {
            g_ml_core[k].arm_key = false;
            g_ml.key.push_back(ml_now(cpu) - g_ml_core[k].vblank);
        }
        return v;
    }
    if (!g_ml.on) return g_load16(cpu, address, cycles);
    if (address == 0x04000130) {
        const int k = ml_chan(cpu);
        if (k >= 0 && g_ml_core[k].arm_key) {
            g_ml_core[k].arm_key = false;
            g_ml.key.push_back(ml_now(cpu) - g_ml_core[k].vblank);
        }
    }
    return g_load16(cpu, address, cycles);
}
void ml_status(const char* name, std::vector<int32_t> v) {
    if (v.empty()) return;
    std::sort(v.begin(), v.end());
    char k[64];
    const auto put = [&](const char* what, long long x) {
        std::snprintf(k, sizeof k, "gba_ml_%s_%s", name, what);
        ffcc::status::set(k, x);
    };
    put("n", (long long)v.size());
    put("min", v.front());
    put("p10", v[v.size() / 10]);
    put("median", v[v.size() / 2]);
    put("p90", v[v.size() * 9 / 10]);
    put("max", v.back());
}

std::vector<uint8_t> g_bios;   // set_bios's copy (16 KiB)
bool runs(const Core& c) { return c.program || c.bios_runs; }

// The sync point. With the CPU halted (IntrWait), GBAProcessEvents keeps ticking events until an IRQ
// wakes it, which would run the core up to a frame past the sync point and leave a JOY command's IRQ
// unserviced for that long (measured: the client's JOY reset unanswered for > 800 us, halted with
// IF & IE = 0x81); earlyExit ends that loop at the sync point (as mGBA's own video and audio do).
void ev_cb(mTiming*, void* ctx, uint32_t) {
    Core* c = static_cast<Core*>(ctx);
    c->waiting = false;
    if (g_klog_on) c->halted_at_sync = static_cast<GBA*>(c->core->board)->cpu->halted != 0;
    if (g_early_exit) static_cast<GBA*>(c->core->board)->earlyExit = true;
}

void frame_end(void* ctx) {
    Core* c = static_cast<Core*>(ctx);
    c->st.frames++;
    if (g_ml.on || g_key_read) {   // the main loop's place in the frame: from here to its first link work / key read
        MlCore& m = g_ml_core[c - g_cores];
        m.vblank = mTimingCurrentTime(&static_cast<GBA*>(c->core->board)->timing);
        m.arm_ie = m.arm_key = true;
        if (g_ml.on && c->st.frames % 60 == 0) {
            ml_status("ie", g_ml.ie);
            ml_status("key", g_ml.key);
        }
    }
    c->fb_crc = doCrc32(c->video, sizeof c->video);
    ppu_compare(*c);
    // the panes show finished frames only; the native renderer's with FFCC_GBA_PPU=1
    const uint32_t* shown = c->ppu && ppu_mode() == PpuMode::Present ? c->ppu->frame() : c->video;
    std::memcpy(c->done, shown, sizeof c->done);
    if (shown != c->video) status::count("gba_ppu_presented", "frames");
    c->done_frame = c->st.frames;
    if (g_frame_hook) g_frame_hook(int(c - g_cores), c->done_frame, c->done);
    // the audio buffer is read by the stream (av_post), as the oracle's is; here only the m4a capture
    // (both m4a records, audio.h; read through core.h, which is this core while it runs emulated)
    if (audio::m4a_wanted())
        audio::m4a_frame(int(c - g_cores), uint32_t(c->core->frameCounter(c->core)), false, 0x03003300);
}

// GBA sound (audio.h): the buffer read out in Dolphin's reads (512 s16 = 256 stereo frames),
// each tagged with the core's frame counter now.
constexpr size_t kAudioBufferSize = 512;   // Dolphin's AUDIO_BUFFER_SIZE (HW/GBACore.cpp)
void read_audio(Core& c) {
    mAudioBuffer* ab = c.core->getAudioBuffer(c.core);
    int16_t buf[kAudioBufferSize];
    const uint32_t frame = uint32_t(c.core->frameCounter(c.core));
    for (;;) {
        const size_t n = mAudioBufferRead(ab, buf, kAudioBufferSize / 2);
        if (n == 0) break;
        audio::post(int(&c - g_cores), frame, buf, n);
    }
}
void av_post(mAVStream* s, mAudioBuffer*) { read_audio(*reinterpret_cast<AvStream*>(s)->owner); }
void av_rate(mAVStream* s, unsigned rate) {
    Core& c = *reinterpret_cast<AvStream*>(s)->owner;
    read_audio(c);
    audio::rate(int(&c - g_cores), rate);
}

void to_no_program(Core& c) {
    c.program = false;
    c.link = false;
    c.hard_reset = false;
    c.debt = 0;
    c.rem = 0;
}

// Run `cycles` GBA cycles (minus what an earlier run overshot), stopping early at a HardReset.
void run_cycles(Core& c, uint64_t cycles) {
    if (c.debt > 0) {
        const uint64_t d = uint64_t(c.debt);
        if (d >= cycles) {
            c.debt -= int64_t(cycles);
            return;
        }
        cycles -= d;
        c.debt = 0;
    }
    mTiming* t = c.core->timing;
    g_running = &c;
    while (cycles > 0 && runs(c)) {
        const int32_t chunk = cycles > 0x10000000 ? 0x10000000 : int32_t(cycles);
        const int32_t begin = mTimingCurrentTime(t);
        mTimingSchedule(t, &c.ev, chunk);
        c.waiting = true;
        while (c.waiting && !c.hard_reset) c.core->runLoop(c.core);
        if (c.waiting) mTimingDeschedule(t, &c.ev);
        const int32_t ran = mTimingCurrentTime(t) - begin;
        c.st.cycles += uint64_t(ran);
        if (c.hard_reset) {
            ++c.st.hard_resets;
            to_no_program(c);
            break;
        }
        cycles -= uint64_t(chunk);
        if (ran > chunk) {   // overshoot: carried as time already run
            const uint64_t over = uint64_t(ran - chunk);
            if (over > cycles) {
                c.debt = int64_t(over - cycles);
                cycles = 0;
            } else {
                cycles -= over;
            }
        }
    }
    g_running = nullptr;
}

Core* get(int chan) { return chan >= 0 && chan < kChans && g_cores[chan].core ? &g_cores[chan] : nullptr; }

}  // namespace

void create(int chan) {
    if (chan < 0 || chan >= kChans || g_cores[chan].core) return;
    Core& c = g_cores[chan];
    mLogSetDefaultLogger(&g_logger);
    c.core = mCoreCreate(mPLATFORM_GBA);
    c.core->init(c.core);
    mCoreInitConfig(c.core, nullptr);
    // useBios stays 0 even with the BIOS: set, mGBA would look for a BIOS file in its config
    // directory (%APPDATA%) on reset; the port hands it the checked image itself (loadBIOS below)
    mCoreConfigSetIntValue(&c.core->config, "useBios", 0);
    mCoreConfigSetIntValue(&c.core->config, "skipBios", 1);   // a loaded program starts as the BIOS leaves it
    const char* idle = std::getenv("FFCC_GBA_IDLE_OPT");   // a diagnostic override; default the oracle's
    mCoreConfigSetValue(&c.core->config, "idleOptimization", idle ? idle : "detect");   //
    // mGBA's loadConfig sets the master volume from opts.volume, which only mCoreLoadConfig fills
    // from the config: left unset it is 0 and every sample silent. Full volume
    // (GBA_AUDIO_VOLUME_MAX), what Dolphin's cores keep (they never call loadConfig).
    c.core->opts.volume = 0x100;
    c.core->loadConfig(c.core, &c.core->config);
    if (!g_bios.empty()) {   // the user's BIOS (checked by the caller), mGBA keeps its own copy
        c.bios_on = c.core->loadBIOS(c.core, VFileMemChunk(g_bios.data(), g_bios.size()), 0);
        c.st.bios = c.bios_on;
        c.st.handover_diff = -1;
    }
    c.drv.owner = &c;
    c.drv.d.init = drv_init;
    c.drv.d.reset = drv_reset;
    c.drv.d.setMode = drv_set_mode;
    c.drv.d.handlesMode = drv_handles;
    c.drv.d.connectedDevices = drv_connected;
    GBASIOSetDriver(&static_cast<GBA*>(c.core->board)->sio, &c.drv.d);
    c.core->setVideoBuffer(c.core, reinterpret_cast<mColor*>(c.video), kWidth);
    // GBA sound (audio.h): the oracle's buffer size and stream, before the reset as Dolphin's
    c.core->setAudioBufferSize(c.core, kAudioBufferSize);
    c.av.owner = &c;
    c.av.s.audioRateChanged = av_rate;
    c.av.s.postAudioBuffer = av_post;
    c.core->setAVStream(c.core, &c.av.s);
    if (audio::core_volume() >= 0) static_cast<GBA*>(c.core->board)->audio.masterVolume = audio::core_volume();
    mCoreCallbacks cb{};
    cb.context = &c;
    cb.videoFrameEnded = frame_end;
    c.core->addCoreCallbacks(c.core, &cb);
    ARMCore* cpu = static_cast<ARMCore*>(c.core->cpu);
    c.swi16 = cpu->irqh.swi16;
    c.swi32 = cpu->irqh.swi32;
    cpu->irqh.swi16 = swi16;
    cpu->irqh.swi32 = swi32;
    if (!g_store8) g_store8 = cpu->memory.store8;   // the same GBAStore8 in every core
    cpu->memory.store8 = store8;                     // the POSTFLG fix
    if (g_ml.on || g_watch || g_key_read || g_klog_on) {   // the main loop's place in the frame, the store watch, the key log, the
        if (!g_store16) g_store16 = cpu->memory.store16;
        if (!g_load16) g_load16 = cpu->memory.load16;
        if (!g_store32) g_store32 = cpu->memory.store32;
        cpu->memory.store16 = ml_store16;
        cpu->memory.store32 = w_store32;
        if (g_watch) {
            if (!g_store_multiple) g_store_multiple = cpu->memory.storeMultiple;
            cpu->memory.storeMultiple = w_store_multiple;
        }
        if (g_ml.on || g_key_read || g_klog_on) cpu->memory.load16 = ml_load16;
    }
    if (g_conn_read) {   // the client's main-loop connection check
        if (!g_load8) g_load8 = cpu->memory.load8;
        cpu->memory.load8 = conn_load8;
    }
    if (c.bios_on) {   // the BIOS's hand-over (only a core with the BIOS has one)
        if (!g_set_region) g_set_region = cpu->memory.setActiveRegion;
        cpu->memory.setActiveRegion = set_region;
    }
    c.ev.context = &c;
    c.ev.name = "ffcc sync";
    c.ev.callback = ev_cb;
    c.ev.priority = 0x80;
    to_no_program(c);
}

bool exists(int chan) { return get(chan) != nullptr; }
bool has_program(int chan) { Core* c = get(chan); return c && c->program; }
bool link_enabled(int chan) { Core* c = get(chan); return c && runs(*c) && c->link; }

bool set_bios(const uint8_t* data, size_t size) {
    if (!data || size == 0) {
        g_bios.clear();
        return true;
    }
    if (size != 0x4000) return false;
    g_bios.assign(data, data + size);
    return true;
}
bool bios() { return !g_bios.empty(); }

void expect_image(int chan, const uint8_t* image, size_t size) {
    if (Core* c = get(chan)) {
        c->expect.assign(image, image + size);
        c->st.handover_diff = -1;
    }
}

bool power_on(int chan, int64_t tick) {
    create(chan);
    Core* c = get(chan);
    if (!c || !c->bios_on) return false;
    c->core->reset(c->core);   // no program loaded: mGBA runs the mapped BIOS from 0 (no skip)
    c->core->setKeys(c->core, c->keys);
    to_no_program(*c);
    c->bios_runs = true;
    c->t = tick;
    c->t_cpu = tick * 12;
    c->rem_cpu = 0;
    return true;
}

bool load(int chan, const uint8_t* image, size_t size, uint32_t entry, int64_t tick, bool joy_mode) {
    create(chan);
    Core* c = get(chan);
    if (!c || !image || size == 0 || size > 0x40000) return false;
    c->image.assign(image, image + size);
    c->image.resize((size + 7) & ~size_t(7), 0);
    VFile* vf = VFileMemChunk(c->image.data(), c->image.size());   // mGBA keeps (and later closes) its own copy
    if (!vf || !c->core->loadROM(c->core, vf)) return false;
    c->core->reset(c->core);   // skipBios: mGBA starts a multiboot image at 0x020000C0
    ppu_attach(*c);
    GBA* gba = static_cast<GBA*>(c->core->board);
    if (entry != 0x020000C0) ffcc_gba_write_pc(gba->cpu, entry);
    c->core->setKeys(c->core, c->keys);
    to_no_program(*c);
    if (joy_mode) {   // the BIOS's JOY-bus hand-over (measured on the real BIOS, the design notes)
        GBAIOWrite(gba, GBA_REG_RCNT, 0xC000);   // -> GBASIOWriteRCNT -> drv_set_mode(JOYBUS)
        // JOYCNT 0x0040 (the JOY interrupt on), JOYSTAT 0: as the BIOS leaves them (measured
        // at the real BIOS's hand-over; the disc's client clears JOYCNT at once either way)
        gba->memory.io[GBA_REG(JOYCNT)] = 0x0040;
        gba->memory.io[GBA_REG(JOYSTAT)] = 0;
    }
    c->program = true;
    c->bios_runs = c->bios_on;   // with the BIOS the core runs on after a HardReset (its reboot)
    c->t = tick;
    c->t_cpu = tick * 12;
    c->rem_cpu = 0;
    ++c->st.loads;
    c->st.entry = entry;
    return true;
}

void unload(int chan) {
    if (Core* c = get(chan)) to_no_program(*c);
}

#ifdef FFCC_GBA_BACKENDS
// port/gba/backend.cpp: a program the BIOS handed over runs natively from here; the core
// stops (no program, the BIOS not running: time just passes) until the next power_on() or load()
void stop(int chan) {
    if (Core* c = get(chan)) {
        to_no_program(*c);
        c->bios_runs = false;
    }
}

// Where the core's video timing is: VCOUNT, and the cycles until its next video event (HBlank's start
// in HDraw, the next line's start in HBlank), which native.h's set_load_phase takes as a line position
bool video_phase(int chan, uint32_t* vcount, uint32_t* until, bool* in_hblank) {
    Core* c = get(chan);
    if (!c) return false;
    GBA* gba = static_cast<GBA*>(c->core->board);
    *vcount = uint32_t(gba->video.vcount);
    *until = uint32_t(mTimingUntil(&gba->timing, &gba->video.event));
    *in_hblank = (gba->memory.io[GBA_REG(DISPSTAT)] & 2) != 0;
    return true;
}
#endif

void sync(int chan, int64_t tick) {
    Core* c = get(chan);
    if (!c || tick <= c->t) return;
    if (!runs(*c)) {   // no program and no BIOS: nothing runs "in the BIOS", the time just passes
        c->t = tick;
        return;
    }
    const uint64_t num = uint64_t(tick - c->t) * uint64_t(kGbaHz) + c->rem;
    c->rem = num % uint64_t(kTimebaseHz);
    c->t = tick;
    if (c->t_cpu < tick * 12) c->t_cpu = tick * 12;
    run_cycles(*c, num / uint64_t(kTimebaseHz));
}

int64_t sync_cpu(int chan, int64_t cpu) {
    Core* c = get(chan);
    if (!c) return 0;
    if (cpu <= c->t_cpu) return c->t_cpu;
    constexpr uint64_t kGcHz = 486000000;
    if (!runs(*c)) {
        c->t_cpu = cpu;
        c->t = cpu / 12;
        return c->t_cpu;
    }
    mTiming* tm = c->core->timing;
    g_running = c;
    const int32_t cycles = int32_t(uint64_t(cpu - c->t_cpu) * uint64_t(kGbaHz) / kGcHz);
    const int32_t begin = mTimingCurrentTime(tm);
    c->run_begin_clock = begin;   // the key log's
    c->run_begin_cpu = c->t_cpu;
    c->halted_at_sync = false;
    mTimingSchedule(tm, &c->ev, cycles);
    c->waiting = true;
    while (c->waiting && !c->hard_reset) c->core->runLoop(c->core);
    if (c->waiting) mTimingDeschedule(tm, &c->ev);
    const int32_t ran = mTimingCurrentTime(tm) - begin;
    g_running = nullptr;
    c->st.cycles += uint64_t(ran);
    const uint64_t d = uint64_t(ran) * kGcHz + c->rem_cpu;
    c->t_cpu += int64_t(d / uint64_t(kGbaHz));
    c->rem_cpu = d % uint64_t(kGbaHz);
    c->t = c->t_cpu / 12;
    if (g_klog_on) {
        const bool halted = static_cast<GBA*>(c->core->board)->cpu->halted != 0;
        klog(0xF5, chan, uint16_t(0 | ((c->halted_at_sync ? 1 : 0) | (halted ? 4 : 0)) << 8), uint32_t(cycles),
             uint64_t(cpu), uint64_t(c->t_cpu), uint32_t(ran - cycles), uint32_t(begin + ran));
    }
    if (c->hard_reset) {
        ++c->st.hard_resets;
        to_no_program(*c);
    }
    return c->t_cpu;
}

int64_t clock_cpu(int chan) {
    Core* c = get(chan);
    return c ? c->t_cpu : 0;
}

void set_early_exit(bool on) { g_early_exit = on; }

// Dolphin's GBA core (HW/GBACore.cpp, read to learn) has an mCoreSync with no audio or video wait:
// mCoreSyncProduceAudio then returns false at every audio sample (every 1,024 cycles), which sets
// earlyExit, so a halted core leaves GBAProcessEvents at the next sample (SI log v4: 99.8 % of halted
// runs return still halted, median ~810-910 cycles past the target, the design notes).
void use_dolphin_sync(int chan) {
    Core* c = get(chan);
    if (!c || c->sync_on) return;
    MutexInit(&c->sync.videoFrameMutex);
    ConditionInit(&c->sync.videoFrameAvailableCond);
    ConditionInit(&c->sync.videoFrameRequiredCond);
    ConditionInit(&c->sync.audioRequiredCond);
    MutexInit(&c->sync.audioBufferMutex);
    c->core->setSync(c->core, &c->sync);
    c->sync_on = true;
}

int joy(int chan, int cmd, uint8_t data[5], int64_t tick) {
    Core* c = get(chan);
    if (!c) return 0;
    sync(chan, tick);
    uint8_t sent[4];
    std::memcpy(sent, data, 4);
    const int n = !runs(*c) || !c->link ? 0 : GBASIOJOYSendCommand(&c->drv.d, static_cast<GBASIOJOYCommand>(cmd), data);
    // the wire log (trace v2 gba_diag): command, a write's data, response length, response
    const uint8_t cb = uint8_t(cmd), len = uint8_t(n < 0 ? 0 : n > 5 ? 5 : n);
    c->wire_crc = crc32(c->wire_crc, &cb, 1);
    if (cmd == kJoyWrite) c->wire_crc = crc32(c->wire_crc, sent, 4);
    c->wire_crc = crc32(c->wire_crc, &len, 1);
    if (len) c->wire_crc = crc32(c->wire_crc, data, len);
    ++c->wire_count;
    return n;
}

Diag diag(int chan) {
    Core* c = get(chan);
    if (!c) return {};
    const GBA* gba = static_cast<GBA*>(c->core->board);
    const uint16_t* io = gba->memory.io;
    Diag d{};
    d.frames = c->core->frameCounter(c->core);
    d.fb_crc = c->fb_crc;
    d.joycnt = io[GBA_REG(JOYCNT)];
    d.joystat = io[GBA_REG(JOYSTAT)];
    d.joy_recv = io[GBA_REG(JOY_RECV_LO)] | uint32_t(io[GBA_REG(JOY_RECV_HI)]) << 16;
    d.joy_trans = io[GBA_REG(JOY_TRANS_LO)] | uint32_t(io[GBA_REG(JOY_TRANS_HI)]) << 16;
    d.keys = c->keys;
    d.wire_count = c->wire_count;
    d.wire_crc = c->wire_count ? c->wire_crc : 0;
    return d;
}

void set_keys(int chan, uint16_t keys) {
    if (Core* c = get(chan)) {
        if (g_klog_on && keys != c->keys)   // the key log's 0xF3
            klog(0xF3, chan, keys, c->keys, 0, uint64_t(c->t_cpu), 0,
                 uint32_t(mTimingCurrentTime(c->core->timing)));
        c->keys = keys;
        c->core->setKeys(c->core, keys);
    }
}

bool memory_view(int chan, MemView* out) {
    Core* c = get(chan);
    if (!c || !out) return false;
    GBA* gba = static_cast<GBA*>(c->core->board);
    out->ewram = reinterpret_cast<const uint8_t*>(gba->memory.wram);
    out->iwram = reinterpret_cast<const uint8_t*>(gba->memory.iwram);
    out->vram = reinterpret_cast<const uint8_t*>(gba->video.vram);
    out->pltt = reinterpret_cast<const uint8_t*>(gba->video.palette);
    out->oam = reinterpret_cast<const uint8_t*>(gba->video.oam.raw);
    out->io = reinterpret_cast<const uint8_t*>(gba->memory.io);
    return true;
}

uint8_t read8(int chan, uint32_t addr) {
    Core* c = get(chan);
    return c ? uint8_t(c->core->rawRead8(c->core, addr, -1)) : 0;
}
uint32_t read32(int chan, uint32_t addr) {
    Core* c = get(chan);
    return c ? uint32_t(c->core->rawRead32(c->core, addr, -1)) : 0;
}

uint32_t crc(int chan, Region r) {
    Core* c = get(chan);
    if (!c) return 0;
    GBA* gba = static_cast<GBA*>(c->core->board);
    switch (r) {
    case Region::Ewram: return doCrc32(gba->memory.wram, GBA_SIZE_EWRAM);
    case Region::Iwram: return doCrc32(gba->memory.iwram, GBA_SIZE_IWRAM);
    case Region::Vram: return doCrc32(gba->video.vram, GBA_SIZE_VRAM);
    case Region::Io: return doCrc32(gba->memory.io, sizeof gba->memory.io);
    case Region::Joy: {   // trace v2's joy_crc (core.h)
        const uint16_t* io = gba->memory.io;
        const uint16_t regs[6] = {io[GBA_REG(JOYCNT)],      io[GBA_REG(JOYSTAT)],      io[GBA_REG(JOY_RECV_LO)],
                                  io[GBA_REG(JOY_RECV_HI)], io[GBA_REG(JOY_TRANS_LO)], io[GBA_REG(JOY_TRANS_HI)]};
        uint8_t le[12];
        for (int k = 0; k < 6; ++k) le[2 * k] = uint8_t(regs[k]), le[2 * k + 1] = uint8_t(regs[k] >> 8);
        return doCrc32(le, sizeof le);
    }
    }
    return 0;
}

uint64_t state_hash(int chan) {
    Core* c = get(chan);
    if (!c) return 0;
    GBA* gba = static_cast<GBA*>(c->core->board);
    uint64_t h = 0xCBF29CE484222325ull;
    auto fnv = [&h](const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001B3ull;
    };
    fnv(gba->memory.wram, GBA_SIZE_EWRAM);
    fnv(gba->memory.iwram, GBA_SIZE_IWRAM);
    fnv(gba->video.vram, GBA_SIZE_VRAM);
    fnv(gba->memory.io, sizeof gba->memory.io);
    fnv(gba->cpu->gprs, sizeof gba->cpu->gprs);
    return h;
}

Stats stats(int chan) {
    Core* c = get(chan);
    if (!c) return {};
    Stats s = c->st;
    s.synced_tick = c->t;
    const ARMCore* cpu = static_cast<GBA*>(c->core->board)->cpu;
    s.pc = uint32_t(cpu->gprs[ARM_PC]);
    s.cpsr = cpu->cpsr.packed;
    s.halted = cpu->halted != 0;
    s.volume = static_cast<GBA*>(c->core->board)->audio.masterVolume;
    return s;
}

const uint32_t* framebuffer(int chan) {
    Core* c = get(chan);
    return c ? c->video : nullptr;
}

const uint32_t* finished_frame(int chan, uint64_t* frame) {
    Core* c = get(chan);
    if (frame) *frame = c ? c->done_frame : 0;
    return c ? c->done : nullptr;
}

void set_frame_hook(void (*hook)(int chan, uint64_t frame, const uint32_t* fb)) { g_frame_hook = hook; }
void set_swi_hook(void (*hook)(int chan, uint32_t swi)) { g_swi_hook = hook; }
// before the first create(): every KEYINPUT read of the program (16-bit: the decomp's REG_KEYINPUT) goes
// to `fn` with the value read (the key replay log)
void set_key_read_hook(void (*fn)(int chan, uint16_t value, uint32_t offset)) { g_key_read = fn; }
void set_conn_read_hook(void (*fn)(int chan, uint8_t value, uint32_t offset)) { g_conn_read = fn; }
// before the first create(): halfword and word stores (CPU and DMA) into [lo, hi) go to `fn`
void set_store_watch(uint32_t lo, uint32_t hi, void (*fn)(int chan, uint32_t addr, uint32_t value, int size, uint32_t pc)) {
    g_watch_lo = lo;
    g_watch_hi = hi;
    g_watch = fn;
}

#ifndef FFCC_GBA_BACKENDS
// core.cpp alone (test harnesses without port/gba/backend.cpp): emulated cores only, so no native
// client for the probe (core.h snapshot_field)
void snapshot_field(uint32_t, int64_t) {}
#endif

}  // namespace ffcc::gba(::emu)
