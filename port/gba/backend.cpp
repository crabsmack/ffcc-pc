// port/gba/backend.cpp: core.h over its two backends: the emulated cores
// (port/gba/core.cpp, namespace emu: mGBA, the oracle) and the native GBA (port/gba/native/: the
// decomp's GBA programs compiled for the port). load() picks the backend for the program the image
// is (set_backend, FFCC_GBA_NATIVE); every other call goes to the channel's current backend. The
// emulated path is unchanged when every program is set to emulated (the default).
#include "core.h"

#include "../debug/crc32.h"
#include "audio.h"
#include "native/native.h"
#include "../status.h"
#include "../p6/rb_section.h"
#include "../p6/rb.h"   // port_rb_perturb (the probe; 0 unless FFCC_RB_PROBE's perturb mode runs)

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
namespace ffcc::runtime {
long long current_row();   // port/runtime/runtime.cpp: the row whose frame runs (-1 before row 0)
}

namespace ffcc::gba {

namespace emu {   // port/gba/core.cpp
bool memory_view(int chan, MemView* out);
bool set_bios(const uint8_t* data, size_t size);
bool bios();
bool power_on(int chan, int64_t tick);
void set_swi_hook(void (*hook)(int chan, uint32_t swi));
void set_store_watch(uint32_t lo, uint32_t hi, void (*fn)(int chan, uint32_t addr, uint32_t value, int size, uint32_t pc));
void set_key_read_hook(void (*fn)(int chan, uint16_t value, uint32_t offset));
void set_conn_read_hook(void (*fn)(int chan, uint8_t value, uint32_t offset));
void create(int chan);
bool exists(int chan);
bool has_program(int chan);
bool link_enabled(int chan);
bool load(int chan, const uint8_t* image, size_t size, uint32_t entry, int64_t tick, bool joy_mode);
void unload(int chan);
void sync(int chan, int64_t tick);
int64_t sync_cpu(int chan, int64_t cpu);
int64_t clock_cpu(int chan);
void set_early_exit(bool on);
void use_dolphin_sync(int chan);
int joy(int chan, int cmd, uint8_t data[5], int64_t tick);
void set_keys(int chan, uint16_t keys);
uint8_t read8(int chan, uint32_t addr);
uint32_t read32(int chan, uint32_t addr);
uint32_t crc(int chan, Region r);
uint64_t state_hash(int chan);
Stats stats(int chan);
Diag diag(int chan);
const uint32_t* framebuffer(int chan);
const uint32_t* finished_frame(int chan, uint64_t* frame);
void set_frame_hook(void (*hook)(int chan, uint64_t frame, const uint32_t* fb));
void stop(int chan);
bool video_phase(int chan, uint32_t* vcount, uint32_t* until, bool* in_hblank);
void expect_image(int chan, const uint8_t* image, size_t size);   // the bytes at the hand-over
}  // namespace emu

namespace {

namespace nat = native;

// the breakdown: the time the game thread spends running the native clients (nat::sync, nat::joy),
// summed; port/p6/state.cpp reads it per field to split a field's time between the clients and the rest. Off
// unless the snapshot table turns it on (set_run_timing): measurement only, no state reads it
double qpc_us();
bool g_run_timing = false;
double g_run_us = 0;
struct RunTimer {
    double t0 = g_run_timing ? qpc_us() : 0;
    ~RunTimer() {
        if (g_run_timing) g_run_us += qpc_us() - t0;
    }
};

Backend g_backend[2] = {Backend::Emulated, Backend::Emulated};
bool g_env_read = false;

struct Chan {
    nat::Instance* in = nullptr;
    bool active = false;                    // the loaded program runs natively
    uint16_t keys = 0;
    uint32_t wire_count = 0, wire_crc = 0;  // the wire log (Diag), as core.cpp keeps it
    int64_t t_cpu = 0;                      // sync_cpu's clock
    // the lockstep
    uint32_t frames = 0;                    // hardware frame boundaries (line 160) since the last load
    uint32_t iters = 0;                     // the program's own frames: VBlankIntrWait entries since the load
    uint8_t loads = 0;
    std::vector<uint8_t> prev;              // the globals at the last recorded boundary
    bool full = true;                       // the next record writes every global
    int pad_late_n = 0;                     // planted: key changes seen
    bool pad_held = false;                  // planted: a key change held back one frame
    uint16_t pad_keys = 0;
    int ack_n = 0;                          // planted: LINK_ACK words read
    // the BIOS route: the emulated core's program starts seen so far (its Stats.loads: the
    // BIOS's hand-overs and emu::load's), and how many of the hand-overs were taken natively
    uint64_t emu_loads = 0;
    uint64_t handovers = 0;
    // the lockstep's: the program the emulated core runs (from the image it loaded or its
    // BIOS handed over), and the program of the channel's last record (-1 none yet)
    nat::Program emu_prog = nat::Program::None;
    int ls_prog = -2;
    // the native instance exists (ensure_instance made it). In the bookkeeping section, so a
    // restore to a state from before the instance was made takes the instance back (rb_backend_restore): the
    // replay makes it again as the first run did. Kept, the replay loaded its program a second time into the old
    // instance (Stats.loads 2, the DMA count doubled: a peer that re-ran the client's start and one that did not
    // differed in every client's state from boot tick 2)
    uint8_t made = 0;
};
Chan g_chan[kChans];
void (*g_user_frame_hook)(int, uint64_t, const uint32_t*) = nullptr;
// the probe runs a client alone past now and restores it: its frames then are not the run's (the
// lockstep's counters and records, the panes' frame hook skip them)
bool g_in_scribble = false;

// ---- the lockstep's records (core.h; formats: tools/port/gba_lockstep.py) -----------------------
struct Lockstep {
    bool tried = false;
    FILE* joy = nullptr;
    FILE* state = nullptr;
    std::vector<uint32_t> sym;   // per global: GBA address, length, native address (triples)
    // the client's globals first, then the minigame's: each program's index range, and every
    // global's offset in a channel's copy of the last record
    uint32_t first[2] = {0, 0}, count[2] = {0, 0};
    std::vector<uint32_t> off;
    int plant_ack = 0, plant_pad = 0;
    // FFCC_GBA_MAINLOOP_REPLAY (comparison runs): per channel and load, the emulated client's
    // main-loop iteration ends in hardware frames (native.h set_mainloop_replay)
    std::vector<uint32_t> ml[kChans][256];
    // mainloop.bin v2's pass records (the minigame: native.h set_pass_replay) and the counter's address
    std::vector<uint32_t> mlp[kChans][256];
    uint32_t ml_pass_counter = 0;
    // DIR/keys.bin, the program's KEYINPUT reads ("FFCGBAKY", u32 3, then per
    // read u8 chan (| 0x80: a native run's), u8 load, u16 value, u32 its main-loop iteration, u32 its
    // cycles after line 160's start, u32 its frame since the load); FFCC_GBA_KEYREAD_REPLAY=FILE
    // replays an emulated run's in a native run, per channel and load (the client's by iteration, the
    // minigame's by frame: native.h set_key_replay)
    FILE* keys = nullptr;
    std::vector<uint32_t> kr_it[kChans][256];
    std::vector<uint16_t> kr_v[kChans][256];
    std::vector<uint32_t> kr_off[kChans][256];
    std::vector<uint32_t> kr_fr[kChans][256];
    // nw5b: DIR/conn.bin, the client's main-loop connection checks (main.c AgbMain's
    // Link_IsConnected) on the emulated core ("FFCGBACN", u32 1, then per check u8 chan, u8 load, u16
    // the byte read, u32 its main-loop iteration, u32 its cycles after line 160's start, u32 its frame
    // since the load); FFCC_GBA_CONN_REPLAY=FILE gives a native run the emulated run's, per channel and
    // load, by iteration (native.h set_conn_replay)
    FILE* conn = nullptr;
    std::vector<uint32_t> cr_it[kChans][256];
    std::vector<uint8_t> cr_v[kChans][256];
} g_ls;

void emu_key_read(int chan, uint16_t value, uint32_t offset);
void emu_conn_read(int chan, uint8_t value, uint32_t offset);

// The store watch (diagnosis; FFCC_GBA_WATCH=LO-HI, hex GBA addresses, with FFCC_GBA_LOCKSTEP=DIR):
// every halfword/word store into [LO, HI) on either backend, one line in DIR/watch.txt: side, chan,
// the channel's main-loop iteration, row, address, value, size, and the writer (mGBA: the CPU's PC;
// natively "dma" or "cpu")
FILE* g_watch_file = nullptr;
int32_t row_now();
void watch_line(const char* side, int chan, uint32_t addr, uint32_t value, int size, const char* who)
{
    if (!g_watch_file || chan < 0 || chan >= kChans) return;
    // ... and the hardware frames since the load (m4a_tests.py groups the PSG stores by frame)
    std::fprintf(g_watch_file, "%s %d %u %d %08X %08X %d %s %u\n", side, chan, g_chan[chan].iters, row_now(), addr, value,
                 size, who, g_chan[chan].frames);
    std::fflush(g_watch_file);   // the run may end by a quick exit (FFCC_GBA_EARLY_EXIT)
}
void emu_watch(int chan, uint32_t addr, uint32_t value, int size, uint32_t pc)
{
    char who[16];
    std::snprintf(who, sizeof who, "%08X", pc);
    watch_line("emu", chan, addr, value, size, who);
}
void nat_watch(nat::Instance* in, uint32_t addr, uint32_t value, int size, bool dma)
{
    for (int c = 0; c < kChans; ++c)
        if (g_chan[c].in == in) watch_line("nat", c, addr, value, size, dma ? "dma" : "cpu");
}

void mainloop_replay_open()
{
    const char* p = std::getenv("FFCC_GBA_MAINLOOP_REPLAY");
    if (!p || !*p)
        return;
    FILE* f = std::fopen(p, "rb");
    if (f) std::setvbuf(f, nullptr, _IOFBF, 1u << 20);   // big reads at low I/O priority (tools/port/lowio_scan.py)
    uint8_t h[16];
    if (!f || std::fread(h, 1, 16, f) != 16 || std::memcmp(h, "FFCGBAML", 8) != 0) {
        ffcc::status::set("gba_mainloop_replay_error", "cannot read FFCC_GBA_MAINLOOP_REPLAY");
        if (f) std::fclose(f);
        return;
    }
    uint32_t version = 0;
    std::memcpy(&version, h + 8, 4);
    if (version >= 2) {   // v2: the pass counter's GBA address after the header
        uint8_t a[4];
        if (std::fread(a, 1, 4, f) == 4) std::memcpy(&g_ls.ml_pass_counter, a, 4);
    }
    uint8_t r[12];
    long long n = 0;
    while (std::fread(r, 1, 12, f) == 12) {
        const int chan = r[0], load = r[1];
        uint32_t it, fr;
        std::memcpy(&it, r + 4, 4);
        std::memcpy(&fr, r + 8, 4);
        if (chan >= kChans) continue;
        auto& v = r[2] == 1 ? g_ls.mlp[chan][load] : g_ls.ml[chan][load];   // r[2] 1: a pass end
        if (v.size() <= it) v.resize(size_t(it) + 1, 0);
        v[it] = fr;
        ++n;
    }
    std::fclose(f);
    ffcc::status::set("gba_mainloop_replay", n);
}

constexpr uint32_t kWorkspace = 0x02034000, kWorkspaceEnd = 0x02040000;   // the download workspace (USA xfer.h)
constexpr uint32_t kIoWords = 0x20C / 2;   // the I/O page recorded: DISPCNT .. IME

int env_int(const char* name)
{
    const char* v = std::getenv(name);
    return v && *v ? std::atoi(v) : 0;
}

void lockstep_open()
{
    if (g_ls.tried)
        return;
    g_ls.tried = true;
    g_ls.plant_ack = env_int("FFCC_GBA_PLANT_ACK_BYTE");
    g_ls.plant_pad = env_int("FFCC_GBA_PLANT_PAD_LATE");
    mainloop_replay_open();
    if (const char* p = std::getenv("FFCC_GBA_KEYREAD_REPLAY"); p && *p) {   // the emulated run's key reads
        FILE* f = std::fopen(p, "rb");
        if (f) std::setvbuf(f, nullptr, _IOFBF, 1u << 20);   // big reads at low I/O priority (tools/port/lowio_scan.py)
        uint8_t h[12];
        long long n = 0;
        if (f && std::fread(h, 1, 12, f) == 12 && std::memcmp(h, "FFCGBAKY", 8) == 0 && h[8] == 3) {
            uint8_t r[16];
            while (std::fread(r, 1, 16, f) == 16) {
                if (r[0] >= kChans) continue;
                uint16_t v;
                uint32_t it, off, fr;
                std::memcpy(&v, r + 2, 2);
                std::memcpy(&it, r + 4, 4);
                std::memcpy(&off, r + 8, 4);
                std::memcpy(&fr, r + 12, 4);
                g_ls.kr_fr[r[0]][r[1]].push_back(fr);
                g_ls.kr_it[r[0]][r[1]].push_back(it);
                g_ls.kr_v[r[0]][r[1]].push_back(v);
                g_ls.kr_off[r[0]][r[1]].push_back(off);
                ++n;
            }
            ffcc::status::set("gba_keyread_replay", n);
            ffcc::status::set("gba_keyread_replay_file", p);   // the log's provenance in the run's status
        } else {
            ffcc::status::set("gba_keyread_replay_error", "cannot read FFCC_GBA_KEYREAD_REPLAY");
        }
        if (f) std::fclose(f);
    }
    if (const char* p = std::getenv("FFCC_GBA_CONN_REPLAY"); p && *p) {   // the emulated run's checks
        FILE* f = std::fopen(p, "rb");
        if (f) std::setvbuf(f, nullptr, _IOFBF, 1u << 20);   // big reads at low I/O priority (tools/port/lowio_scan.py)
        uint8_t h[12];
        long long n = 0;
        if (f && std::fread(h, 1, 12, f) == 12 && std::memcmp(h, "FFCGBACN", 8) == 0 && h[8] == 1) {
            uint8_t r[16];
            while (std::fread(r, 1, 16, f) == 16) {
                if (r[0] >= kChans) continue;
                uint32_t it;
                std::memcpy(&it, r + 4, 4);
                g_ls.cr_it[r[0]][r[1]].push_back(it);
                g_ls.cr_v[r[0]][r[1]].push_back(r[2]);
                ++n;
            }
            ffcc::status::set("gba_conn_replay", n);
        } else {
            ffcc::status::set("gba_conn_replay_error", "cannot read FFCC_GBA_CONN_REPLAY");
        }
        if (f) std::fclose(f);
    }
    // the intra-frame cost model (native.h set_mainloop_offset): FFCC_GBA_MAINLOOP_OFFSET=cycles
    if (const char* v = std::getenv("FFCC_GBA_MAINLOOP_OFFSET"); v && *v) {
        nat::set_mainloop_offset(uint32_t(std::strtoul(v, nullptr, 0)));
        ffcc::status::set("gba_mainloop_offset", (long long)nat::mainloop_offset());
    }
    const char* dir = std::getenv("FFCC_GBA_LOCKSTEP");
    if (!dir || !*dir)
        return;
    std::string d(dir);
    g_ls.keys = std::fopen((d + "/keys.bin").c_str(), "wb");
    if (g_ls.keys) {
        const uint8_t kh[12] = {'F', 'F', 'C', 'G', 'B', 'A', 'K', 'Y', 3, 0, 0, 0};
        std::fwrite(kh, 1, 12, g_ls.keys);
        std::setvbuf(g_ls.keys, nullptr, _IOFBF, 1 << 16);
        emu::set_key_read_hook(&emu_key_read);
    }
    g_ls.conn = std::fopen((d + "/conn.bin").c_str(), "wb");
    if (g_ls.conn) {
        const uint8_t ch[12] = {'F', 'F', 'C', 'G', 'B', 'A', 'C', 'N', 1, 0, 0, 0};
        std::fwrite(ch, 1, 12, g_ls.conn);
        std::setvbuf(g_ls.conn, nullptr, _IOFBF, 1 << 16);
        emu::set_conn_read_hook(&emu_conn_read);
    }
    g_ls.joy = std::fopen((d + "/joy.bin").c_str(), "wb");
    g_ls.state = std::fopen((d + "/state.bin").c_str(), "wb");
    if (!g_ls.joy || !g_ls.state) {
        ffcc::status::set("gba_lockstep_error", "cannot open FFCC_GBA_LOCKSTEP files");
        lockstep_close();
        return;
    }
    if (const char* w = std::getenv("FFCC_GBA_WATCH"); w && *w) {
        char* end = nullptr;
        const uint32_t lo = uint32_t(std::strtoul(w, &end, 16));
        const uint32_t hi = end && *end == '-' ? uint32_t(std::strtoul(end + 1, nullptr, 16)) : lo + 2;
        g_watch_file = std::fopen((d + "/watch.txt").c_str(), "w");
        if (g_watch_file) {
            emu::set_store_watch(lo, hi, &emu_watch);
            nat::set_store_watch(lo, hi, &nat_watch);
        }
    }
    std::setvbuf(g_ls.joy, nullptr, _IOFBF, 1 << 20);
    std::setvbuf(g_ls.state, nullptr, _IOFBF, 1 << 20);
    std::atexit(lockstep_close);
    // the globals compared: the client's writable RAM objects both symbol tables name, each over its
    // symbols.txt extent (a `size:0x1` entry records a start only: the native object's size then)
    const nat::Program progs[2] = {nat::Program::Cli, nat::Program::Mgr};
    for (int pi = 0; pi < 2; ++pi) {
        size_t n = 0;
        const unsigned int* t = nat::symtab(progs[pi], &n);
        g_ls.first[pi] = uint32_t(g_ls.sym.size() / 3);
        g_ls.count[pi] = uint32_t(n);
        for (size_t i = 0; i < n; ++i) {
            const uint32_t gs = t[4 * i + 1], ns = t[4 * i + 3];
            const uint32_t len = gs <= 1 ? ns : (gs < ns ? gs : ns);
            g_ls.sym.insert(g_ls.sym.end(), {t[4 * i], len, t[4 * i + 2]});
        }
    }
    const uint32_t nsym = uint32_t(g_ls.sym.size() / 3);
    uint32_t o = 0;
    for (size_t i = 0; i < g_ls.sym.size(); i += 3) {
        g_ls.off.push_back(o);
        o += g_ls.sym[i + 1];
    }
    g_ls.off.push_back(o);
    uint8_t h[16] = {'F', 'F', 'C', 'G', 'B', 'A', 'J', 'Y', 1, 0, 0, 0, 64, 0, 0, 0};
    std::fwrite(h, 1, 16, g_ls.joy);
    // v2: the v1 table holds the client's globals then the minigame's, and u32 the client's
    // count follows it; a record's byte 3 names its program (0 the client, 1 the minigame, 0xFF none)
    uint8_t s[16] = {'F', 'F', 'C', 'G', 'B', 'A', 'S', 'T', 2, 0, 0, 0};
    std::memcpy(s + 12, &nsym, 4);
    std::fwrite(s, 1, 16, g_ls.state);
    for (size_t i = 0; i < g_ls.sym.size(); i += 3)
        std::fwrite(&g_ls.sym[i], 4, 2, g_ls.state);   // GBA address, length
    std::fwrite(&g_ls.count[0], 4, 1, g_ls.state);
    ffcc::status::set("gba_lockstep_globals", (long long)nsym);
}

int32_t row_now()
{
    const long long r = ffcc::runtime::current_row() + 1;
    return r < 0 ? 0 : int32_t(r);
}

// the JOY registers (RCNT, JOYCNT, JOYSTAT, RECV lo/hi, TRANS lo/hi, IE) as stored
void joy_regs(int chan, uint16_t out[8])
{
    std::memset(out, 0, 16);
    MemView m{};
    if (!memory_view(chan, &m) || !m.io)
        return;
    static const uint32_t offs[8] = {0x134, 0x140, 0x158, 0x150, 0x152, 0x154, 0x156, 0x200};
    for (int k = 0; k < 8; ++k)
        out[k] = uint16_t(m.io[offs[k]] | m.io[offs[k] + 1] << 8);
}

uint32_t crc32_of(const void* p, size_t n);

// A hardware frame boundary of `chan`'s GBA (line 160; both backends).
void hw_frame(int chan)
{
    Chan& c = g_chan[chan];
    c.frames++;
}

// The end of one of the program's frames: its main loop enters VBlankIntrWait (the emulated core's
// SWI 5, the native runtime's import), both backends. The client's state is compared here rather
// than at the hardware boundary: on mGBA a main-loop iteration can take longer than a frame (the
// boot's init, heavy screens: a lag frame), natively it runs in zero time, so
// the k-th iteration's end is the same point of the program on both. The record of gba_lockstep.py's
// state.bin.
void record_wait(int chan)
{
    Chan& c = g_chan[chan];
    c.iters++;
    if (c.pad_held && c.in && c.active) {   // planted: the held key change reaches the client a frame late:
        c.pad_held = false;                  // the main-loop iteration that would have read it read the old keys
        nat::set_keys(c.in, c.pad_keys);
    }
    if (!g_ls.state)
        return;
    MemView m{};
    if (!memory_view(chan, &m))
        return;
    const bool native = c.active && c.in;
    size_t host_n = 0;
    uint8_t* host = native ? nat::mem(c.in, nat::Mem::Host, &host_n) : nullptr;
    // the program whose globals the record carries (the client's or the minigame's)
    const nat::Program prog = native ? nat::program(c.in) : c.emu_prog;
    const int pi = prog == nat::Program::Cli ? 0 : prog == nat::Program::Mgr ? 1 : -1;
    uint8_t hd[36] = {uint8_t(chan), uint8_t(native), c.loads, uint8_t(pi < 0 ? 0xFF : pi)};
    const int64_t tick = native ? nat::stats(c.in).synced_tick : emu::stats(chan).synced_tick;
    const int32_t row = row_now();
    std::memcpy(hd + 4, &c.iters, 4);
    std::memcpy(hd + 8, &tick, 8);
    std::memcpy(hd + 16, &row, 4);
    const uint32_t crcs[3] = {crc32_of(m.vram, 0x18000), crc32_of(m.pltt, 0x400), crc32_of(m.oam, 0x400)};
    const uint32_t ws = crc32_of(m.ewram + (kWorkspace - 0x02000000), kWorkspaceEnd - kWorkspace);
    std::memcpy(hd + 20, crcs, 12);
    std::memcpy(hd + 32, &c.frames, 4);
    std::fwrite(hd, 1, 36, g_ls.state);
    std::fwrite(&ws, 4, 1, g_ls.state);
    std::fwrite(m.io, 2, kIoWords, g_ls.state);
    // the globals that changed since the last boundary (all of them after a load)
    const size_t total = g_ls.off.empty() ? 0 : g_ls.off.back();
    if (c.prev.size() != total) {
        c.prev.assign(total, 0);
        c.full = true;
    }
    if (pi != c.ls_prog) {   // another program since the last record: all of its globals
        c.ls_prog = pi;
        c.full = true;
    }
    std::vector<uint8_t> out;
    uint16_t changed = 0;
    const size_t k0 = pi < 0 ? 0 : g_ls.first[pi], k1 = pi < 0 ? 0 : k0 + g_ls.count[pi];
    for (size_t k = k0; k < k1; ++k) {
        const size_t i = 3 * k, off = g_ls.off[k];
        const uint32_t ga = g_ls.sym[i], len = g_ls.sym[i + 1], na = g_ls.sym[i + 2];
        const uint8_t* src = nullptr;
        if (native) {
            if (na >= 0x10000000u && na - 0x10000000u + len <= host_n) src = host + (na - 0x10000000u);
        } else if ((ga >> 24) == 0x02 && (ga & 0xFFFFFF) + len <= 0x40000) {
            src = m.ewram + (ga & 0xFFFFFF);
        } else if ((ga >> 24) == 0x03 && (ga & 0xFFFFFF) + len <= 0x8000) {
            src = m.iwram + (ga & 0xFFFFFF);
        }
        uint8_t* pv = c.prev.data() + off;
        if (!src)
            continue;
        if (!c.full && std::memcmp(pv, src, len) == 0)
            continue;
        std::memcpy(pv, src, len);
        const uint16_t idx = uint16_t(k);
        out.insert(out.end(), reinterpret_cast<const uint8_t*>(&idx), reinterpret_cast<const uint8_t*>(&idx) + 2);
        out.insert(out.end(), src, src + len);
        ++changed;
    }
    c.full = false;
    std::fwrite(&changed, 2, 1, g_ls.state);
    if (!out.empty()) std::fwrite(out.data(), 1, out.size(), g_ls.state);
}

void (*g_picture_hook)(int chan) = nullptr;   // core.h set_picture_hook
void emu_frame_hook(int chan, uint64_t frame, const uint32_t* fb)
{
    if (chan >= 0 && chan < kChans && !g_chan[chan].active)
        hw_frame(chan);
    if (g_user_frame_hook) g_user_frame_hook(chan, frame, fb);
    if (g_picture_hook) g_picture_hook(chan);
}

void (*g_user_swi_hook)(int, uint32_t) = nullptr;
void emu_swi_hook(int chan, uint32_t swi)
{
    if (swi == 0x05 && chan >= 0 && chan < kChans && !g_chan[chan].active)
        record_wait(chan);
    if (g_user_swi_hook) g_user_swi_hook(chan, swi);
}

void native_frame_hook(nat::Instance* in, void* ctx)
{
    if (g_in_scribble)
        return;
    const int chan = int(static_cast<Chan*>(ctx) - g_chan);
    hw_frame(chan);
    if (audio::m4a_wanted())   // the capture at the frame end, where core.cpp's frame_end takes it
        audio::m4a_frame(chan, uint32_t(nat::stats(in).frames), true, nat::gba_to_native(in, 0x03003300));
    if (g_user_frame_hook) {   // the native picture's finished frame, as the emulated cores give theirs
        uint64_t frame = 0;
        const uint32_t* fb = nat::finished_frame(in, &frame);
        g_user_frame_hook(chan, frame, fb);
    }
    if (g_picture_hook) g_picture_hook(chan);
}
void native_wait_hook(nat::Instance*, void* ctx)
{
    if (!g_in_scribble)
        record_wait(int(static_cast<Chan*>(ctx) - g_chan));
}

void loaded(int chan)
{
    Chan& c = g_chan[chan];
    c.frames = 0;
    c.iters = 0;
    ++c.loads;
    c.full = true;
}

void read_env()
{
    if (g_env_read)
        return;
    g_env_read = true;
    audio::set_load_frames(&load_frames);   // the .m4m records' frames since the load (audio.h)
    const char* v = std::getenv("FFCC_GBA_NATIVE");
    if (!v)
        return;
    bool all = !std::strcmp(v, "all");
    if (all || std::strstr(v, "cli")) g_backend[0] = Backend::Native;
    if (all || std::strstr(v, "mgr")) g_backend[1] = Backend::Native;
}

Chan* native_chan(int chan)
{
    return chan >= 0 && chan < kChans && g_chan[chan].active ? &g_chan[chan] : nullptr;
}

// P6 (a planted control for netplay): flip one EWRAM byte of a native client; false without one
bool plant_ewram_flip(int chan, uint32_t offset)
{
    Chan* c = native_chan(chan);
    size_t n = 0;
    uint8_t* p = c ? nat::mem(c->in, nat::Mem::Ewram, &n) : nullptr;
    if (!p || offset >= n) return false;
    p[offset] ^= 0x01;
    return true;
}

uint32_t crc32_of(const void* p, size_t n) { return ffcc::trace::Crc32{}.bytes(p, n).value; }

// the key log, the native side (diagnosis: chan | 0x80, the replay skips them)
void native_key_read(nat::Instance*, uint16_t value, uint32_t iter, uint32_t offset, uint32_t frame, void* ctx)
{
    if (!g_ls.keys || g_in_scribble)
        return;
    const Chan& c = *static_cast<Chan*>(ctx);
    uint8_t r[16] = {uint8_t(0x80 | (&c - g_chan)), c.loads};
    std::memcpy(r + 2, &value, 2);
    std::memcpy(r + 4, &iter, 4);
    std::memcpy(r + 8, &offset, 4);
    std::memcpy(r + 12, &frame, 4);
    std::fwrite(r, 1, 16, g_ls.keys);
}

// the key log: an emulated program's KEYINPUT read, with its channel's load and main-loop iteration
void emu_key_read(int chan, uint16_t value, uint32_t offset)
{
    if (!g_ls.keys || chan < 0 || chan >= kChans || g_chan[chan].active || g_in_scribble)
        return;
    const Chan& c = g_chan[chan];
    uint8_t r[16] = {uint8_t(chan), c.loads};
    std::memcpy(r + 2, &value, 2);
    std::memcpy(r + 4, &c.iters, 4);
    std::memcpy(r + 8, &offset, 4);
    std::memcpy(r + 12, &c.frames, 4);
    std::fwrite(r, 1, 16, g_ls.keys);
}

// the log: the emulated client's main-loop connection check, with its channel's load and iteration
void emu_conn_read(int chan, uint8_t value, uint32_t offset)
{
    if (!g_ls.conn || chan < 0 || chan >= kChans || g_chan[chan].active || g_in_scribble)
        return;
    const Chan& c = g_chan[chan];
    uint8_t r[16] = {uint8_t(chan), c.loads, value, 0};
    std::memcpy(r + 4, &c.iters, 4);
    std::memcpy(r + 8, &offset, 4);
    std::memcpy(r + 12, &c.frames, 4);
    std::fwrite(r, 1, 16, g_ls.conn);
}

// a native program's SWIs the emulated core's hook would see (HardReset, Stop): the caller's hook
void native_swi_hook(nat::Instance*, uint32_t swi, void* ctx)
{
    if (!g_in_scribble && g_user_swi_hook)
        g_user_swi_hook(int(static_cast<Chan*>(ctx) - g_chan), swi);
}

bool wanted(nat::Program p)
{
    read_env();   // the BIOS route never calls load()
    return (p == nat::Program::Cli && g_backend[0] == Backend::Native) ||
           (p == nat::Program::Mgr && g_backend[1] == Backend::Native);
}

void native_audio(nat::Instance* in, void* ctx, const int16_t* lr, size_t frames, uint32_t rate);   // below

unsigned g_hidden = 0;   // core.h hide_picture: a bit per channel
void ensure_instance(Chan& c)
{
    if (c.in)
        return;
    c.in = nat::create();
    c.made = 1;
    nat::set_frame_hook(c.in, &native_frame_hook, &c);
    nat::set_wait_hook(c.in, &native_wait_hook, &c);
    nat::set_swi_hook(c.in, &native_swi_hook, &c);
    nat::set_key_read_hook(c.in, &native_key_read, &c);
    nat::set_audio_hook(c.in, native_audio, reinterpret_cast<void*>(intptr_t(&c - g_chan)));
    nat::set_hidden(c.in, (g_hidden >> (&c - g_chan) & 1) != 0);
}

// The BIOS route (FFCC_GBA_BOOT=real): the emulated core runs the user's BIOS,
// which takes a JoyBoot's image over the JOY bus, checks it and hands over at 0x02000000 (core.cpp
// set_region counts it as a load). An image of a program set to native runs natively from there: its
// EWRAM as the BIOS left it (the image, word 0 rewritten to `b 0xE0`, the SDK's 0xC4-0xC7), the SIO
// registers as the BIOS left them (JOY-bus mode), the BIOS's scanline position, the core's clock;
// the core stops. Called after every run of the emulated core (sync, sync_cpu, a JOY command's sync).
// The hand-over is seen at the end of the run it happened in, so the program starts natively at
// that run's end (a JOY command's tick or a field boundary: during a JoyBoot the GameCube polls
// every ~160 us), and the few instructions mGBA ran of it meanwhile are dropped.
void take_handover(int chan)
{
    Chan& c = g_chan[chan];
    if (c.active || !emu::bios())
        return;
    const Stats s = emu::stats(chan);
    if (s.loads == c.emu_loads)
        return;
    c.emu_loads = s.loads;
    if (!emu::has_program(chan) || (s.entry >> 24) != 0x02)
        return;
    MemView m{};
    if (!emu::memory_view(chan, &m) || !m.ewram || !m.io)
        return;
    const nat::Program p = nat::identify(m.ewram, 0x40000);
    c.emu_prog = p;
    if (!wanted(p)) {   // the emulated program from here: a program start as a native hand-over is (
        loaded(chan);   // both sides count loads, iterations and frames from the hand-over alike)
        return;
    }
    const size_t n = nat::matched_size(m.ewram, 0x40000);
    std::vector<uint8_t> img(m.ewram, m.ewram + n);
    std::vector<uint8_t> io(m.io, m.io + 0x400);
    uint32_t vcount = 0, until = 0;
    bool hblank = false;
    emu::video_phase(chan, &vcount, &until, &hblank);
    const int64_t tick = s.synced_tick;
    ensure_instance(c);
    nat::set_keys(c.in, c.keys);
    nat::set_full_bios_phase(true);
    nat::set_load_phase(c.in, vcount, (hblank ? 1232u : 1006u) - (until % 1232u));
    nat::set_load_io(c.in, io.data());   // the registers the BIOS leaves, before the program's init runs
    const auto& ml = g_ls.ml[chan][uint8_t(c.loads + 1)];
    nat::set_mainloop_replay(c.in, ml.data(), ml.size());
    {   // the minigame's pass replay (native.h set_pass_replay)
        const auto& mp = g_ls.mlp[chan][uint8_t(c.loads + 1)];
        nat::set_pass_replay(c.in, p == nat::Program::Mgr ? g_ls.ml_pass_counter : 0, mp.data(), mp.size());
    }
    nat::set_key_replay(c.in, g_ls.kr_it[chan][uint8_t(c.loads + 1)].data(), g_ls.kr_v[chan][uint8_t(c.loads + 1)].data(), g_ls.kr_off[chan][uint8_t(c.loads + 1)].data(), g_ls.kr_it[chan][uint8_t(c.loads + 1)].size(),
        p == nat::Program::Mgr ? g_ls.kr_fr[chan][uint8_t(c.loads + 1)].data() : nullptr);   // the minigame by frame
    nat::set_conn_replay(c.in, g_ls.cr_it[chan][uint8_t(c.loads + 1)].data(), g_ls.cr_v[chan][uint8_t(c.loads + 1)].data(),
                         g_ls.cr_it[chan][uint8_t(c.loads + 1)].size());
    if (!nat::load(c.in, img.data(), n, s.entry, tick, true)) {
        ffcc::status::count("gba_handover", "refused");
        return;
    }
    emu::stop(chan);
    c.active = true;
    c.pad_held = false;
    ++c.handovers;
    c.t_cpu = tick * 12;
    loaded(chan);
    ffcc::status::count("gba_backend", p == nat::Program::Cli ? "native_cli" : "native_mgr");
    ffcc::status::count("gba_handover", p == nat::Program::Cli ? "native_cli" : "native_mgr");
}

// After a native run: a program that reset itself (SWI 0x26) or trapped has left the instance with
// no program. With the BIOS the GBA then reboots into it, as the emulated core's HardReset does (its
// cold power-on: the logo and the chime again; the SWI's own path through the BIOS is not modelled,
// so the reboot's timing is the power-on's), and the next JoyBoot meets the BIOS again (the hand-over
// above). Without the BIOS the native instance stays, with no program.
void after_native(int chan)
{
    Chan& c = g_chan[chan];
    if (!c.active || nat::has_program(c.in) || !emu::bios())
        return;
    const int64_t tick = nat::stats(c.in).synced_tick;
    c.active = false;
    emu::power_on(chan, tick);
    c.emu_loads = emu::stats(chan).loads;
    ffcc::status::count("gba_handover", "bios_reboot");
}

// the native APU's output: into the capture and the play mix (audio.h) as an emulated core's is,
// a rate change reported before the first samples at the new rate. Against the channel's stream
// (audio::stream_rate), not a native-only record: on the BIOS route the emulated core's BIOS runs
// between the native client and the native minigame and changes the stream's rate (measured:
// the minigame's 65,536 Hz output went unreported after the hand-over, taken as 32,768 Hz)
void native_audio(nat::Instance* in, void* ctx, const int16_t* lr, size_t frames, uint32_t rate)
{
    const int chan = int(reinterpret_cast<intptr_t>(ctx));
    if (rate != audio::stream_rate(chan))
        audio::rate(chan, rate);
    audio::post(chan, uint32_t(nat::stats(in).frames), lr, frames);
}

}  // namespace

void set_backend(GbaProgram p, Backend b)
{
    read_env();
    g_backend[p == GbaProgram::Client ? 0 : 1] = b;
}

Backend backend(GbaProgram p)
{
    read_env();
    return g_backend[p == GbaProgram::Client ? 0 : 1];
}

bool is_native(int chan) { return native_chan(chan) != nullptr; }
bool runs_client(int chan)
{
    if (chan < 0 || chan >= kChans || !emu::exists(chan))
        return false;
    if (Chan* c = native_chan(chan))
        return nat::has_program(c->in) && nat::program(c->in) == nat::Program::Cli;
    return emu::has_program(chan) && g_chan[chan].emu_prog == nat::Program::Cli;
}

// The BIOS lives in the emulated cores only: power_on() runs it on the channel's
// emulated core with no program, so a native program on that channel stops; the next load()
// picks the backend again for the image the BIOS's JoyBoot hands over.
bool set_bios(const uint8_t* data, size_t size) { return emu::set_bios(data, size); }
bool bios() { return emu::bios(); }

bool power_on(int chan, int64_t tick)
{
    if (Chan* c = native_chan(chan)) {
        nat::unload(c->in);
        c->active = false;
    }
    return emu::power_on(chan, tick);
}

// the caller's hook runs after the lockstep's (emu_swi_hook, installed at create())
void set_swi_hook(void (*hook)(int chan, uint32_t swi)) { g_user_swi_hook = hook; }

void create(int chan)
{
    lockstep_open();
    emu::create(chan);
    emu::set_frame_hook(&emu_frame_hook);   // the lockstep's points, then the caller's hooks
    emu::set_swi_hook(&emu_swi_hook);
}

bool memory_view(int chan, MemView* out)
{
    if (!out)
        return false;
    Chan* c = native_chan(chan);
    if (!c)
        return emu::memory_view(chan, out);
    size_t n = 0;
    out->ewram = nat::mem(c->in, nat::Mem::Ewram, &n);
    out->iwram = nat::mem(c->in, nat::Mem::Iwram, &n);
    out->vram = nat::mem(c->in, nat::Mem::Vram, &n);
    out->pltt = nat::mem(c->in, nat::Mem::Pltt, &n);
    out->oam = nat::mem(c->in, nat::Mem::Oam, &n);
    out->io = nat::mem(c->in, nat::Mem::Io, &n);
    return true;
}

void lockstep_close()
{
    // the memories as the run ends (diagnosing a lasting VRAM/PLTT/OAM difference): DIR/end-<chan>.bin
    // = VRAM, PLTT, OAM, the I/O page
    if (g_ls.state) {
        const char* dir = std::getenv("FFCC_GBA_LOCKSTEP");
        for (int c = 0; c < kChans && dir; ++c) {
            MemView m{};
            if (!exists(c) || !memory_view(c, &m)) continue;
            const std::string p = std::string(dir) + "/end-" + char('0' + c) + ".bin";
            if (FILE* f = std::fopen(p.c_str(), "wb")) {
                std::fwrite(m.vram, 1, 0x18000, f);
                std::fwrite(m.pltt, 1, 0x400, f);
                std::fwrite(m.oam, 1, 0x400, f);
                std::fwrite(m.io, 1, 0x400, f);
                std::fclose(f);
            }
        }
    }
    if (g_ls.joy) std::fclose(g_ls.joy);
    if (g_ls.state) std::fclose(g_ls.state);
    if (g_ls.keys) std::fclose(g_ls.keys);
    if (g_ls.conn) std::fclose(g_ls.conn);
    g_ls.joy = g_ls.state = g_ls.keys = g_ls.conn = nullptr;
}

bool exists(int chan) { return emu::exists(chan); }
bool has_program(int chan) { Chan* c = native_chan(chan); return c ? nat::has_program(c->in) : emu::has_program(chan); }
bool link_enabled(int chan) { Chan* c = native_chan(chan); return c ? nat::link_enabled(c->in) : emu::link_enabled(chan); }

bool load(int chan, const uint8_t* image, size_t size, uint32_t entry, int64_t tick, bool joy_mode)
{
    read_env();
    if (chan < 0 || chan >= kChans || !emu::exists(chan))
        return false;
    Chan& c = g_chan[chan];
    nat::Program p = nat::identify(image, size);
    if (wanted(p)) {
        ensure_instance(c);
        emu::stop(chan);
        nat::set_keys(c.in, c.keys);
        // the emulated core's reset phase: a loaded program starts as mGBA's skipBios reset leaves it,
        // VCOUNT 0x7E, with the BIOS mapped too (measured on the preload_bios route: line 0 there
        // put every native frame 126 lines after the emulated one's, and the GameCube's polls, which
        // follow the GBA's frames, a row apart)
        nat::set_full_bios_phase(false);
        const auto& ml = g_ls.ml[chan][uint8_t(c.loads + 1)];
        nat::set_mainloop_replay(c.in, ml.data(), ml.size());
        {   // the minigame's pass replay (native.h set_pass_replay)
            const auto& mp = g_ls.mlp[chan][uint8_t(c.loads + 1)];
            nat::set_pass_replay(c.in, p == nat::Program::Mgr ? g_ls.ml_pass_counter : 0, mp.data(), mp.size());
        }
        nat::set_key_replay(c.in, g_ls.kr_it[chan][uint8_t(c.loads + 1)].data(), g_ls.kr_v[chan][uint8_t(c.loads + 1)].data(), g_ls.kr_off[chan][uint8_t(c.loads + 1)].data(), g_ls.kr_it[chan][uint8_t(c.loads + 1)].size(),
        p == nat::Program::Mgr ? g_ls.kr_fr[chan][uint8_t(c.loads + 1)].data() : nullptr);   // the minigame by frame
        nat::set_conn_replay(c.in, g_ls.cr_it[chan][uint8_t(c.loads + 1)].data(), g_ls.cr_v[chan][uint8_t(c.loads + 1)].data(),
                             g_ls.cr_it[chan][uint8_t(c.loads + 1)].size());
        if (nat::load(c.in, image, size, entry, tick, joy_mode)) {
            c.active = true;
            c.pad_held = false;
            ffcc::status::count("gba_backend", p == nat::Program::Cli ? "native_cli" : "native_mgr");
            ffcc::status::set("gba_native_race_fix", (long long)nat::race_fix(c.in));
            c.t_cpu = tick * 12;
            loaded(chan);
            return true;
        }
    }
    if (c.in)
        nat::unload(c.in);
    c.active = false;
    ffcc::status::count("gba_backend", "emulated");
    const bool ok = emu::load(chan, image, size, entry, tick, joy_mode);
    c.emu_prog = ok ? p : nat::Program::None;
    c.emu_loads = emu::stats(chan).loads;   // a load, not a BIOS hand-over (take_handover)
    if (ok) loaded(chan);
    return ok;
}

void unload(int chan)
{
    if (Chan* c = native_chan(chan))
        nat::unload(c->in);
    emu::unload(chan);
}

void sync(int chan, int64_t tick)
{
    if (Chan* c = native_chan(chan)) {
        {
            RunTimer t;
            nat::sync(c->in, tick);
        }
        return after_native(chan);
    }
    emu::sync(chan, tick);
    if (chan >= 0 && chan < kChans)
        take_handover(chan);
}

// The GameCube CPU clock (486 MHz) is 12 timebase ticks (40.5 MHz); the native clock is exact, so
// Dolphin's run-past-the-target sync has no meaning there.
int64_t sync_cpu(int chan, int64_t cpu)
{
    if (Chan* c = native_chan(chan)) {
        if (cpu > c->t_cpu) {
            {
                RunTimer t;
                nat::sync(c->in, cpu / 12);
            }
            c->t_cpu = cpu;
            after_native(chan);
        }
        return c->t_cpu;
    }
    const int64_t r = emu::sync_cpu(chan, cpu);
    if (chan >= 0 && chan < kChans) {
        take_handover(chan);
        if (Chan* c = native_chan(chan)) return c->t_cpu;
    }
    return r;
}

int64_t clock_cpu(int chan)
{
    if (Chan* c = native_chan(chan))
        return c->t_cpu;
    return emu::clock_cpu(chan);
}

void set_early_exit(bool on) { emu::set_early_exit(on); }
void use_dolphin_sync(int chan) { emu::use_dolphin_sync(chan); }

namespace {
int joy_backend(int chan, int cmd, uint8_t data[5], int64_t tick);
// the JOY log's time: the command's tick, or (comparison mode's Dolphin-style sync passes none) the
// channel's GameCube CPU clock in timebase ticks, or the core's synced tick, whichever is latest
int64_t log_tick(int chan, int64_t tick)
{
    int64_t t = tick;
    const int64_t c = clock_cpu(chan) / 12, s = stats(chan).synced_tick;
    if (c > t) t = c;
    if (s > t) t = s;
    return t;
}
}

// The JOY log (FFCC_GBA_LOCKSTEP; gba_lockstep.py's joy.bin): the channel synced to `tick` first (what
// either backend's joy() does first, so the log changes nothing), the registers before and after.
int joy(int chan, int cmd, uint8_t data[5], int64_t tick)
{
    lockstep_open();
    if (!g_ls.joy || chan < 0 || chan >= kChans)
        return joy_backend(chan, cmd, data, tick);
    sync(chan, tick);
    uint8_t rec[64] = {uint8_t(chan), uint8_t(cmd), 0, uint8_t(is_native(chan))};
    uint16_t pre[8], post[8];
    joy_regs(chan, pre);
    rec[30] = uint8_t(has_program(chan));
    rec[31] = uint8_t(link_enabled(chan));
    std::memcpy(rec + 20, data, 4);
    const int n = joy_backend(chan, cmd, data, tick);
    joy_regs(chan, post);
    const int32_t row = row_now();
    rec[2] = uint8_t(n < 0 ? 0 : n);
    std::memcpy(rec + 4, &g_chan[chan].frames, 4);
    const int64_t t = log_tick(chan, tick);
    std::memcpy(rec + 8, &t, 8);
    std::memcpy(rec + 16, &row, 4);
    std::memcpy(rec + 24, data, n > 0 ? (n > 5 ? 5 : n) : 0);
    rec[29] = g_chan[chan].loads;
    std::memcpy(rec + 32, pre, 16);
    std::memcpy(rec + 48, post, 16);
    std::fwrite(rec, 1, 64, g_ls.joy);
    return n;
}

namespace {
int joy_backend(int chan, int cmd, uint8_t data[5], int64_t tick)
{
    Chan* c = native_chan(chan);
    if (!c && chan >= 0 && chan < kChans) {   // the run up to the command may end in a BIOS hand-over
        emu::sync(chan, tick);
        take_handover(chan);
        c = native_chan(chan);
    }
    if (!c)
        return emu::joy(chan, cmd, data, tick);
    uint8_t sent[4];
    std::memcpy(sent, data, 4);
    int n;
    {
        RunTimer t;
        n = nat::joy(c->in, cmd, data, tick);
    }
    after_native(chan);
    // planted (the control): the N-th LINK_ACK word (op 6, link.c) the GameCube reads, byte 1 changed
    if (g_ls.plant_ack && cmd == kJoyRead && n == 5 && data[0] == 6 && ++c->ack_n == g_ls.plant_ack) {
        data[1] ^= 0x01;
        ffcc::status::set("gba_plant_ack_row", (long long)row_now());
        ffcc::status::set("gba_plant_ack_chan", (long long)chan);
    }
    // the wire log (trace v2 gba_diag), as core.cpp's
    const uint8_t cb = uint8_t(cmd), len = uint8_t(n < 0 ? 0 : n > 5 ? 5 : n);
    c->wire_crc = ffcc::trace::Crc32{c->wire_crc}.bytes(&cb, 1).value;
    if (cmd == kJoyWrite) c->wire_crc = ffcc::trace::Crc32{c->wire_crc}.bytes(sent, 4).value;
    c->wire_crc = ffcc::trace::Crc32{c->wire_crc}.bytes(&len, 1).value;
    if (len) c->wire_crc = ffcc::trace::Crc32{c->wire_crc}.bytes(data, len).value;
    ++c->wire_count;
    return n;
}
}  // namespace

void set_keys(int chan, uint16_t keys)
{
    if (port_rb_perturb()) keys ^= 0x00F3;   // the "perturb" excursion only (A, B, the D-pad)
    if (chan >= 0 && chan < kChans) {
        Chan& c = g_chan[chan];
        lockstep_open();
        // planted (the control): the N-th change of a native client's keys held back one GBA frame
        // (record_frame releases it at the next frame boundary)
        const bool change = keys != c.keys;
        c.keys = keys;
        if (change && g_ls.joy) {   // the JOY log's key record (command byte 0xFE): the key-to-GameCube delay
            uint8_t rec[64] = {uint8_t(chan), 0xFE, 0, uint8_t(is_native(chan))};
            const int64_t tick = log_tick(chan, 0);
            const int32_t row = row_now();
            std::memcpy(rec + 4, &c.frames, 4);
            std::memcpy(rec + 8, &tick, 8);
            std::memcpy(rec + 16, &row, 4);
            std::memcpy(rec + 20, &keys, 2);
            rec[29] = c.loads;
            std::fwrite(rec, 1, 64, g_ls.joy);
        }
        if (c.in && c.active && g_ls.plant_pad && change && ++c.pad_late_n == g_ls.plant_pad) {
            c.pad_held = true;
            c.pad_keys = keys;
            ffcc::status::set("gba_plant_pad_row", (long long)row_now());
            ffcc::status::set("gba_plant_pad_chan", (long long)chan);
        } else if (c.in) {
            if (c.pad_held) c.pad_keys = keys;   // a later change while held: still a frame late
            else nat::set_keys(c.in, keys);
        }
    }
    emu::set_keys(chan, keys);
}

uint32_t to_native(int chan, uint32_t gba_addr) { Chan* c = native_chan(chan); return c ? nat::gba_to_native(c->in, gba_addr) : gba_addr; }
uint32_t load_frames(int chan) { return chan >= 0 && chan < kChans ? g_chan[chan].frames : 0; }

uint8_t read8(int chan, uint32_t addr) { Chan* c = native_chan(chan); return c ? nat::peek8(c->in, nat::gba_to_native(c->in, addr)) : emu::read8(chan, addr); }
uint32_t read32(int chan, uint32_t addr) { Chan* c = native_chan(chan); return c ? nat::peek32(c->in, nat::gba_to_native(c->in, addr)) : emu::read32(chan, addr); }

uint32_t crc(int chan, Region r)
{
    Chan* c = native_chan(chan);
    if (!c)
        return emu::crc(chan, r);
    size_t n = 0;
    switch (r) {
    case Region::Ewram: { uint8_t* p = nat::mem(c->in, nat::Mem::Ewram, &n); return crc32_of(p, n); }
    case Region::Iwram: { uint8_t* p = nat::mem(c->in, nat::Mem::Iwram, &n); return crc32_of(p, n); }
    case Region::Vram: { uint8_t* p = nat::mem(c->in, nat::Mem::Vram, &n); return crc32_of(p, n); }
    case Region::Io: { uint8_t* p = nat::mem(c->in, nat::Mem::Io, &n); return crc32_of(p, n); }
    case Region::Joy: {
        uint8_t* io = nat::mem(c->in, nat::Mem::Io, &n);
        const uint32_t offs[6] = {0x140, 0x158, 0x150, 0x152, 0x154, 0x156};
        uint8_t le[12];
        for (int k = 0; k < 6; ++k) le[2 * k] = io[offs[k]], le[2 * k + 1] = io[offs[k] + 1];
        return crc32_of(le, sizeof le);
    }
    }
    return 0;
}

uint64_t state_hash(int chan) { Chan* c = native_chan(chan); return c ? nat::state_hash(c->in) : emu::state_hash(chan); }

Stats stats(int chan)
{
    Chan* c = native_chan(chan);
    // a channel that has run natively counts the programs started and HardResets of both backends
    // (a BIOS hand-over taken natively once)
    auto both = [chan](Stats& o) {
        const Chan& ch = g_chan[chan];
        if (!ch.in)
            return;
        const Stats e = emu::stats(chan);
        const nat::Stats n = nat::stats(ch.in);
        o.loads = e.loads - ch.handovers + n.loads;
        o.hard_resets = e.hard_resets + n.hard_resets;
    };
    if (!c) {
        Stats o = emu::stats(chan);
        if (chan >= 0 && chan < kChans) both(o);
        return o;
    }
    nat::Stats s = nat::stats(c->in);
    Stats o{};
    o.frames = s.frames;
    o.cycles = s.cycles;
    o.hard_resets = s.hard_resets;
    o.loads = s.loads;
    both(o);
    o.entry = s.entry;
    o.pc = 0;
    o.cpsr = 0;
    o.synced_tick = s.synced_tick;
    return o;
}

Diag diag(int chan)
{
    Chan* c = native_chan(chan);
    if (!c)
        return emu::diag(chan);
    size_t n = 0;
    uint8_t* io = nat::mem(c->in, nat::Mem::Io, &n);
    auto h = [&](uint32_t o) { return uint16_t(io[o] | io[o + 1] << 8); };
    Diag d{};
    d.frames = uint32_t(nat::stats(c->in).frames);
    d.fb_crc = nat::frame_crc(c->in);
    d.joycnt = h(0x140);
    d.joystat = h(0x158);
    d.joy_recv = h(0x150) | uint32_t(h(0x152)) << 16;
    d.joy_trans = h(0x154) | uint32_t(h(0x156)) << 16;
    d.keys = c->keys;
    d.wire_count = c->wire_count;
    d.wire_crc = c->wire_count ? c->wire_crc : 0;
    return d;
}

// the native picture: port/gba/ppu drawing the instance's lines as they happen
const uint32_t* framebuffer(int chan) { Chan* c = native_chan(chan); return c ? nat::frame(c->in) : emu::framebuffer(chan); }

const uint32_t* finished_frame(int chan, uint64_t* frame)
{
    if (Chan* c = native_chan(chan))
        return nat::finished_frame(c->in, frame);
    return emu::finished_frame(chan, frame);
}

// the caller's hook runs after the lockstep's (emu_frame_hook, installed at create())
void set_frame_hook(void (*hook)(int chan, uint64_t frame, const uint32_t* fb)) { g_user_frame_hook = hook; }
void set_picture_hook(void (*hook)(int chan)) { g_picture_hook = hook; }
void hide_picture(int chan)
{
    if (chan < 0 || chan >= kChans) return;
    g_hidden |= 1u << chan;
    if (g_chan[chan].in) nat::set_hidden(g_chan[chan].in, true);
}
void expect_image(int chan, const uint8_t* image, size_t size) { emu::expect_image(chan, image, size); }

// ---- the native clients' snapshot probe (core.h snapshot_field) ------------------------------
namespace {

struct SnapProbe {
    bool read = false;
    std::FILE* log = nullptr;
    int period = 0, depth = 0;
    unsigned chans = 0xF;
    bool cost = false;
    uint64_t probes = 0, mismatches = 0, save_fail = 0, restore_fail = 0, bytes_max = 0, bytes_sum = 0;
    double save_sum = 0, save_max = 0, restore_sum = 0, restore_max = 0;
    uint64_t cost_fields = 0, cost_bytes_max = 0, cost_clients_max = 0;
    double cost_sum = 0, cost_max = 0, digest_sum = 0, digest_max = 0;
    std::vector<uint8_t> blob;
};
SnapProbe g_snap;

double qpc_us()   // measurement only: no state reads it
{
    static double f = 0;
    LARGE_INTEGER q;
    if (!f) {
        QueryPerformanceFrequency(&q);
        f = 1e6 / double(q.QuadPart);
    }
    QueryPerformanceCounter(&q);
    return double(q.QuadPart) * f;
}

void snap_read_env()
{
    SnapProbe& s = g_snap;
    s.read = true;
    if (const char* p = std::getenv("FFCC_GBA_SNAPSHOT_LOG"); p && *p)
        s.log = std::fopen(p, "w");
    if (const char* p = std::getenv("FFCC_GBA_SNAPSHOT_PROBE"); p && *p) {
        s.period = std::atoi(p);
        const char* c = std::strchr(p, ':');
        s.depth = c ? std::atoi(c + 1) : 1;
        if (c && (c = std::strchr(c + 1, ':'))) {
            s.chans = 0;
            for (const char* q = c + 1; *q; ++q)
                if (*q >= '1' && *q <= '4') s.chans |= 1u << (*q - '1');
        }
    }
    s.cost = std::getenv("FFCC_GBA_SNAPSHOT_COST") != nullptr;
    nat::plant_skip_section(std::getenv("FFCC_GBA_SNAPSHOT_SKIP"));
    nat::plant_drop_stack(std::getenv("FFCC_GBA_SNAPSHOT_DROP_STACK") != nullptr);
    char b[96];
    std::snprintf(b, sizeof b, "period %d depth %d chans %X cost %d", s.period, s.depth, s.chans, int(s.cost));
    ffcc::status::set("gba_snapshot_config", b);
}

void snap_status()
{
    const SnapProbe& s = g_snap;
    char b[512];
    const double n = s.probes ? double(s.probes) : 1.0, nc = s.cost_fields ? double(s.cost_fields) : 1.0;
    std::snprintf(b, sizeof b,
                  "{\"probes\":%llu,\"mismatches\":%llu,\"save_fail\":%llu,\"restore_fail\":%llu,\"bytes_mean\":%.0f,"
                  "\"bytes_max\":%llu,\"save_us_mean\":%.1f,\"save_us_max\":%.1f,\"restore_us_mean\":%.1f,\"restore_us_max\":%.1f,"
                  "\"cost_fields\":%llu,\"cost_clients_max\":%llu,\"cost_us_mean\":%.1f,\"cost_us_max\":%.1f,"
                  "\"cost_digest_us_mean\":%.1f,\"cost_digest_us_max\":%.1f,\"cost_bytes_max\":%llu}",
                  (unsigned long long)s.probes, (unsigned long long)s.mismatches, (unsigned long long)s.save_fail,
                  (unsigned long long)s.restore_fail, double(s.bytes_sum) / n, (unsigned long long)s.bytes_max, s.save_sum / n,
                  s.save_max, s.restore_sum / n, s.restore_max, (unsigned long long)s.cost_fields,
                  (unsigned long long)s.cost_clients_max, s.cost_sum / nc, s.cost_max, s.digest_sum / nc, s.digest_max,
                  (unsigned long long)s.cost_bytes_max);
    ffcc::status::set("gba_snapshot", b);
}

// one probe of one native client: save, run it alone further (other keys, a JOY reset and a status
// poll, `depth` fields), restore; its digest and state hash must be the saved ones
void snap_probe(int chan, uint32_t field, int64_t tick)
{
    SnapProbe& s = g_snap;
    nat::Instance* in = g_chan[chan].in;
    double a = qpc_us();
    if (!nat::save(in, s.blob)) {
        ++s.save_fail;
        return;
    }
    double b = qpc_us();
    s.save_sum += b - a, s.save_max = std::max(s.save_max, b - a);
    s.bytes_sum += s.blob.size(), s.bytes_max = std::max<uint64_t>(s.bytes_max, s.blob.size());
    ++s.probes;
    std::vector<uint64_t> p0, p1;
    uint64_t m0 = 0, m1 = 0;
    nat::digest_blob(s.blob.data(), s.blob.size(), p0, &m0);
    const uint64_t h0 = nat::state_hash(in);
    constexpr int64_t kField = 675675;   // timebase ticks per VI field (os_thread.cpp's VI clock)
    g_in_scribble = true;
    nat::set_keys(in, uint16_t(0x3FF & ~g_chan[chan].keys));
    uint8_t d[5] = {};
    nat::joy(in, 0xFF, d, tick + 1000);
    nat::joy(in, 0x00, d, tick + 2000);
    nat::sync(in, tick + s.depth * kField);
    g_in_scribble = false;
    a = qpc_us();
    const bool ok = nat::restore(in, s.blob.data(), s.blob.size());
    b = qpc_us();
    s.restore_sum += b - a, s.restore_max = std::max(s.restore_max, b - a);
    if (!ok) {
        ++s.restore_fail;
        return;
    }
    nat::digest(in, p1, &m1);
    if (m1 != m0 || nat::state_hash(in) != h0) {
        if (!s.mismatches++) {
            std::string names;
            for (size_t i = 0; i < p0.size() && i < p1.size(); ++i)
                if (p0[i] != p1[i]) names += (names.empty() ? "" : ",") + std::string(nat::section_name(int(i)));
            char k[160];
            std::snprintf(k, sizeof k, "field %u port %d sections %s state_hash %s", field, chan + 1, names.c_str(),
                          nat::state_hash(in) == h0 ? "equal" : "differs");
            ffcc::status::set("gba_snapshot_first_mismatch", k);
        }
    }
}

// the groundwork (FFCC_GC_DIRTY=1, measurement only): how much of the GameCube side's memory changes
// per VI field: MEM1 (24 MiB at 0x80000000) and the exe's writable sections (the game's and the
// port's globals: the exe is linked low, its statics are the game's), in 4 KiB pages against the
// previous field's copy. Status gc_dirty: the sizes and the changed pages per field (mean, max).
struct Dirty {
    bool on = false, init = false;
    std::vector<std::pair<uint8_t*, size_t>> ranges;   // [MEM1, the exe's writable sections]
    std::vector<std::string> names;
    std::vector<std::vector<uint8_t>> prev;
    uint64_t fields = 0, bytes_total = 0;
    std::vector<uint64_t> sum, max;
};
Dirty g_dirty;

void dirty_field()
{
    Dirty& d = g_dirty;
    if (!d.init) {
        d.init = true;
        d.ranges.push_back({reinterpret_cast<uint8_t*>(uintptr_t(0x80000000u)), size_t(0x01800000u)});
        d.names.push_back("mem1");
#if defined(__linux__)
        {   // the ELF's writable segments (port/compat/linux/win32_lite.cpp)
            unsigned char* b[8];
            size_t n[8];
            for (int i = 0, k = ffcc_lite_image_writable(b, n, 8); i < k; ++i) {
                d.ranges.push_back({b[i], n[i]});
                d.names.push_back("rw" + std::to_string(i));
            }
        }
#else
        auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        IMAGE_SECTION_HEADER* sh = IMAGE_FIRST_SECTION(nt);
        for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i)
            if (sh[i].Characteristics & IMAGE_SCN_MEM_WRITE) {
                d.ranges.push_back({base + sh[i].VirtualAddress, (size_t(sh[i].Misc.VirtualSize) + 4095) & ~size_t(4095)});
                char n[9] = {};
                std::memcpy(n, sh[i].Name, 8);
                d.names.push_back(n);
            }
#endif
        for (auto& r : d.ranges) {
            d.prev.emplace_back(r.first, r.first + r.second);
            d.bytes_total += r.second;
        }
        d.sum.assign(d.ranges.size(), 0);
        d.max.assign(d.ranges.size(), 0);
        return;
    }
    ++d.fields;
    for (size_t k = 0; k < d.ranges.size(); ++k) {
        uint8_t* p = d.ranges[k].first;
        uint8_t* q = d.prev[k].data();
        uint64_t n = 0;
        for (size_t o = 0; o < d.ranges[k].second; o += 4096)
            if (std::memcmp(p + o, q + o, 4096)) {
                std::memcpy(q + o, p + o, 4096);
                ++n;
            }
        d.sum[k] += n;
        d.max[k] = std::max(d.max[k], n);
    }
    std::string s = "{\"fields\":" + std::to_string(d.fields) + ",\"ranges\":[";
    for (size_t k = 0; k < d.ranges.size(); ++k) {
        char b[160];
        std::snprintf(b, sizeof b, "%s{\"what\":\"%s\",\"bytes\":%zu,\"pages_mean\":%.1f,\"pages_max\":%llu}", k ? "," : "",
                      d.names[k].c_str(), d.ranges[k].second, double(d.sum[k]) / double(d.fields),
                      (unsigned long long)d.max[k]);
        s += b;
    }
    ffcc::status::set("gc_dirty", (s + "]}").c_str());
}

}  // namespace

void snapshot_field(uint32_t field, int64_t tick)
{
    SnapProbe& s = g_snap;
    if (!s.read) {
        snap_read_env();
        g_dirty.on = std::getenv("FFCC_GC_DIRTY") != nullptr;
    }
    if (g_dirty.on)
        dirty_field();
    if (!s.log && !s.period && !s.cost)
        return;
    if (s.cost) {   // the budget: a snapshot of every native client, every field
        double a = qpc_us();
        uint64_t bytes = 0, clients = 0;
        static std::vector<uint8_t> blobs[kChans];
        for (int c = 0; c < kChans; ++c)
            if (native_chan(c) && nat::save(g_chan[c].in, blobs[c])) bytes += blobs[c].size(), ++clients;
        double b = qpc_us();
        std::vector<uint64_t> parts;
        uint64_t m;
        for (int c = 0; c < kChans; ++c)
            if (native_chan(c) && !blobs[c].empty()) nat::digest_blob(blobs[c].data(), blobs[c].size(), parts, &m);
        double e = qpc_us();
        if (clients) {
            ++s.cost_fields;
            s.cost_sum += b - a, s.cost_max = std::max(s.cost_max, b - a);
            s.digest_sum += e - b, s.digest_max = std::max(s.digest_max, e - b);
            s.cost_bytes_max = std::max(s.cost_bytes_max, bytes);
            s.cost_clients_max = std::max(s.cost_clients_max, clients);
        }
    }
    if (s.period > 0 && field % uint32_t(s.period) == 0)
        for (int c = 0; c < kChans; ++c)
            if (native_chan(c) && (s.chans >> c & 1)) snap_probe(c, field, tick);
    if (s.log)
        for (int c = 0; c < kChans; ++c)
            if (Chan* ch = native_chan(c)) {
                std::vector<uint64_t> parts;
                uint64_t m = 0;
                nat::digest(ch->in, parts, &m);
                std::fprintf(s.log, "%u %d %016llX %016llX\n", field, c + 1, (unsigned long long)nat::state_hash(ch->in),
                             (unsigned long long)m);
            }
    snap_status();
    if (s.log && field % 60 == 0) std::fflush(s.log);
}

}  // namespace ffcc::gba

// the probe (port/p6/rb.cpp, measurement only): every native client's snapshot saved and
// put back with the GameCube side. save: the clients saved (0 none), -1 when a GBA port runs emulated
// (mGBA's state is not part of the probe) or a client is not at a snapshot point.
extern "C" unsigned port_gba_ports(void);   // port/sdk/gba.cpp: the channel mask
extern "C" int port_gba_chan_present(int chan);   // port/sdk/gba.cpp: 0-3, and 4-7
namespace {
std::vector<uint8_t> g_rb_blob[ffcc::gba::kChans];
bool g_rb_saved[ffcc::gba::kChans];
}  // namespace

extern "C" int port_gba_rb_save(void)
{
    using namespace ffcc::gba;
    int n = 0;
    for (int c = 0; c < kChans; ++c) {
        g_rb_saved[c] = false;
        if (!port_gba_chan_present(c)) continue;
        Chan* ch = native_chan(c);
        if (!ch) return -1;
        if (!nat::save(ch->in, g_rb_blob[c])) return -1;
        g_rb_saved[c] = true;
        ++n;
    }
    return n;
}

extern "C" int port_gba_rb_restore(void)
{
    using namespace ffcc::gba;
    int n = 0;
    for (int c = 0; c < kChans; ++c) {
        if (!g_rb_saved[c]) continue;
        Chan* ch = native_chan(c);
        if (!ch || !nat::restore(ch->in, g_rb_blob[c].data(), g_rb_blob[c].size())) return -1;
        ++n;
    }
    return n;
}

extern "C" uint64_t port_gba_rb_digest(void)
{
    using namespace ffcc::gba;
    uint64_t h = 0;
    for (int c = 0; c < kChans; ++c)
        if (Chan* ch = native_chan(c)) {
            std::vector<uint64_t> parts;
            uint64_t m = 0;
            nat::digest(ch->in, parts, &m);
            h = (h ^ m) * 0x100000001b3ull;
        }
    return h;
}

// the "perturb" excursion's start: every native client's keys inverted (A, B, the D-pad) at once
extern "C" void port_gba_rb_perturb_keys(void)
{
    using namespace ffcc::gba;
    for (int c = 0; c < kChans; ++c)
        if (Chan* ch = native_chan(c)) nat::set_keys(ch->in, uint16_t(ch->keys ^ 0x00F3));
}

// port/p6/state.cpp: one client's P4 section, into a caller's buffer (the snapshot ring's slot);
// -1 when the port has no native client (emulated or none), 0 when it can't be saved now.
namespace ffcc::gba {
int rb_save_chan(int c, std::vector<uint8_t>& out)
{
    if (c < 0 || c >= kChans || !port_gba_chan_present(c)) return -1;
    Chan* ch = native_chan(c);
    if (!ch) return -1;
    return nat::save(ch->in, out) ? 1 : 0;
}
// The channels' bookkeeping (a section of its own; Chan holds a vector, so it is never restored
// raw): every plain field of each Chan, in order
void rb_backend_save(std::vector<uint8_t>& out)
{
    out.clear();
    auto put = [&](const void* p, size_t n) { out.insert(out.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); };
    for (const Chan& c : g_chan) {
        put(&c.active, sizeof c.active), put(&c.keys, sizeof c.keys), put(&c.wire_count, sizeof c.wire_count);
        put(&c.wire_crc, sizeof c.wire_crc), put(&c.t_cpu, sizeof c.t_cpu), put(&c.frames, sizeof c.frames);
        put(&c.iters, sizeof c.iters), put(&c.loads, sizeof c.loads), put(&c.full, sizeof c.full);
        put(&c.pad_late_n, sizeof c.pad_late_n), put(&c.pad_held, sizeof c.pad_held), put(&c.pad_keys, sizeof c.pad_keys);
        put(&c.ack_n, sizeof c.ack_n), put(&c.emu_loads, sizeof c.emu_loads), put(&c.handovers, sizeof c.handovers);
        put(&c.emu_prog, sizeof c.emu_prog), put(&c.ls_prog, sizeof c.ls_prog);
        put(&c.made, sizeof c.made);
    }
}
// Returns the bytes read, PORT_RB_SHORT (nothing restored) for a blob shorter than the format (port/p6/rb_section.h)
size_t rb_backend_restore(const uint8_t* p, size_t n)
{
    static thread_local std::vector<uint8_t> now;   // the format's length: the same fields, saved
    rb_backend_save(now);
    if (n < now.size()) return PORT_RB_SHORT;
    const uint8_t* const p0 = p;
    auto get = [&](void* d, size_t k) { std::memcpy(d, p, k), p += k; };
    for (Chan& c : g_chan) {
        get(&c.active, sizeof c.active), get(&c.keys, sizeof c.keys), get(&c.wire_count, sizeof c.wire_count);
        get(&c.wire_crc, sizeof c.wire_crc), get(&c.t_cpu, sizeof c.t_cpu), get(&c.frames, sizeof c.frames);
        get(&c.iters, sizeof c.iters), get(&c.loads, sizeof c.loads), get(&c.full, sizeof c.full);
        get(&c.pad_late_n, sizeof c.pad_late_n), get(&c.pad_held, sizeof c.pad_held), get(&c.pad_keys, sizeof c.pad_keys);
        get(&c.ack_n, sizeof c.ack_n), get(&c.emu_loads, sizeof c.emu_loads), get(&c.handovers, sizeof c.handovers);
        get(&c.emu_prog, sizeof c.emu_prog), get(&c.ls_prog, sizeof c.ls_prog);
        get(&c.made, sizeof c.made);
        // the state restored is from before this channel's instance was made: take the instance back
        // (the replay makes it again); FFCC_RB_GBA_KEEP_INSTANCE=1 keeps it (the control)
        static const bool keep = std::getenv("FFCC_RB_GBA_KEEP_INSTANCE") && !std::strcmp(std::getenv("FFCC_RB_GBA_KEEP_INSTANCE"), "1");
        if (c.in && !c.made && !keep) {
            nat::destroy(c.in);
            c.in = nullptr;
            ffcc::status::count("gba_rb", "instance_taken_back");
        }
    }
    return size_t(p - p0);
}
// the flips of the GBA sections, their owner's (state.cpp hand-encoded both once). The bookkeeping:
// channel 0's keys, in the live Chan.
bool rb_backend_plant(std::string& where)
{
    g_chan[0].keys ^= 0x0001;
    where = "channel 0 keys";
    return true;
}
// A client: the middle byte of its live EWRAM (the blob's EWRAM section is a delta against its baseline, so a
// byte flipped in the blob could land in the bitmap and the restore refuse it: the client's own memory instead,
// which its write watch and its next save see)
bool rb_plant_chan(int c, std::string& where)
{
    Chan* ch = (c >= 0 && c < kChans) ? native_chan(c) : nullptr;
    size_t n = 0;
    if (!ch || !nat::mem(ch->in, nat::Mem::Ewram, &n) || !n || !plant_ewram_flip(c, uint32_t(n / 2))) return false;
    where = "client " + std::to_string(c) + " ewram middle";
    return true;
}
// a client blob's process-independent digest (P4's per-section digest master: the header's host
// addresses out, the exec section address-free)
uint64_t rb_portable_digest(const uint8_t* blob, size_t n)
{
    uint64_t m = 0;
    return nat::digest_blob_portable(blob, n, &m) ? m : 0;   // across builds too
}
// the finished frames the holder's live snapshots of client c name (native.h retain_frames)
void rb_retain_chan(int c, const uint64_t* hashes, size_t n)
{
    if (Chan* ch = (c >= 0 && c < kChans) ? native_chan(c) : nullptr)
        nat::retain_frames(ch->in, hashes, n);
}
// the native clients' run time, summed (RunTimer above); measurement only
void set_run_timing(bool on) { g_run_timing = on; }
double run_us() { return g_run_us; }
bool rb_restore_chan(int c, const uint8_t* blob, size_t n)
{
    Chan* ch = (c >= 0 && c < kChans) ? native_chan(c) : nullptr;
    return ch && nat::restore(ch->in, blob, n);
}
}  // namespace ffcc::gba
// P6 (net.cpp): a GBA port whose native client hasn't started yet (the play-like boot's JoyBoot is still
// ahead): a snapshot from before the start can't be restored after it (the client's new fiber), so a
// session admits those ticks in lockstep
extern "C" int port_gba_rb_boot_pending(void)
{
    using namespace ffcc::gba;
    if (!wanted(nat::Program::Cli)) return 0;
    for (int c = 0; c < kChans; ++c)
        if (port_gba_chan_present(c) && !g_chan[c].active) return 1;
    return 0;
}
// P6 (net.cpp FFCC_NET_PLANT_GBA): the session's planted GBA desync
extern "C" int port_gba_plant_ewram_flip(int chan, unsigned offset)
{
    return ffcc::gba::plant_ewram_flip(chan, offset) ? 1 : 0;
}
namespace ffcc::gba {
// whether rb_restore_chan would take this blob, nothing changed (the client's instance and fiber still
// the blob's). The channel's bookkeeping (rb_backend_restore) is restored before the clients, so `active`
// is the live one here: a client absent now but in the blob is judged by its instance alone.
bool rb_can_restore_chan(int c, const uint8_t* blob, size_t n)
{
    if (c < 0 || c >= kChans || !g_chan[c].in) return false;
    return nat::can_restore(g_chan[c].in, blob, n);
}
uint64_t rb_digest_chan(int c)
{
    Chan* ch = (c >= 0 && c < kChans) ? native_chan(c) : nullptr;
    if (!ch) return 0;
    std::vector<uint64_t> parts;
    uint64_t m = 0;
    nat::digest(ch->in, parts, &m);
    return m;
}
}  // namespace ffcc::gba

extern "C" size_t port_gba_rb_bytes(void)
{
    size_t n = 0;
    for (int c = 0; c < ffcc::gba::kChans; ++c)
        if (g_rb_saved[c]) n += g_rb_blob[c].size();
    return n;
}
