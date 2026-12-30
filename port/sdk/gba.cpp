// port/sdk/gba.cpp: the SDK's GBA library on the embedded cores: the six GBA calls directly
// on them, wire time on virtual time,
// the decomp's src/gba read as the spec.
//
// The spec is FFCC-Decomp's src/gba (GBA.c, GBAXfer.c, GBARead.c, GBAWrite.c,
// GBAGetProcessStatus.c, GBAJoyBoot.c). What each call is on the JOY bus:
//   GBAGetStatus  0x00 POLL    1 byte out, 3 in: 00 04 JOYSTAT; status = JOYSTAT & 0x3A
//   GBAReset      0xFF RESET   as POLL
//   GBARead       0x14 READ    1 out, 5 in: 4 data bytes (wire order, to dst) + JOYSTAT
//   GBAWrite      0x15 WRITE   5 out (the 4 bytes at src), 1 in: JOYSTAT
// A reply of another shape, or none (no program, SIO not in JOY-bus mode), is GBA_NOT_READY with
// *status untouched (the SDK's ShortCommandProc / ReadProc / WriteProc); 00 04 is required of the
// short commands only. A call while another is in flight on the channel is GBA_BUSY.
//
// Time: a call runs its command at the caller's virtual time, or later if the
// channel's previous transfer ended less than the SDK's delay ago (SITransfer's `delay`: 60 µs,
// GBAInit; 8 ms before the JoyBoot's initial-code read, __GBASetDelay), then sleeps the calling
// thread until the transfer's end on a virtual-time alarm, as __GBASync sleeps until the SI
// interrupt. Wire time per command (Dolphin's SI bit-rate figures, to be re-measured on the oracle
// before M4: the design notes): GC -> GBA 200 kbit/s, GBA -> GC 250 kbit/s, + 20.5 µs of stop bits:
// POLL/RESET 6,338 ticks (156.5 µs), READ 8,930, WRITE 10,226. Without the sleep the four
// priority-8 JoyBus threads, which never sleep while their calls succeed, would starve the game
// under cooperative fibers. The cores are run to the command's tick first (port/gba/core.h), and
// to "now" at every VI field boundary (port_gba_field, main.cpp's retrace hook).
//
// Ports. FFCC_GBA_PORTS lists the controller ports (1-4, the console's numbering) holding a GBA,
// e.g. "1,2"; default none. A port without a GBA behaves exactly as P1's stubs did (GBA_NOT_READY
// at once, *status = 0, no time charged), so single player is unchanged. The SIProbe of a
// GBA port (port_si_probe, port/runtime) answers SI_GBA (0x00040000): in play always (a console
// GBA's BIOS answers the GameCube before any program runs); in comparison mode only while the
// program has SIO in JOY-bus mode, as the oracle's integrated GBA.
//
// GBAJoyBoot without a BIOS (the default: "the port's GBAJoyBoot loads the image itself
// (boot mode 1 at 0xC4, GBATEK's 'Joybus', inferred)"):
//   - on a core with no program: the SDK's validation, then the transfer's wire time charged to the
//     caller with the core not run (it is "in the BIOS": status, reset, status, the key read, one
//     write for the key, realLength / 4 data writes, the CRC write, the check read; realLength =
//     length rounded up to 8, at least 0x200), then the image as the BIOS would leave it in EWRAM:
//     the game's bytes (LoadBin's 0xAC-0xAF, 0xBD and 0xC8 are the game's), the SDK's word at 0xC4
//     (chan << 8, wire order: 00 chan 00 00), the boot mode 1 at 0xC4 (inferred), the race fix
//     (below), and word 0 rewritten as the BIOS does into `b 0xE0`; the core starts at 0x02000000
//     with SIO in JOY-bus mode, where the real BIOS hands over, and so reaches the image's JOY-bus
//     entry 0xE0 as on a console (measured, kBiosJoyBranch below: it used to start at 0xE0
//     itself), and the
//     SDK's tail runs over the emulated wire: poll until status is exactly 0x08 (an error bit 0x32
//     or 10 s: GBA_JOYBOOT_UNKNOWN_STATE), the 8 ms delay, read the initial code (the image's 0xAC
//     word), check it, write it back; *status = 0; GBA_READY.
//   - on a core running a program: the SDK's opening (status; reset, which must answer 0x08; status,
//     which must answer 0x18): the disc's client answers 08 08 28, so GBA_JOYBOOT_UNKNOWN_STATE
//     with *status 0x28, the path JoyBus::ThreadMain
//     expects. A program answering 0x18 would be asked for the BIOS's key next, which no program
//     can give: the port reads once and returns GBA_JOYBOOT_UNKNOWN_STATE.
// GBAGetProcessStatus: GBA_BUSY with the SDK's percentage while a JoyBoot runs (curOffset over
// realLength, scaled over 5,500 ms as GBAGetProcessStatus.c does), GBA_BUSY while any call is in
// flight on the channel, else GBA_READY.
//
// With the BIOS (FFCC_GBA_BIOS = the player's dump, which read_config checks
// against the [gba_bios] pin's SHA-1 and refuses otherwise: status gba_bios_refused, and the run goes
// on as without one): every core maps the real BIOS (port/gba/core.h) and powers on into it, except
// comparison mode's preload route, which loads the client over it. FFCC_GBA_BOOT picks GBAJoyBoot:
//   fast (default: play keeps the fast load): on a core with no program the load above
//     (hle_boot), the BIOS still mapped for the client's sound and its HardReset; on a running program
//     the SDK's own path (sdk_boot: its opening meets the client's 08 08 28, ret 3, as before).
//   real (play's --gba-real-boot, run.py's real-boot scenarios): always the SDK's own path,
//     the decomp's src/gba/GBAJoyBoot.c step by step on the wire model, with the DSP's key step
//     (GBAKey.c's task) on the host (joyboot_keys, from the game's own ucode: the design notes). The
//     BIOS takes the image, checks it, hands over at 0x02000000; the minigame's HardReset reboots the
//     BIOS, which then takes mgrNN.bin the same way.
// Without the BIOS FFCC_GBA_BOOT=real is ignored (status gba_boot "fast").
//
// Comparison mode (FFCC_GBA_COMPARE=1; off in play: "both sides preload the disc's client at
// power-on, with the connection-race fix on"): main.cpp reads dvd/gba/ffcc_cli.bin from the
// pinned disc and hands it to port_gba_preload_client; every GBA port's core starts it at virtual
// tick 0 (power-on), the raw image with the race fix, at 0x020000C0, mGBA's own multiboot start, as
// the oracle's HLE BIOS does. The game's GBAJoyBoot then meets a running client.
//
// The connection-race fix (the notes on the game's own bugs; M5: on in play and in comparison mode;
// FFCC_GBA_RACE_FIX=0 turns it off): the client's Link_Recv step-6 path (GBA 0x02002504-0x0200251B,
// 24 bytes) rewritten to also empty the transmit queue when the link is established
// (sTxCount = 0, link.c:80, at 0x03000190: Link_Write's literal at 0x020026C4). Written here from
// the client's own disassembly (race_fix() below); applied only if the 24 bytes there are the
// original ones; the result equals the oracle's fixed client byte for byte (link_tests checks its
// SHA-1), which M4's GBA-side CRCs need.
#include <dolphin/gba.h>
#include <dolphin/os.h>
#include <dolphin/si.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../gba/core.h"
#include "../runtime/rows.h"
#include "../status.h"
#include "port_sdk.h"
#include "../p6/rb_section.h"

namespace ffcc::runtime {
long long current_row();   // port/runtime/runtime.cpp: the row whose frame runs (-1 before row 0)
}

namespace {

namespace core = ffcc::gba;
constexpr int kCh = core::kChans;   // per-channel state: 0-3 the GameCube's ports, 4-7 players 5-8's

constexpr int64_t kTB = core::kTimebaseHz;
constexpr int64_t us(int64_t v) { return v * kTB / 1000000; }
constexpr int64_t ms(int64_t v) { return v * (kTB / 1000); }
constexpr int64_t kSdkDelay = us(60);   // GBAInit: gba->delay = OSMicrosecondsToTicks(60)

// Wire time of one command in timebase ticks.
constexpr int64_t wire_ticks(int cmd) {
    const int64_t gc = cmd == core::kJoyWrite ? 5 : 1;
    const int64_t gba = cmd == core::kJoyRead ? 5 : cmd == core::kJoyWrite ? 1 : 3;
    return gc * 8 * kTB / 200000 + gba * 8 * kTB / 250000 + 20500 * kTB / 1000000000;
}
static_assert(wire_ticks(core::kJoyPoll) == 6338 && wire_ticks(core::kJoyReset) == 6338, "JOY bus timing");
static_assert(wire_ticks(core::kJoyRead) == 8930 && wire_ticks(core::kJoyWrite) == 10226, "JOY bus timing");

struct Chan {
    OSAlarm alarm;   // first: the handler gets the OSAlarm*
    OSThreadQueue queue;
    bool fired;
    bool busy;               // a call in flight (the SDK's gba->callback != NULL)
    int64_t last_end;        // when the previous transfer ended (SITransfer's delay counts from it)
    int64_t delay;           // the SDK's delay before the next transfer
    // the JoyBoot in progress (GBAGetProcessStatus)
    bool booting;
    int64_t boot_begin;
    uint32_t boot_cur, boot_len;
    // hle_boot's modelled transfer, its first image write at xfer_t0 and its end at
    // xfer_t1 (timebase ticks; t1 <= t0: none), read only by port_gba_boot_view (the panes' status)
    int64_t xfer_t0, xfer_t1;
    // the last JoyBoot's opening on a running program: the statuses of status, reset, status
    int open_n;
    int real_boots;          // real JoyBoots that reached their transfer (sdk_boot: the oracle's k-th boot)
    uint8_t open_st[3];
    // the shared SI bus (below), in CPU ticks
    int64_t last_end_cpu;    // this channel's last transfer's completion
    // the SDK's SI type cache (SIBios.c SIGetType): Type[chan], TypeTime[chan]
    int64_t type_time;       // when the last type probe was issued (timebase ticks)
    int64_t probe_end_cpu;   // the probe in flight ends here (Type reads BUSY until then)
    uint32_t type_result;    // what the last probe answered: SI_GBA or SI_ERROR_NO_RESPONSE
};

Chan g_chan[kCh];
std::vector<int64_t> g_hook_phase;   // the oracle's row hooks in their fields (the SI replay, below)
std::vector<int64_t> g_calc;         // per row: the oracle's CGbaPcs::calc after its hook, CPU ticks (-1: none)
long long g_hook_row = -1;           // the last row hook the replay ran, and where the port's clock stood
int64_t g_hook_tb = 0;

// FFCC_GBA_CALC_REPLAY (port_gba_calc_hook, below): "FFCCALC1", u32 version 1, u32 rows, then i64 per row
void load_calc_replay(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) {
        ffcc::status::set("gba_calc_replay_error", "cannot open FFCC_GBA_CALC_REPLAY");
        return;
    }
    char magic[8];
    uint32_t ver = 0, n = 0;
    if (std::fread(magic, 1, 8, f) != 8 || std::memcmp(magic, "FFCCALC1", 8) || std::fread(&ver, 4, 1, f) != 1 ||
        std::fread(&n, 4, 1, f) != 1 || ver != 1) {
        ffcc::status::set("gba_calc_replay_error", "not an FFCCALC1 file");
        std::fclose(f);
        return;
    }
    g_calc.resize(n);
    if (n && std::fread(g_calc.data(), 8, n, f) != n) {
        g_calc.clear();
        ffcc::status::set("gba_calc_replay_error", "short file");
    }
    std::fclose(f);
    ffcc::status::set("gba_calc_replay_rows", (long long)g_calc.size());
}

// ---- the SDK's type cache on the GBA channels, comparison mode (SI log v3; the design notes) -----
// Measured on the oracle (all seven GBA scenarios): a GBA channel is probed only at the boot, by
// SIInit (channel 0 at 0.38 field after the GBAs' power-on, unanswered; channel 1 at 1.22, answered),
// the PAD library's first type callback (channel 0, 3.2 fields) and the first __GBATransfer (just
// before row 0's hook); after that every SIGetType on a GBA channel returns the cached GBA with no bus
// traffic (the polled-channel branch of SIBios.c's SIGetType: the type returned and its time
// refreshed; inferred from the counts). The empty channels' probes take no bus time there (a GBA
// command starts 1.8 us after one issued on a free bus). So: the boot's commands (the log's JOY
// records before row 0's hook) are replayed at their ticks, answered only where the oracle's were;
// the first SIGetType after them probes as SIBios.c does (a probe in flight reads BUSY; an older type
// than 75 ms answers BUSY; the probe's SITransfer delay is 65 us); from its answer on the channel is
// polled. FFCC_GBA_SDK_TYPES=0: off (the control).
struct Pending {
    int64_t tick;        // timebase ticks (the port's clock)
    uint8_t cmd;
    bool reach;          // false: the oracle's command went unanswered, the core doesn't see it
    bool probe;          // a type probe: its answer sets the type
    bool runtime;        // SIGetType's own probe (its GBA answer makes the channel polled)
    int64_t cpu;         // the same in GameCube CPU ticks (the oracle's resolution)
};

// ---- Dolphin's GBA sync (comparison mode with a v3+ log; FFCC_GBA_DOLPHIN_SYNC=0: off) ---------
// With Dolphin's mCoreSync on the cores (core::use_dolphin_sync: an early exit at every audio sample,
// none at the sync point) and the first device event at the measured tick, mp2_linkup's commands
// equal the oracle's to #3,455 / #3,177 (ports 0 / 1; the cores synced exactly with an early exit at
// the sync point: #260 / #487), and the GBA cores' CRCs to row 18 (row 1) in mp2_linkup,
// mp2_dungeon and mp2_gba_menus. Without the audio-sample exits (no early exit at all): #34.
// Read in Dolphin's HW/SI/SI_DeviceGBAEmu.cpp and HW/GBACore.cpp (a tool, read to learn): the core
// runs only at its device's events, each a RunUntil(t) that leaves it where the cycles it ran end
// (a halted CPU runs on to its wake-up: no early exit): every 1 ms from the device's creation (the
// GBAs' power-on), the keys of the last SI poll taken there; at a JOY command at T, RunUntil(T), the
// command, then RunFor(the transfer time) from wherever the core stands, its next 1 ms event at T +
// transfer + 1 ms; and every other GBA device at that command: RunUntil(T + transfer), its next event
// at T + transfer + 1 ms. Nothing else moves a core: a trace row or a field reads it where it is.
bool g_dsync = false;
int64_t g_dev_next[kCh];             // each GBA device's next 1 ms event (CPU ticks)
uint16_t g_cur_keys[kCh];
constexpr int64_t kSyncCpu = 486000;   // Dolphin's GetSyncInterval: ticks per second / 1000
std::vector<Pending> g_pending[kCh];
bool g_sdk_types = false;     // comparison mode with a v3 log, not the bus model
// The empty channels' answers (comparison mode with a v3 log; FFCC_GBA_EMPTY_REPLAY=0: off): the
// oracle's JoyBus thread of an empty port makes its first SIProbe there after row 0's hook
// (mp2_gba_artifacts: at field 102.01, 0.92 field after the hook; the calls before it, SIInit's, the
// PAD library's and CPad::Frame's, answered 0x08 at the boot and BUSY around the hook), so its
// m_padType stays 0 through row 0; the port's thread runs before the hook (game code takes no time)
// and set it to 0x40. Until the oracle's first "no response" on the channel after the boot (an
// SIGetType returning 0x08 with row >= 1), SIProbe there answers BUSY, as the oracle's did.
int64_t g_empty_first[kCh];     // that SIGetType's return tick (oracle CPU ticks; 0: none)
bool g_empty_replay = true;
bool g_cpu_replay = true;     // FFCC_GBA_CPU_REPLAY=0: the oracle's CPU-busy windows off (cpu_hold, below)
bool g_shared = false;        // FFCC_GBA_SHARED_BUS=1: the oracle's bus arbitration in the per-channel model
bool g_si_gaps = false;       // FFCC_GBA_SI_GAPS=1: the SI replay's gaps and anchor there too
bool g_polled[kCh];
uint32_t g_type_boot[kCh];      // the cached type before the first runtime probe
std::vector<std::array<int64_t, 3>> g_boot_cmds;   // (chan, cmd | reached << 8, oracle CPU tick)
void si_log(int chan, int cmd, int n, int64_t start, int64_t end, uint32_t data);
bool g_hook_on = true;
long long g_hook_shift = 0;

// ---- the shared SI bus (measured on the oracle: W3's SI command log of mp2_linkup and
// mp4_field, tools/dolphin/si_log.py, CPU ticks at 486 MHz = 12 timebase ticks) --------------------
// Wire time per command (median completion - start): status/reset 76,062, read 107,166, write
// 122,718 (the bit-rate model's 6,338 / 8,930 / 10,226 timebase ticks + a half). Transfers on all
// channels share one bus: a channel's command starts no earlier than the previous transfer's
// completion on any channel + 626 (the hand-over; 0->1, 1->2, 2->3, 3->0: 626; mp2's 1->0: 654, i.e.
// +14 per channel without a GBA skipped on the way round); a channel's own next command no earlier
// than its last completion + the SDK's delay (60 us) + 868 (measured: same-port gaps with nothing
// between, median 30,028 = 29,160 + 868). Commands are served in request order (a reservation at
// the request), which gives the oracle's round-robin.
constexpr int64_t kCpu = 12;
constexpr int64_t kHandoverCpu = 626, kSkipCpu = 14, kDelayLatencyCpu = 868;
int64_t g_bus_free_cpu = INT64_MIN / 4;
int g_bus_chan = -1;

constexpr int64_t wire_cpu(int cmd) {
    return cmd == core::kJoyRead ? 107166 : cmd == core::kJoyWrite ? 122718 : 76062;
}
int64_t cpu_to_tb(int64_t cpu) { return (cpu + kCpu - 1) / kCpu; }

// ---- M2 (f): the bulk LINK_DATA monitor --------------------------------------------------------
// Reads the words the GameCube writes and the GBA answers on each channel the way the client's
// Xfer_Receive does (xfer.c: op 0x0B with the kind in bits 6-7: 0 = the transfer header (type and
// block count; size; CRC), 1 = a block header (rows and size; index and CRC), 2 = 3 data bytes),
// and the client's LINK_ACK (op 6, byte 1 = the type) / LINK_NAK (op 7). When a transfer's blocks
// are all ACKed, the bytes that went over the wire are compared with the client's buffer in EWRAM
// (USA: DOWNLOAD_START 0x02034000 for types 0/1, LIST_START 0x02038800 for 3 and 6-9,
// DETAIL_START 0x0203B800 for 2; gba/src/cli/main/xfer.h) and with the GameCube's source buffer
// (the game-side source hook: JoyBus's m_fileBaseA/B or m_letterBuffer[port], game_link.cpp).
// Status map gba_xfer: "pN.tT.done|acked|blocks|nak|equal_gba|equal_gc" counters. Planted control
// FFCC_GBA_PLANT_BAD_CRC=T: the first block header CRC word of a type-T transfer reaches the GBA
// with its CRC low byte flipped (the client must NAK it).
struct Xfer {
    int hdr = 0;            // header words seen (0-2)
    int type = -1;
    int blocks = 0;         // the header's block count
    uint32_t size = 0;      // the header's total size
    int bhdr = 0;           // block header words seen (0-1)
    uint32_t bsize = 0;     // this block's size
    uint32_t bgot = 0;      // data bytes of this block taken
    int acked = 0, nak = 0;
    std::vector<uint8_t> bytes;   // what went over the wire, in order
    bool planted = false;
};
Xfer g_xfer[kCh];
int g_plant_crc_type = -2;   // -2 unread, -1 none
port_gba_source_fn g_source = nullptr;
port_gba_observer g_observer = nullptr;

// the same counters for tests (port_gba_xfer_stats): done, blocks, acked, nak, equal_gba, equal_gc
long long g_xstat[kCh][10][6];

void xfer_count(int chan, int type, const char* what, long long n = 1) {
    static const char* const kNames[6] = {"done", "blocks", "acked", "nak", "equal_gba", "equal_gc"};
    for (int i = 0; i < 6; ++i)
        if (type >= 0 && type < 10 && !std::strcmp(what, kNames[i])) g_xstat[chan][type][i] += n;
    char k[48];
    std::snprintf(k, sizeof k, "p%d.t%d.%s", chan + 1, type, what);
    ffcc::status::count("gba_xfer", k, n);
}

uint32_t xfer_dest(int type) { return type <= 1 ? 0x02034000u : type == 2 ? 0x0203B800u : 0x02038800u; }

void xfer_done(int chan, Xfer& x) {
    xfer_count(chan, x.type, "done");
    xfer_count(chan, x.type, "blocks", x.blocks);
    xfer_count(chan, x.type, "acked", x.acked);
    const uint32_t n = uint32_t(x.bytes.size());
    bool eq_gba = n == x.size && n > 0;
    for (uint32_t i = 0; eq_gba && i < n; ++i) eq_gba = core::read8(chan, xfer_dest(x.type) + i) == x.bytes[i];
    if (eq_gba) xfer_count(chan, x.type, "equal_gba");
    const uint8_t* src = nullptr;
    uint32_t src_size = 0;
    if (g_source && g_source(chan, x.type, &src, &src_size) && src && src_size == n &&
        std::memcmp(src, x.bytes.data(), n) == 0 && eq_gba)
        xfer_count(chan, x.type, "equal_gc");
}

// A word the GameCube wrote (wire order); may plant the control's CRC flip in `w` before it goes out.
void xfer_out(int chan, uint8_t w[4]) {
    if ((w[0] & 0x3F) != 0x0B) return;
    Xfer& x = g_xfer[chan];
    const int kind = w[0] >> 6;
    const uint32_t value = w[2] | uint32_t(w[3]) << 8;
    if (kind == 0) {
        if (x.hdr == 0 || x.hdr > 2) {
            x = Xfer{};
            x.type = w[1];
            x.blocks = int(value);
            x.hdr = 1;
        } else if (x.hdr == 1) {
            x.size = value;
            x.hdr = 2;
        } else {
            x.hdr = 3;   // the CRC: the header is complete
        }
    } else if (kind == 1) {
        if (x.bhdr == 0) {
            x.bsize = value;
            x.bgot = 0;
            x.bhdr = 1;
        } else {
            x.bhdr = 0;
            if (g_plant_crc_type == -2) {
                const char* p = std::getenv("FFCC_GBA_PLANT_BAD_CRC");
                g_plant_crc_type = p && *p ? std::atoi(p) : -1;
            }
            // (unset, -1 matched a transfer whose header was never seen, type -1, so the
            // control fired in plain runs, on a JoyBoot word that happened to parse as a block CRC)
            if (g_plant_crc_type >= 0 && g_plant_crc_type == x.type && !x.planted) {
                x.planted = true;
                w[2] ^= 0x01;
                ffcc::status::count("gba_xfer", "planted_bad_crc");
            }
        }
    } else if (kind == 2) {
        for (int i = 1; i < 4 && x.bgot < x.bsize; ++i, ++x.bgot) x.bytes.push_back(w[i]);
    }
}

// A word the GBA answered.
// The link-up hold (comparison mode on the BIOS route): FFCC_GBA_LINK_HOLD
// "PORT:ROW,.." (tools/port/corpus.py from emu/corpus/<name>/link_hold.toml: the oracle's first row
// with that port's JoyBus thread linked, state 6). The link comes up when the GameCube reads the
// GBA's last ACK of its first data file (JoyBus state 0x16, SendDataFile's 1: the map); that read's
// result reaches the game no earlier than the oracle's row shows the link, as the load replay
// holds a DVD completion to its row (the same kind of device-timing replay): the oracle's bus
// stalls in the bulk transfer, which the port's wire model leaves out, brought the link up 5 rows
// later there.
int g_hold_row[kCh] = {-1, -1, -1, -1, -1, -1, -1, -1};   // the oracle's link-up row per channel (-1: none)
bool g_hold_pending[kCh], g_hold_done[kCh];

void xfer_in(int chan, const uint8_t w[4]) {
    Xfer& x = g_xfer[chan];
    const int op = w[0] & 0x3F;
    if (op == 6 && x.type >= 0 && w[1] == x.type) {
        if (++x.acked == x.blocks) {
            if (!g_hold_done[chan] && g_hold_row[chan] >= 0) g_hold_pending[chan] = true;   // the first file's last ACK
            g_hold_done[chan] = true;
            xfer_done(chan, x);
            x.type = -1;
            x.hdr = 0;
        }
    } else if (op == 7 && x.type >= 0) {
        ++x.nak;
        xfer_count(chan, x.type, "nak");
    }
}

bool g_cfg_read = false;
unsigned g_mask = 0;       // channels with a GBA
// FFCC_GBA_PORTS 5-8 (players 5-8's GBAs, bits 0-3 = ports 5-8), read here, used only
// with max_players 8 (port/p7/seats_link.cpp makes the second JoyBus then); the second JoyBus's
// calls arrive with its channels 0-3 and are moved to 4-7 by the registered chan base. Until the
// cores have 8 channels (L1's next step) channels 4-7 hold no GBA: GBA_NOT_READY at once.
unsigned g_upper_mask = 0;
int (*g_link_chan_base)(void) = nullptr;
s32 link_chan(s32 chan) { return g_link_chan_base && chan >= 0 && chan < 4 ? chan + g_link_chan_base() : chan; }
bool g_compare = false;
// The oracle's bus model (work in progress: FFCC_GBA_BUS_MODEL=1, comparison mode only): the
// shared SI bus, the SDK's type probes, the 1 ms core sync grid, the SI replay. Off, every mode uses
// the per-channel model (transfer_play) and comparison mode keeps only the hook replay.
// Measured with it on (the re-recorded references, the replayed fields): mp2_linkup equal, mp4_field
// to 3,187, but mp2_dungeon 943 and mp2_gba_menus 2,083 (CPad::Frame's SIProbe answers BUSY while a
// type probe is in flight once the SI replay's command match ends, ~189 commands a port).
bool g_bus = false;
bool bus_model() { return g_compare && g_bus; }
bool g_race_fix = true;
bool g_powered = false;
bool g_real_boot = false;   // FFCC_GBA_BOOT=real (or preload_real) with the BIOS loaded (the header)
bool g_preload_real = false;   // FFCC_GBA_BOOT=preload_real: comparison mode's preload kept
// The option gba_fast_boot (port/options.cpp): on, hle_boot's image transfer ends as soon
// as the game is ready for a GBA (its title up; hle_boot), the BIOS's intro cut short; off (every run that names
// none, so the corpus and every comparison): the transfer's wire time as before. Ignored in comparison mode and on
// the real boot (FFCC_GBA_BOOT=real: the console's own path). Read from its env var, the option's one source
// (options.cpp init), so the unit tests that link this file without the registry see it too.
bool g_fast_boot = false;
int (*g_boot_ready)(void) = nullptr;   // gba_fast_boot's "the game is ready for a GBA" (game_link.cpp registers it)
std::vector<uint8_t> g_client;   // comparison mode's preload (the disc's ffcc_cli.bin)
// M4's `link_late` control (tools/port/corpus.py --tag multiplayer; G4's load-replay skew
// control is the model): FFCC_GBA_LINK_LATE=N releases the N-th data transfer of the run (a JOY
// read or write, 1-based, every channel counted; the status polls in between don't count) one trace
// row late: its caller sleeps 2 VI fields more after the wire time. Off (0) by default; the
// transfer's bytes are unchanged, only when its caller resumes moves.
constexpr int64_t kRowTicks = 2 * kTB * 1001 / 60000;   // one row = one logic frame = 2 VI fields
long long g_xfers = 0, g_late_n = 0;
int g_late_fired = 0;

int64_t now() { return port_vtime_since_boot(); }

// ---- the GBAs' keys (M1's replay half; the one entry point M1's live path feeds too) -------------
// A key change takes effect at its virtual tick: the core is run to that tick, gets the keys, runs
// on (sync_to). The replay (FFCC_GBA_KEY_REPLAY, tools/port/run.py gba_key_replay: FFCCGBK1, one
// event per change of a GBA port's keys at its SI poll's tick, as Dolphin's GBA device reads them
// with GetData at every poll) is loaded once; port_gba_set_keys adds events (a live pad: now).
struct KeyEvent {
    int64_t tick;
    uint16_t keys;
};
std::vector<KeyEvent> g_keys[kCh];
size_t g_key_next[kCh];
uint64_t g_keys_applied = 0;
std::vector<KeyEvent> g_src[kCh];   // the key replay as the sim step's source (read-only after load)
size_t g_src_next[kCh];             // taken so far (the step's cursor: never restored, the driver's own)

}  // namespace
// port/p6/sim.cpp defines port_sim_on; a build of this file without it (tools/port/link_tests.py,
// bios_tests.py) links this default instead: no sim step, the replay stays the queue's
extern "C" int port_sim_on_default(void) { return 0; }
#pragma comment(linker, "/alternatename:port_sim_on=port_sim_on_default")
namespace {

void load_key_replay(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (f) std::setvbuf(f, nullptr, _IOFBF, 1u << 20);   // big reads at low I/O priority (tools/port/lowio_scan.py)
    if (!f) {
        ffcc::status::set("gba_key_replay_error", "cannot open FFCC_GBA_KEY_REPLAY");
        return;
    }
    char magic[8];
    uint32_t ver = 0, count = 0, mask = 0;
    if (std::fread(magic, 1, 8, f) != 8 || std::memcmp(magic, "FFCCGBK1", 8) || std::fread(&ver, 4, 1, f) != 1 ||
        std::fread(&count, 4, 1, f) != 1 || std::fread(&mask, 4, 1, f) != 1 || ver != 1) {
        ffcc::status::set("gba_key_replay_error", "not an FFCCGBK1 file");
        std::fclose(f);
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        int64_t tick;
        uint8_t chan, pad;
        uint16_t keys;
        if (std::fread(&tick, 8, 1, f) != 1 || std::fread(&chan, 1, 1, f) != 1 || std::fread(&pad, 1, 1, f) != 1 ||
            std::fread(&keys, 2, 1, f) != 1)
            break;
        if (chan < kCh) g_keys[chan].push_back({tick, keys});
    }
    std::fclose(f);
    for (auto& v : g_keys)
        std::stable_sort(v.begin(), v.end(), [](const KeyEvent& a, const KeyEvent& b) { return a.tick < b.tick; });
    ffcc::status::set("gba_key_events", (long long)count);
    if (port_sim_on()) {   // the sim step's source; what is due before the next boundary stays queued
        const int64_t next = port_vtime_next_field();
        for (int c = 0; c < kCh; ++c) {
            auto& q = g_keys[c];
            auto cut = std::lower_bound(q.begin(), q.end(), next, [](const KeyEvent& e, int64_t v) { return e.tick < v; });
            g_src[c].assign(cut, q.end());
            q.erase(cut, q.end());
        }
    }
}

// ---- when a core runs (the oracle's model, Dolphin 2609b's integrated GBA, read to learn and
// measured with W3's SI log): a GBA runs only as far as the GameCube tells it: to each JOY command's
// start (the command, then its transfer time) and at a time sync every 1 ms of GameCube time, which
// also carries the keys polled since. So at any other moment (a VI field, a trace row, an SIProbe)
// the core stands at the last 1 ms point, and a key change takes effect at the first sync point
// after its poll. The 1 ms grid counts from the GBAs' power-on. In comparison mode the GBAs are
// powered kOracleLag after the port's tick 0: the oracle's emulated time, which its GBAs follow from
// its tick 0, is about 5 fields behind its VI count, which the port's fields follow (measured: its
// GBA frame counter reads 101 at row 0, VI 106; its first JoyBus command at its tick 819,662,486 =
// 101.09 fields, at VI 106 in its trace: its boot counts 10 half-fields in its first 5 fields). The
// SI replay anchors the exact phase (bus_reserve's first command). A version 2 SI log also gives
// the oracle's VI field ends (0xFE markers, at 0.959 field of its tick grid, +-10 ticks): with one,
// the lag is 5 fields + the rest of that field (g_oracle_extra), so that the oracle's field ends
// fall on the port's and the hook replay's phases, the SI replay and the cores share one clock.
constexpr int64_t kSyncTicks = 40500;               // 1 ms
constexpr int64_t kOracleLag = 5 * 675675;           // comparison mode's power-on tick
int64_t g_oracle_extra = 0;                          // + this with a v2 SI log (timebase ticks)
int64_t g_power_on = 0;                              // the cores' power-on tick (the grid's origin)
int64_t g_anchor_oracle_cpu = -1;                    // the oracle's first command (CPU ticks)

int64_t grid_floor(int64_t t) {
    const int64_t d = t - g_power_on;
    return d <= 0 ? t : g_power_on + d / kSyncTicks * kSyncTicks;
}

// The core to `t`: `exact` for a JOY command (the core runs to its very tick), else to the last
// 1 ms sync point at or before t; key changes due take effect at their first sync point.
// Dolphin's GBA sync (the section above): the keys of the last poll at or before tick t.
void keys_upto(int chan, int64_t t_tb) {
    auto& ev = g_keys[chan];
    size_t& i = g_key_next[chan];
    while (i < ev.size() && ev[i].tick <= t_tb) {
        g_cur_keys[chan] = ev[i].keys;
        ++g_keys_applied;
        ++i;
    }
    core::set_keys(chan, g_cur_keys[chan]);
}
// A device's 1 ms events up to CPU tick `upto`.
void dev_events(int chan, int64_t upto) {
    while (g_dev_next[chan] <= upto) {
        const int64_t t = g_dev_next[chan];
        keys_upto(chan, t / kCpu);
        core::sync_cpu(chan, t);
        g_dev_next[chan] = t + kSyncCpu;
    }
}
// A JOY command at CPU tick T on `chan` (reach: the GBA sees it; false only for the boot's commands
// the oracle's GBA left unanswered).
int dev_command(int chan, int cmd, uint8_t io[5], int64_t T, bool reach) {
    for (int k = 0; k < 4; ++k)
        if (g_mask >> k & 1) dev_events(k, T);
    keys_upto(chan, T / kCpu);
    core::sync_cpu(chan, T);
    const int n = reach ? core::joy(chan, cmd, io, 0) : 0;   // joy's own sync: a no-op (tick 0)
    const int64_t tr = wire_cpu(cmd);
    core::sync_cpu(chan, core::clock_cpu(chan) + tr);   // RunFor(the transfer time)
    g_dev_next[chan] = T + tr + kSyncCpu;
    for (int k = 0; k < 4; ++k) {
        if (k == chan || !(g_mask >> k & 1)) continue;
        keys_upto(k, T / kCpu);
        core::sync_cpu(k, T + tr);
        g_dev_next[k] = T + tr + kSyncCpu;
    }
    ffcc::status::count("gba_dsync", "command");
    return n;
}

void sync_to(int chan, int64_t t, bool exact = false) {
    auto& ev = g_keys[chan];
    size_t& i = g_key_next[chan];
    if (g_dsync) {   // Dolphin's: the commands due, then the device events; the core stays where they leave it
        auto& pend = g_pending[chan];
        while (!pend.empty() && pend.front().tick <= t) {
            const Pending p = pend.front();
            pend.erase(pend.begin());
            uint8_t io[5] = {};
            const int n = dev_command(chan, p.cmd, io, p.cpu, p.reach);
            g_chan[chan].last_end = cpu_to_tb(p.cpu + wire_cpu(p.cmd));
            g_chan[chan].last_end_cpu = std::max(g_chan[chan].last_end_cpu, p.cpu + wire_cpu(p.cmd));
            if (p.probe) {
                const bool gba = n == 3 && io[0] == 0x00 && io[1] == 0x04;
                g_chan[chan].type_result = gba ? uint32_t(SI_GBA) : uint32_t(SI_ERROR_NO_RESPONSE);
                if (gba && p.runtime) g_polled[chan] = true;
                if (!p.runtime) g_chan[chan].type_time = p.tick;
            }
            si_log(chan, p.cmd, n, p.cpu, p.cpu + wire_cpu(p.cmd), io[2]);
            ffcc::status::count("gba_sdk_types", p.probe ? "probe" : "boot_command");
        }
        dev_events(chan, t * kCpu);
        return;
    }
    if (!bus_model()) {   // every key change at its own tick, the core to t
        auto keys_to = [&](int64_t u) {
            while (i < ev.size() && ev[i].tick <= u) {
                core::sync(chan, ev[i].tick);
                core::set_keys(chan, ev[i].keys);
                ++g_keys_applied;
                ++i;
            }
            core::sync(chan, u);
        };
        auto& pend = g_pending[chan];
        while (!pend.empty() && pend.front().tick <= t) {   // the SDK's boot commands and probes due
            const Pending p = pend.front();
            pend.erase(pend.begin());
            keys_to(p.tick);
            uint8_t io[5] = {};
            const int n = p.reach ? core::joy(chan, p.cmd, io, p.tick) : 0;
            const int64_t wire = wire_cpu(p.cmd) / kCpu;
            g_chan[chan].last_end = p.tick + wire;   // SI's XferTime: the next delay counts from here
            if (p.probe) {
                const bool gba = n == 3 && io[0] == 0x00 && io[1] == 0x04;
                g_chan[chan].type_result = gba ? uint32_t(SI_GBA) : uint32_t(SI_ERROR_NO_RESPONSE);
                if (gba && p.runtime) g_polled[chan] = true;
                if (!p.runtime) g_chan[chan].type_time = p.tick;
            }
            si_log(chan, p.cmd, n, p.tick * kCpu, (p.tick + wire) * kCpu, io[2]);
            ffcc::status::count("gba_sdk_types", p.probe ? "probe" : "boot_command");
        }
        keys_to(t);
        return;
    }
    const int64_t target = exact ? t : grid_floor(t);
    while (i < ev.size() && ev[i].tick <= target) {
        const int64_t at = std::min(target, grid_floor(ev[i].tick + kSyncTicks - 1));
        core::sync(chan, at);
        core::set_keys(chan, ev[i].keys);
        ++g_keys_applied;
        ++i;
    }
    core::sync(chan, target);
}

void load_si_replay(const char* path);   // below (the SI replay)

int64_t bus_reserve(int chan, int64_t ready, int64_t wire, int cmd, long long bus_k = -2);   // below (the shared SI bus)
long long replay_ready(int chan, int cmd);   // below (the BIOS route's SI replay)
// The BIOS route's SI replay (replay_ready) is experimental and off: FFCC_GBA_BIOS_REPLAY=1 turns it on.
// Measured on mp2_joyboot: with it the two boots take the oracle's 24.535 s to the
// microsecond, but both BIOSes then refuse the image after the transfer (status 08 after 25-40 ms,
// no hand-over, word 0 unpatched) where the oracle's accept it; cause not found (GBA-side timing).
bool bios_replay() {
    static const bool on = [] { const char* p = std::getenv("FFCC_GBA_BIOS_REPLAY"); return p && *p == '1'; }();
    return on && g_real_boot && g_si_gaps;
}

// SIBios.c's SIGetType on a GBA channel in comparison mode (the section on the type cache, above),
// after sync_to(chan, now()): the type, BUSY, or no response.
uint32_t sdk_get_type(int chan) {
    Chan& c = g_chan[chan];
    const int64_t t = now();
    if (t * kCpu < c.probe_end_cpu) return uint32_t(SI_ERROR_BUSY);   // a probe in flight
    const uint32_t type = c.type_result;
    // Si.poll's branch: the type, its time refreshed. The preload route's model: its client answers
    // every transfer, which keeps the type fresh either way. The BIOS route takes SIBios.c's own rule
    // (complete_type below): its GBA answers only in the BIOS's JOY-bus windows
    if (g_polled[chan] && !g_real_boot) {
        c.type_time = t;
        return type;
    }
    const int64_t diff = t - c.type_time;
    if (diff <= ms(50) && type != uint32_t(SI_ERROR_NO_RESPONSE)) return type;
    // a probe: SITransfer with 65 us from the channel's last completion (XferTime)
    int64_t start = std::max(t, c.last_end + us(65));
    int64_t start_cpu = start * kCpu;
    c.probe_end_cpu = (start + wire_cpu(core::kJoyPoll) / kCpu) * kCpu;
    if (g_shared) {   // on the shared bus (the oracle: channel 1's first probe after channel 0's)
        const int64_t ready = std::max(t * kCpu, c.last_end_cpu + us(65) * kCpu + kDelayLatencyCpu);
        const int64_t s = bus_reserve(chan, ready, wire_cpu(core::kJoyPoll), core::kJoyPoll,
                                      bios_replay() ? replay_ready(chan, core::kJoyPoll) : -2);
        start = cpu_to_tb(s);
        start_cpu = s;
        c.probe_end_cpu = s + wire_cpu(core::kJoyPoll);
    }
    c.type_time = t;
    auto& pend = g_pending[chan];
    pend.insert(std::upper_bound(pend.begin(), pend.end(), start,
                                 [](int64_t v, const Pending& p) { return v < p.tick; }),
                Pending{start, uint8_t(core::kJoyPoll), true, true, true, start_cpu});
    ffcc::status::count("gba_sdk_types", "probe_issued");
    return diff <= ms(75) ? type : uint32_t(SI_ERROR_BUSY);
}

// ---- the BIOS: FFCC_GBA_BIOS, checked against the [gba_bios] pin's SHA-1 ---------------------
// The pin reaches the port as FFCC_PIN_GBA_BIOS_SHA1 (tools/port/build.py, from config/pins.toml);
// a build without it (a unit test's) takes FFCC_GBA_BIOS_SHA1 from the environment, and with neither
// every BIOS is refused. SHA-1 (FIPS 180-4), own code: the port links no crypto library here.
struct Sha1 {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    static uint32_t rol(uint32_t v, int n) { return v << n | v >> (32 - n); }
    void block(const uint8_t* p) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) w[i] = uint32_t(p[4 * i]) << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            const uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 ? b ^ c ^ d : i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
            const uint32_t k = i < 20 ? 0x5A827999 : i < 40 ? 0x6ED9EBA1 : i < 60 ? 0x8F1BBCDC : 0xCA62C1D6;
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d, d = c, c = rol(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    void hex(const uint8_t* data, size_t n, char out[41]) {
        size_t i = 0;
        for (; i + 64 <= n; i += 64) block(data + i);
        uint8_t tail[128] = {};
        const size_t r = n - i;
        std::memcpy(tail, data + i, r);
        tail[r] = 0x80;
        const size_t len = r < 56 ? 64 : 128;
        for (int k = 0; k < 8; ++k) tail[len - 1 - k] = uint8_t(uint64_t(n) * 8 >> (8 * k));
        block(tail);
        if (len == 128) block(tail + 64);
        for (int k = 0; k < 20; ++k) std::snprintf(out + 2 * k, 3, "%02x", unsigned(h[k / 4] >> (24 - 8 * (k % 4)) & 0xFF));
    }
};

void load_bios(const char* path) {
#ifdef FFCC_PIN_GBA_BIOS_SHA1
    const char* want = FFCC_PIN_GBA_BIOS_SHA1;
#else
    const char* want = std::getenv("FFCC_GBA_BIOS_SHA1");
#endif
    auto refuse = [](const char* why) {
        ffcc::status::set("gba_bios", "refused");
        ffcc::status::set("gba_bios_refused", why);
    };
    if (!want || std::strlen(want) != 40) return refuse("no pinned SHA-1 to check against");
    FILE* f = std::fopen(path, "rb");
    if (!f) return refuse("cannot open FFCC_GBA_BIOS");
    std::vector<uint8_t> b(0x4001);
    const size_t n = std::fread(b.data(), 1, b.size(), f);
    std::fclose(f);
    if (n != 0x4000) return refuse("not 16,384 bytes");
    char got[41];
    Sha1{}.hex(b.data(), n, got);
    char lower[41];
    for (int i = 0; i < 41; ++i) lower[i] = char(want[i] >= 'A' && want[i] <= 'F' ? want[i] + 32 : want[i]);
    if (std::strcmp(got, lower) != 0) return refuse("SHA-1 is not the [gba_bios] pin's");
    if (!core::set_bios(b.data(), n)) return refuse("mGBA refused the image");
    ffcc::status::set("gba_bios", "loaded");
}

void read_config() {
    if (g_cfg_read) return;
    g_cfg_read = true;
    if (const char* b = std::getenv("FFCC_GBA_BIOS"); b && *b) load_bios(b);
    {
        const char* m = std::getenv("FFCC_GBA_BOOT");
        // "preload_real": comparison mode's preload of the client stays, the BIOS mapped,
        // and every GBAJoyBoot is the SDK's own path (the minigame's mgrNN.bin through the rebooted BIOS)
        g_preload_real = m && std::strcmp(m, "preload_real") == 0 && core::bios();
        g_real_boot = m && (std::strcmp(m, "real") == 0 || g_preload_real) && core::bios();
        ffcc::status::set("gba_boot", g_preload_real ? "preload_real" : g_real_boot ? "real" : "fast");
    }
    if (const char* p = std::getenv("FFCC_GBA_PORTS")) {
        for (const char* s = p; *s; ++s)
            if (*s >= '1' && *s <= '4') g_mask |= 1u << (*s - '1');
            else if (*s >= '5' && *s <= '8') g_upper_mask |= 1u << (*s - '5');
    }
    if (const char* c = std::getenv("FFCC_GBA_COMPARE")) g_compare = std::strcmp(c, "0") != 0 && *c;
    {
        const char* f = std::getenv("FFCC_GBA_FAST_BOOT");
        const bool asked = f && std::strcmp(f, "on") == 0;
        g_fast_boot = asked && !g_compare && !g_real_boot;
        ffcc::status::set("gba_fast_boot", g_fast_boot ? "on" : !asked ? "off"
                                           : g_compare ? "off (comparison mode)" : "off (real boot)");
    }
    if (g_compare && g_upper_mask) {
        // comparison mode replays the oracle's ports 1-4 only (X1: no oracle for 5-8);
        // with ports 5-8 its run spun before row 0 (measured twice). Ports 5-8 are
        // play-mode only (D5b's sessions): dropped here, and said so.
        ffcc::status::set("gba_ports_upper_refused", (long long)g_upper_mask);
        std::fprintf(stderr, "[gba] comparison mode: GBA ports 5-8 ignored (no oracle for them; play mode only)\n");
        g_upper_mask = 0;
    }
    if (const char* b = std::getenv("FFCC_GBA_BUS_MODEL")) g_bus = std::strcmp(b, "1") == 0;
    if (const char* f = std::getenv("FFCC_GBA_RACE_FIX")) g_race_fix = std::strcmp(f, "0") != 0;
    if (const char* l = std::getenv("FFCC_GBA_LINK_LATE")) g_late_n = std::atoll(l);
    if (const char* h = std::getenv("FFCC_GBA_LINK_HOLD"); h && *h) {   // "PORT:ROW,.." (the link-up hold)
        for (const char* s = h; *s;) {
            char* e = nullptr;
            const long port = std::strtol(s, &e, 10);
            if (!e || *e != ':') break;
            const long row = std::strtol(e + 1, &e, 10);
            if (port >= 1 && port <= 4) g_hold_row[port - 1] = int(row);
            if (*e != ',') break;
            s = e + 1;
        }
    }
    if (const char* k = std::getenv("FFCC_GBA_KEY_REPLAY"); k && *k) load_key_replay(k);
    if (const char* s = std::getenv("FFCC_GBA_SI_REPLAY"); s && *s) load_si_replay(s);
    if (const char* e = std::getenv("FFCC_GBA_EMPTY_REPLAY"); e && std::strcmp(e, "0") == 0) g_empty_replay = false;
    if (const char* e = std::getenv("FFCC_GBA_CPU_REPLAY"); e && std::strcmp(e, "0") == 0) g_cpu_replay = false;
    // with the oracle's v3 log (g_sdk_types) comparison mode also takes the shared bus and the SI
    // replay's gaps unless FFCC_GBA_SHARED_BUS / FFCC_GBA_SI_GAPS say 0 (or 1 without a v3 log)
    {
        const char* sb = std::getenv("FFCC_GBA_SHARED_BUS");
        const char* sg = std::getenv("FFCC_GBA_SI_GAPS");
        g_shared = g_compare && !bus_model() && (sb && *sb ? std::strcmp(sb, "1") == 0 : g_sdk_types);
        g_si_gaps = g_shared && (sg && *sg ? std::strcmp(sg, "1") == 0 : g_sdk_types);
        ffcc::status::set("gba_shared_bus", (long long)g_shared);
        ffcc::status::set("gba_si_gaps", (long long)g_si_gaps);
    }
    // the hook replay: on with the SI replay in comparison mode; FFCC_GBA_HOOK_REPLAY=0 turns it
    // off, =+N / -N applies row r - N's in-field offset at row r (the planted controls)
    if (const char* h = std::getenv("FFCC_GBA_HOOK_REPLAY"); h && *h) {
        if (std::strcmp(h, "0") == 0) g_hook_on = false;
        else g_hook_shift = std::atoll(h);
    }
    if (!g_compare) g_hook_on = false;
    if (const char* c = std::getenv("FFCC_GBA_CALC_REPLAY"); c && *c && g_compare) load_calc_replay(c);
    for (Chan& c : g_chan) {
        c.delay = kSdkDelay;
        c.last_end = INT64_MIN / 2;
        c.last_end_cpu = INT64_MIN / 4;
        c.type_time = INT64_MIN / 4;   // no probe yet: the first SIGetType probes
        c.probe_end_cpu = 0;
        c.type_result = uint32_t(SI_ERROR_NO_RESPONSE);
    }
}

bool present(s32 chan) {
    read_config();
    if (chan >= 4 && chan < kCh) return g_link_chan_base && (g_upper_mask >> (chan - 4) & 1);   // L1
    return chan >= 0 && chan < 4 && (g_mask >> chan & 1);
}

void power_on();
void power_on_chan(int c);
void power_on_rest();
uint32_t si_get_type(int chan);

// ---- the connection-race fix (Thumb, ARMv4T) ---------------------------------------------------
// Encoders for the few Thumb forms used (ARM7TDMI manual, Thumb formats 3, 6, 9, 10, 18).
constexpr uint16_t movs_imm(int rd, int imm8) { return uint16_t(0x2000 | rd << 8 | imm8); }
constexpr uint16_t ldr_pc(int rd, uint32_t at, uint32_t lit) { return uint16_t(0x4800 | rd << 8 | (lit - ((at + 4) & ~3u)) / 4); }
constexpr uint16_t str_imm(int rd, int rb, int off) { return uint16_t(0x6000 | (off / 4) << 6 | rb << 3 | rd); }
constexpr uint16_t strb_imm(int rd, int rb, int off) { return uint16_t(0x7000 | off << 6 | rb << 3 | rd); }
constexpr uint16_t ldrb_imm(int rd, int rb, int off) { return uint16_t(0x7800 | off << 6 | rb << 3 | rd); }
constexpr uint16_t strh_imm(int rd, int rb, int off) { return uint16_t(0x8000 | (off / 2) << 6 | rb << 3 | rd); }
constexpr uint16_t b_to(uint32_t at, uint32_t to) { return uint16_t(0xE000 | ((to - (at + 4)) / 2 & 0x7FF)); }

constexpr uint32_t kFixAt = 0x2504, kFixEnd = 0x251C;   // image offsets (GBA 0x02002504..)
constexpr uint32_t kExit = 0x252C;      // Link_Recv's common `return -1`
constexpr uint32_t kLitLinkEst = 0x2520;   // the function's literal: &gLinkEstablished (0x030032F0)
constexpr uint32_t kSTxCount = 0x03000190;   // sTxCount (link.c:80): Link_Write's literal at 0x020026C4

// Link_Recv, `else if (sLinkWork.step == 6)` after `playerNo = recv[1] & 0xF` and r0 = &REG_JOYSTAT
// (0x04000158); r3 = &sLinkWork (0x03000070); r4 = sLinkWork.connected, 0 on this path (bne at
// 0x02002472). The compiler's code, as on the disc:
//   movs r1,#0 / strh r4,[r0] (REG_JOYSTAT = 0) / ldrb r0,[r3] (the volatile `connected`'s read
//   before its write) / movs r0,#0xFF / strb r0,[r3] (connected = 0xFF) / ldrb r0,[r3,#1] /
//   strb r1,[r3,#1] (step = 0) / ldr r1,=&gLinkEstablished / movs r0,#1 / strb r0,[r1]
//   (gLinkEstablished = 1) / b exit / (pad)
constexpr uint16_t kOriginal[12] = {
    movs_imm(1, 0), strh_imm(4, 0, 0), ldrb_imm(0, 3, 0), movs_imm(0, 0xFF), strb_imm(0, 3, 0), ldrb_imm(0, 3, 1),
    strb_imm(1, 3, 1), ldr_pc(1, 0x2512, kLitLinkEst), movs_imm(0, 1), strb_imm(0, 1, 0), b_to(0x2518, kExit), 0x0000};
// The fix: the same stores without the two volatile re-reads (r4 = 0 serves for step = 0), which
// frees room for `sTxCount = 0` and its literal:
//   strh r4,[r0] / movs r0,#0xFF / strb r0,[r3] / strb r4,[r3,#1] / ldr r1,=&gLinkEstablished /
//   movs r0,#1 / strb r0,[r1] / ldr r1,=&sTxCount / str r4,[r1] / b exit / .word 0x03000190
constexpr uint16_t kFixed[12] = {
    strh_imm(4, 0, 0), movs_imm(0, 0xFF), strb_imm(0, 3, 0), strb_imm(4, 3, 1), ldr_pc(1, 0x250C, kLitLinkEst),
    movs_imm(0, 1), strb_imm(0, 1, 0), ldr_pc(1, 0x2512, 0x2518), str_imm(4, 1, 0), b_to(0x2516, kExit),
    uint16_t(kSTxCount & 0xFFFF), uint16_t(kSTxCount >> 16)};
static_assert(sizeof kFixed == kFixEnd - kFixAt, "24 bytes");

bool halfwords_at(const uint8_t* img, const uint16_t (&hw)[12]) {
    for (int i = 0; i < 12; ++i)
        if (img[kFixAt + 2 * i] != (hw[i] & 0xFF) || img[kFixAt + 2 * i + 1] != (hw[i] >> 8)) return false;
    return true;
}

}  // namespace

extern "C" {

// The fix applied to a client image in place; 1 applied, 0 not (not the original bytes there: a
// different image, or already fixed), -1 too short.
int port_gba_race_fix(uint8_t* image, size_t size) {
    if (size < kFixEnd) return -1;
    if (!halfwords_at(image, kOriginal)) return 0;
    for (int i = 0; i < 12; ++i) {
        image[kFixAt + 2 * i] = uint8_t(kFixed[i]);
        image[kFixAt + 2 * i + 1] = uint8_t(kFixed[i] >> 8);
    }
    return 1;
}

// Tests and tools: override the environment (mask bit n = SI channel n, i.e. port n + 1).
void port_gba_configure(unsigned chan_mask, int compare, int race_fix) {
    read_config();
    g_mask = chan_mask & 0xF;
    g_compare = compare != 0;
    g_race_fix = race_fix != 0;
}

unsigned port_gba_ports(void) { read_config(); return g_mask; }
// The link_late control: 1 once the late transfer was issued (game_rows.cpp notes the row);
// port_gba_transfers: JOY data transfers (reads and writes) so far, every channel.
int port_gba_link_late_fired(void) { return g_late_fired; }
long long port_gba_transfers(void) { return g_xfers; }
int port_gba_compare_mode(void) { read_config(); return g_compare; }

// Comparison mode: the disc's client (main.cpp reads it from the pinned disc right after
// aurora_dvd_open), started on every GBA port at virtual tick 0 on the first GBA touch.
void port_gba_preload_client(const uint8_t* image, size_t size) {
    g_client.assign(image, image + size);
    g_powered = false;
}

// The cores to "now" (every VI field boundary: main.cpp's retrace hook).
void port_gba_field(void) {
    read_config();
    if (!g_mask) return;
    power_on();
    const int64_t t = now();
    for (int c = 0; c < 4; ++c)
        if (g_mask >> c & 1) sync_to(c, t);
    for (int c = 4; c < kCh; ++c)   // L1
        if (present(c)) sync_to(c, t);
    const uint32_t field = port_vi_fields();
    core::snapshot_field(field, t);   // the probe (env-driven; nothing by default)
    if (field % 60 == 0) {   // determinism evidence (link_tests' twins): the cores' RAM every 60 fields
        for (int c = 0; c < 4; ++c) {
            if (!(g_mask >> c & 1) || !core::exists(c)) continue;
            char k[24], v[64];
            std::snprintf(k, sizeof k, "gba_core_p%d_crc", c + 1);
            std::snprintf(v, sizeof v, "%u:%08X:%08X:%08X", field, core::crc(c, core::Region::Ewram),
                          core::crc(c, core::Region::Iwram), core::crc(c, core::Region::Vram));
            ffcc::status::push(k, v);
        }
    }
    if (g_observer) g_observer(field);
}

void port_gba_set_observer(port_gba_observer fn) { g_observer = fn; }

void port_gba_row_hook(long long row) {
    read_config();
    if (!g_hook_on || row < 0 || g_hook_phase.empty()) return;
    // row r - N's phase at row r (N = 0 but for the planted controls)
    const long long src = row - g_hook_shift;
    if (src < 0 || size_t(src) >= g_hook_phase.size() || g_hook_phase[size_t(src)] < 0) return;
    // the port's own phase: its fields start at multiples of the field (os_thread.cpp's VI clock), and
    // the clock alignment leaves the hook at (or just after) the row's boundary
    const int64_t field = 675675;
    const int64_t d = cpu_to_tb(g_hook_phase[size_t(src)]) - now() % field;
    if (d > 0) {
        port_vtime_advance(d);
        ffcc::status::count("gba_hook_replay", "advanced");
    } else {
        ffcc::status::count("gba_hook_replay", "late");   // the port already past the oracle's phase
    }
    g_hook_row = row;
    g_hook_tb = now();
}

// The calc replay (N-W1; FFCC_GBA_CALC_REPLAY = tools/corpus/calc_log.py's file, which
// run.py passes when it sits beside the reference): CGbaPcs::calc, where the main thread takes the JoyBus
// threads' received commands (GbaQue.ExecutQueue) and refreshes what they send (GbaQue.LoadAll), runs at
// the oracle's delay after its frame's row hook (0.1 ms to the whole of a stall row; median 4.2 ms in
// mp2_town_talk). The port's game code takes no time, so its calc ran at the hook and missed a packet the
// oracle's calc found (mp2_town_talk row 3,401: player 1's craft read 1.5 ms after the hook, gil a frame
// late). Only with the hook replay (the delay counts from the port's own hook, so the clocks' offset never
// enters), only forward.
void port_gba_calc_hook(void) {
    read_config();
    if (!g_hook_on || g_calc.empty()) return;
    const long long row = ffcc::runtime::current_row();
    if (row < 0 || row != g_hook_row || size_t(row) >= g_calc.size() || g_calc[size_t(row)] < 0) return;
    // a stall row's calc (seconds after its hook, after the frame's loads) is left to the load and VI
    // replays: moved there, the port's frame then waited a field for the next retrace (rows a field late)
    if (g_calc[size_t(row)] >= 675675 * kCpu) {
        ffcc::status::count("gba_calc_replay", "stall_row");
        return;
    }
    int64_t target = g_hook_tb + cpu_to_tb(g_calc[size_t(row)]);
    // never across a VI field boundary: mid-frame (calc runs between the frame's draw orders) a field end
    // would close Aurora's frame under the game's half-built one (measured: aborts in aurora::gfx::push in
    // mp2_dungeon and mp2_smith); the oracle's calc after the boundary runs at its last tick
    const int64_t field_last = (now() / 675675 + 1) * 675675 - 1;
    if (target > field_last) {
        target = field_last;
        ffcc::status::count("gba_calc_replay", "clamped");
    }
    if (target > now()) {
        port_vtime_advance(target - now());
        ffcc::status::count("gba_calc_replay", "advanced");
    } else {
        ffcc::status::count("gba_calc_replay", "late");
    }
}

static void (*g_mog_keys)(int, unsigned short) = nullptr;
void port_gba_set_mog_hook(void (*fn)(int chan, unsigned short keys)) { g_mog_keys = fn; }
static void (*g_keys_seen)(int, unsigned short, long long) = nullptr;
void port_gba_set_keys_observer(void (*fn)(int chan, unsigned short keys, long long tick)) { g_keys_seen = fn; }

// The GBA on `chan` gets `keys` (KEYINPUT bits, 1 = pressed) at virtual tick `tick` (< 0: now):
// the replay's events and M1's live path (host pads, keyboard) both go through here.
void port_gba_set_keys(int chan, uint16_t keys, int64_t tick) {
    read_config();
    if (chan < 0 || chan >= kCh || (chan >= 4 && !present(chan))) return;   // 4-7: players 5-8
    // port/p7/mog.h: bits 14-15 of a seat's key word are its Mog bits, never the GBA's (KEYINPUT
    // has 10 bits); no source sets them with mog_multiplayer off. A registered hook (the unit tests link
    // this file without port/p7)
    if (g_mog_keys) g_mog_keys(chan, keys);
    const int64_t t = tick < 0 ? now() : tick;
    if (g_keys_seen) g_keys_seen(chan, keys, t);
    keys &= uint16_t(~0xC000u);
    auto& ev = g_keys[chan];
    auto it = std::upper_bound(ev.begin() + long(g_key_next[chan]), ev.end(), t,
                               [](int64_t v, const KeyEvent& e) { return v < e.tick; });
    ev.insert(it, KeyEvent{t, keys});
}
int port_gba_rb_bridge_busy(void) {   // the SDK's queued boot commands (never snapshotted)
    for (auto& p : g_pending)
        if (!p.empty()) return 1;
    return 0;
}
int port_gba_replay_take(int chan, int64_t before, int64_t* ticks, uint16_t* keys, int cap) {
    if (chan < 0 || chan >= kCh) return 0;   // 4-7: players 5-8's
    auto& s = g_src[chan];
    size_t& i = g_src_next[chan];
    int n = 0;
    while (i < s.size() && s[i].tick < before) {
        if (n == cap) return -1;
        ticks[n] = s[i].tick, keys[n] = s[i].keys;
        ++n, ++i;
    }
    return n;
}
// After the key queues: each port's transfer parse (g_xfer: its fields, then its wire bytes), which
// holds a vector and so is never restored raw either
constexpr size_t kXferFields = 10;
size_t port_gba_keys_save(void* buf, size_t cap) {
    size_t need = 0;
    for (int c = 0; c < kCh; ++c) need += 4 + (g_keys[c].size() - std::min(g_key_next[c], g_keys[c].size())) * 10;
    for (int c = 0; c < kCh; ++c) need += kXferFields * 4 + 4 + g_xfer[c].bytes.size();
    if (!buf || cap < need) return need;
    auto* p = static_cast<uint8_t*>(buf);
    for (int c = 0; c < kCh; ++c) {
        const size_t from = std::min(g_key_next[c], g_keys[c].size());
        const uint32_t n = uint32_t(g_keys[c].size() - from);
        std::memcpy(p, &n, 4), p += 4;
        for (size_t i = from; i < g_keys[c].size(); ++i) {
            std::memcpy(p, &g_keys[c][i].tick, 8), std::memcpy(p + 8, &g_keys[c][i].keys, 2);
            p += 10;
        }
    }
    for (int c = 0; c < kCh; ++c) {
        const Xfer& x = g_xfer[c];
        const int32_t f[kXferFields] = {x.hdr, x.type, x.blocks, int32_t(x.size), x.bhdr, int32_t(x.bsize), int32_t(x.bgot),
                                        x.acked, x.nak, x.planted ? 1 : 0};
        std::memcpy(p, f, sizeof f), p += sizeof f;
        const uint32_t n = uint32_t(x.bytes.size());
        std::memcpy(p, &n, 4), p += 4;
        if (n) std::memcpy(p, x.bytes.data(), n), p += n;
    }
    return need;
}
size_t port_gba_keys_restore(const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);
    const uint8_t* end = p + len;
    for (int c = 0; c < kCh; ++c) {
        uint32_t n = 0;
        if (end - p < 4) return PORT_RB_SHORT;
        std::memcpy(&n, p, 4), p += 4;
        if (size_t(end - p) < size_t(n) * 10) return PORT_RB_SHORT;
        g_keys[c].clear();
        g_key_next[c] = 0;
        for (uint32_t i = 0; i < n; ++i, p += 10) {
            KeyEvent e{};
            std::memcpy(&e.tick, p, 8), std::memcpy(&e.keys, p + 8, 2);
            g_keys[c].push_back(e);
        }
    }
    for (int c = 0; c < kCh; ++c) {
        int32_t f[kXferFields];
        uint32_t n = 0;
        if (size_t(end - p) < sizeof f + 4) return PORT_RB_SHORT;
        std::memcpy(f, p, sizeof f), p += sizeof f;
        std::memcpy(&n, p, 4), p += 4;
        if (size_t(end - p) < n) return PORT_RB_SHORT;
        Xfer& x = g_xfer[c];
        x.hdr = f[0], x.type = f[1], x.blocks = f[2], x.size = uint32_t(f[3]), x.bhdr = f[4], x.bsize = uint32_t(f[5]);
        x.bgot = uint32_t(f[6]), x.acked = f[7], x.nak = f[8], x.planted = f[9] != 0;
        x.bytes.assign(p, p + n), p += n;
    }
    return size_t(p - static_cast<const uint8_t*>(buf));
}
// the flip of this section, its owner's (state.cpp hand-encoded it once): one more event on the
// GameCube's port 1 at the end of time (never applied; the restore drops it)
const char* port_gba_keys_rb_plant(void) {
    g_keys[0].push_back(KeyEvent{INT64_MAX / 2, 0x3FF});
    return "event on port 1";
}
void port_gba_keys_compact(void) {
    for (int c = 0; c < kCh; ++c) {
        auto& q = g_keys[c];
        q.erase(q.begin(), q.begin() + long(std::min(g_key_next[c], q.size())));
        g_key_next[c] = 0;
    }
}
void port_gba_set_source(port_gba_source_fn fn) { g_source = fn; }
void port_gba_set_boot_ready(int (*fn)(void)) { g_boot_ready = fn; }
uint8_t port_gba_read8(int chan, uint32_t addr) { return core::read8(chan, addr); }

int port_gba_xfer_stats(int chan, int type, long long out[6]) {
    if (chan < 0 || chan >= 4 || type < 0 || type >= 10) return 0;
    std::memcpy(out, g_xstat[chan][type], sizeof g_xstat[chan][type]);
    return 1;
}

// SIProbe for the GBA ports (port_si_probe calls it first): 1 if `chan` has a GBA (and *type is
// what SIProbe returns for it), 0 if not (the caller answers as before).
// port/p7/seats_link.cpp: the second JoyBus's channel base (4 on its threads, else 0),
// registered when it is made; FFCC_GBA_PORTS' ports 5-8 (bits 0-3); a channel as the SDK sees it.
void port_gba_set_link_chan_base(int (*fn)(void)) {
    read_config();
    g_link_chan_base = fn;
    if (!g_powered) return;   // power_on() makes them with the rest
    for (int c = 4; c < kCh; ++c)
        if (present(c)) power_on_chan(c);
    ffcc::status::set("gba_ports_upper", (long long)g_upper_mask);
}
int port_gba_upper_ports(void) {
    read_config();
    return int(g_upper_mask);
}
int port_gba_chan_present(int chan) { return present(chan) ? 1 : 0; }
s32 port_gba_link_chan(s32 chan) { return link_chan(chan); }

int port_gba_si_probe(s32 chan, u32* type) {
    if (!present(chan)) {
        // an empty channel in comparison mode with a v3 log: BUSY until the oracle's first "no
        // response" there after the boot (the section on the empty channels' answers)
        read_config();
        if (g_sdk_types && chan >= 0 && chan < 4 && g_empty_first[chan] > 0 && g_empty_replay) {
            power_on();
            if (now() * kCpu < g_power_on * kCpu + g_empty_first[chan]) {
                *type = SI_ERROR_BUSY;
                ffcc::status::count("gba_empty_replay", "busy");
                return 1;
            }
        }
        return 0;
    }
    power_on();
    if (!g_compare) {   // play mode: a GBA answers (no type probes, see transfer_play())
        *type = SI_GBA;
        return 1;
    }
    if (g_sdk_types) {   // the SDK's type cache (SI log v3)
        sync_to(chan, now());
        *type = sdk_get_type(chan);
        return 1;
    }
    if (!bus_model()) {   // comparison mode without the bus model: a GBA once its link is enabled
        sync_to(chan, now());
        *type = core::link_enabled(chan) ? SI_GBA : SI_ERROR_NO_RESPONSE;
        return 1;
    }
    sync_to(chan, now());
    *type = si_get_type(chan);   // SIProbe = SIDecodeType(SIGetType): GBA, BUSY or no response
    if (*type == uint32_t(SI_ERROR_BUSY)) {   // diagnostic: each BUSY answer, "row:port"
        char v[32];
        std::snprintf(v, sizeof v, "%lld:%d", ffcc::runtime::current_row() + 1, chan + 1);
        ffcc::status::push("gba_probe_busy", v);
    }
    return 1;
}

uint32_t port_gba_crc(int chan, int region) { return core::crc(chan, static_cast<core::Region>(region)); }

// The statuses of the last GBAJoyBoot's opening on a running program (status, reset, status):
// how many were recorded (link_tests (c): 08 08 28 from the disc's client).
int port_gba_last_boot(int chan, uint8_t statuses[3]) {
    if (chan < 0 || chan >= 4) return 0;
    std::memcpy(statuses, g_chan[chan].open_st, 3);
    return g_chan[chan].open_n;
}

// where `chan`'s GBA is in its boot, for the panes' status (presentation only: reads, never writes)
int port_gba_boot_view(int chan, uint32_t* bytes, uint32_t* total) {
    if (bytes) *bytes = 0;
    if (total) *total = 0;
    if (chan < 0 || chan >= kCh || !present(chan)) return PORT_GBA_BOOT_NONE;
    if (!core::exists(chan)) return PORT_GBA_BOOT_WAITING;   // not powered yet (the game's first GBA call makes it)
    const Chan& c = g_chan[chan];
    if (core::has_program(chan)) return PORT_GBA_BOOT_LOADED;
    if (!c.booting || c.boot_begin < 0) return PORT_GBA_BOOT_WAITING;
    uint32_t got = c.boot_cur;   // sdk_boot: the words the BIOS took
    if (c.xfer_t1 > c.xfer_t0) {   // hle_boot: the modelled transfer's words written by now (evenly spaced), 4 bytes each
        const int64_t words = int64_t(c.boot_len) / 4;
        const int64_t done = now() <= c.xfer_t0 ? 0 : (now() - c.xfer_t0) * words / (c.xfer_t1 - c.xfer_t0);
        got = uint32_t(std::min<int64_t>(int64_t(c.boot_len), done * 4));
    }
    if (bytes) *bytes = got;
    if (total) *total = c.boot_len;
    return PORT_GBA_BOOT_LOADING;
}

}  // extern "C"

namespace {

void power_on() {
    if (g_powered) return;
    g_powered = true;
    static const bool oracle_clock = [] { const char* p = std::getenv("FFCC_GBA_ORACLE_CLOCK"); return p && *p == '1'; }();
    if (g_compare) g_power_on = bus_model() || oracle_clock || g_sdk_types ? kOracleLag + g_oracle_extra : 0;   // per-channel: tick 0
    for (int c = 0; c < 4; ++c) {
        if (!(g_mask >> c & 1)) continue;
        power_on_chan(c);
    }
    for (int c = 4; c < kCh; ++c)   // players 5-8's, when the second JoyBus came first
        if (present(c)) power_on_chan(c);
    power_on_rest();
}

void power_on_chan(int c) {
    {
        core::create(c);
        // the BIOS: every core powers on into it but comparison mode's preload route (below),
        // which loads the client over it; the real-boot comparison mode (FFCC_GBA_BOOT=real) has no
        // preload: the game JoyBoots the client as on a console (the BIOS scenarios)
        if (core::bios() && (!g_compare || (g_real_boot && !g_preload_real))) {
            core::power_on(c, g_power_on);
            ffcc::status::count("gba_boot", "bios_power_on");
            return;
        }
        if (!g_compare) return;
        if (g_client.empty()) {
            ffcc::status::set("gba_preload_error", "comparison mode without a client (port_gba_preload_client)");
            return;
        }
        std::vector<uint8_t> img = g_client;
        int fixed = g_race_fix ? port_gba_race_fix(img.data(), img.size()) : 0;
        ffcc::status::set("gba_race_fix", fixed);
        // "comparison mode preloads the race-fixed client with 0xC4 = 1 on both sides
        // (the oracle's ROM file and the port's preload; Dolphin's behaviour unchanged)": the boot
        // mode a console's JoyBoot leaves (link.c reads it into sLinkWork.bootMode; JoyBus sends the
        // map only when it is nonzero). The oracle's image: tools/p3/gba_client.py's ffcc_cli_cmp.bin.
        if (img.size() > 0xC4) img[0xC4] = 1;
        core::load(c, img.data(), img.size(), 0x020000C0, g_power_on, false);   // power-on (sync_to's note)
    }
}

void power_on_rest() {
    if (g_sdk_types) {   // the boot's SI commands on the GBA channels at their oracle ticks
        for (const auto& b : g_boot_cmds) {
            const int ch = int(b[0]);
            if (!(g_mask >> ch & 1)) continue;
            const uint8_t cmd = uint8_t(b[1] & 0xFF);
            g_pending[ch].push_back(Pending{g_power_on + cpu_to_tb(b[2]), cmd, (b[1] >> 8) != 0,
                                            cmd == core::kJoyPoll, false, g_power_on * kCpu + b[2]});
        }
        for (auto& p : g_pending)
            std::stable_sort(p.begin(), p.end(), [](const Pending& a, const Pending& b) { return a.tick < b.tick; });
        for (Chan& c : g_chan) c.type_time = INT64_MIN / 4;   // before the boot: no type
        const char* d = std::getenv("FFCC_GBA_DOLPHIN_SYNC");   // =0: off (the control)
        g_dsync = !(d && std::strcmp(d, "0") == 0);
        ffcc::status::set("gba_dolphin_sync", (long long)g_dsync);   // the dolphin_sync_off proves it by this
        if (g_dsync) {
            if (!std::getenv("FFCC_GBA_EARLY_EXIT")) core::set_early_exit(false);
            for (int k = 0; k < 4; ++k)
                if (g_mask >> k & 1) core::use_dolphin_sync(k);
            // the first device sync event: GC tick 2,916,004 after the cores' Start (SI log v4, every
            // scenario, the design notes)
            for (int k = 0; k < 4; ++k) g_dev_next[k] = g_power_on * kCpu + 2916004;
        }
        ffcc::status::set("gba_dolphin_sync", (long long)g_dsync);
    }
}

// Trace v2's gba_core / gba_diag block for SI port `port` (port/runtime/rows.h): the core run to
// now, then the digests trace_schema.py defines; a port without a GBA stays zero (as Dolphin's).
void row_source(int port, ffcc::trace::Gbacore* out, ffcc::trace::Gbadiag* dg) {
    if (!present(port)) return;
    power_on();
    if (!core::exists(port)) return;
    sync_to(port, now());
    if (!out) return;   // no trace: the core's run to now is all a row does to the state (game_rows.cpp skip_row)
    out->ewram_crc = core::crc(port, core::Region::Ewram);
    out->iwram_crc = core::crc(port, core::Region::Iwram);
    out->vram_crc = core::crc(port, core::Region::Vram);
    out->joy_crc = core::crc(port, core::Region::Joy);
    const core::Diag d = core::diag(port);
    dg->frames = d.frames;
    dg->fb_crc = d.fb_crc;
    dg->joy_recv = d.joy_recv;
    dg->joy_trans = d.joy_trans;
    dg->joycnt = d.joycnt;
    dg->joystat = d.joystat;
    dg->keys = d.keys;
    dg->present = 1;
    dg->wire_count = d.wire_count;
    dg->wire_crc = d.wire_crc;
}

struct RegisterRows {
    RegisterRows() { ffcc::runtime::set_gba_row_source(&row_source); }
} s_register_rows;

void alarm_handler(OSAlarm* alarm, OSContext*) {
    Chan* c = reinterpret_cast<Chan*>(alarm);
    c->fired = true;
    OSWakeupThread(&c->queue);
}

// Sleep the calling thread until virtual tick `t` (no-op if there already).
void sleep_until(Chan& c, int64_t t) {
    const int64_t d = t - now();
    if (d <= 0) return;
    OSCreateAlarm(&c.alarm);
    c.fired = false;
    BOOL en = OSDisableInterrupts();
    OSSetAlarm(&c.alarm, d, alarm_handler);
    while (!c.fired) OSSleepThread(&c.queue);
    OSRestoreInterrupts(en);
}

// ---- the SI command log (FFCC_GBA_SI_LOG=PATH): the oracle's format (tools/dolphin/si_log.py,
// "FFCSILOG" v1), so the two compare record for record: per JOY command the port, command, response
// length, the rows written so far (current_row() + 1), start and completion in CPU ticks (the
// timebase x 12: 486 MHz, as Dolphin's), the port's command index.
FILE* g_si_log = nullptr;
bool g_si_log_tried = false;
uint32_t g_si_seq[kCh];

void si_log_close() {
    if (g_si_log) std::fclose(g_si_log);
    g_si_log = nullptr;
}

void si_log(int chan, int cmd, int n, int64_t start, int64_t end, uint32_t data = 0) {
    if (!g_si_log_tried) {
        g_si_log_tried = true;
        if (const char* p = std::getenv("FFCC_GBA_SI_LOG"); p && *p) {
            g_si_log = std::fopen(p, "wb");
            if (g_si_log) {
                std::setvbuf(g_si_log, nullptr, _IOFBF, 1 << 20);
                uint8_t h[32] = {'F', 'F', 'C', 'S', 'I', 'L', 'O', 'G', 1, 0, 32, 0, 32, 0, 0, 0};
                const uint64_t tps = uint64_t(kTB) * 12;
                std::memcpy(h + 16, &tps, 8);
                std::memcpy(h + 24, "GCCE01\0\0", 8);
                std::fwrite(h, 1, 32, g_si_log);
                std::atexit(si_log_close);
            }
        }
    }
    if (!g_si_log) return;
    uint8_t r[32] = {uint8_t(chan), uint8_t(cmd), uint8_t(n), 0};
    const long long row = ffcc::runtime::current_row() + 1;
    const uint32_t rows = row < 0 ? 0 : uint32_t(row);
    const uint64_t s = uint64_t(start), e = uint64_t(end);   // already CPU ticks
    const uint32_t seq = g_si_seq[chan]++;
    std::memcpy(r + 4, &rows, 4);
    std::memcpy(r + 8, &s, 8);
    std::memcpy(r + 16, &e, 8);
    std::memcpy(r + 24, &seq, 4);
    std::memcpy(r + 28, &data, 4);   // the port's extra (the oracle writes 0): a read's word, a write's
    std::fwrite(r, 1, 32, g_si_log);
    if ((seq & 0xFFF) == 0) std::fflush(g_si_log);
}

// One transfer: returns the bytes answered (0 = none) and fills io (5 bytes).
// When a command requested now on `chan` is ready to go on the bus: the SDK's `delay_tb` after the
// channel's last transfer (SITransfer holds it on an alarm until then; meanwhile the bus is free
// for the other channels).
int64_t ready_cpu(int chan, int64_t delay_tb) {
    return std::max(now() * kCpu, g_chan[chan].last_end_cpu + delay_tb * kCpu + kDelayLatencyCpu);
}

// ---- the SI replay (FFCC_GBA_SI_REPLAY=the oracle's si_log.bin; comparison runs, like the load
// replay for DVD): the game's CPU time between two SDK calls is zero in the port (virtual time stands
// still in game code) but not on the console: measured in the oracle's log, 7-11 us between a JOY
// completion and the next call after a 15 ms sleep or a reset, 50-180 us where the game builds a
// packet, and the link's command sequence drifts from the oracle's within a frame (mp2_linkup:
// port 0's 35th command a status where the oracle's GBA already had data to read). With the
// replay, each channel's k-th command starts no earlier than its previous completion + the
// oracle's gap before its own k-th command on that port (start - previous completion), as long as
// the two sequences agree (the same command); at the first disagreement the replay stops for that
// port (status gba_si_replay_end_pN = k). The boot's type probes (row 0 in the oracle's log: SIInit
// before the game's main, which the port doesn't model) are left out.
struct SiReplay {
    std::vector<uint8_t> cmd;
    std::vector<int64_t> gap;   // CPU ticks; gap[0] unused
    std::vector<int64_t> gap_bus;   // from the previous completion on any GBA port (the BIOS route's)
    size_t next = 0;
    bool on = false;
};
SiReplay g_si_replay[kCh];

// The oracle's real boots (the BIOS route): per GBA port, each JoyBoot's timing in the oracle's
// SI log (a run of >= 1,000 writes): the DSP's key step (the challenge read's completion to the first
// write's start) and the transfer (the first write's start to the last write's completion), CPU ticks.
// sdk_boot holds its own boot to them (FFCC_GBA_BOOT_TIMING=0: off): the BIOS takes every word at the
// port's own pace (replaying the oracle's per-command stalls made it refuse the image, the design notes), and the boot's end, the client's start and the link-up then fall where the oracle's did.
struct OracleBoot {
    int64_t dsp_cpu, xfer_cpu;
};
std::vector<OracleBoot> g_oracle_boots[kCh];
std::vector<std::array<int64_t, 3>> g_si_cmds[kCh];   // per port (cmd, start, end), the log's order (load only)
// The hook replay: the oracle's row hooks (CPad::Frame, where the trace row is read
// and the pads latched) run where the game's CPU time puts them in their field, the port's at the
// field's start (virtual time stands still in game code), so a GBA's LINK_PAD word that reaches the
// GameCube early in a field is latched a frame earlier on the oracle than in the port (mp2_dungeon
// row 2,460: RIGHT arrived at field 6201.16, after the port's CPad::Frame 2459 at 6201.000). The SI
// log's version 2 has a marker per row hook (port 0xFF, the row in `row`, its tick) and per VI field
// end (port 0xFE); g_hook_phase[r] = hook r's tick - the last field end before it (CPU ticks; -1:
// no marker). Measured (mp2_linkup, mp4_field): 0.064-0.969 field, median 0.30-0.34. A version 1
// log has no markers: no hook replay. (g_hook_phase is defined with the channels, above.)

// ---- the oracle's CPU-busy windows (N-W1; comparison mode's preload route with a v3+ SI
// log; FFCC_GBA_CPU_REPLAY=0: off, the control) ---------------------------------------------------------
// The GameCube has one CPU: while an interrupt handler or another thread runs, no JoyBus thread can issue
// its next transfer, and the SI bus idles. The port's game code and handlers take no virtual time, so its
// bus never idles there. Measured in mp2_town_talk's log (rows 1,815-1,843, the town map's data file): the
// oracle's bus idles 50-230 us about every 5.0 ms (180 gaps; the audio frame's interrupt, inferred from the
// period), the port's never; the oracle sent 3% fewer commands, so the port's link ran a row ahead and a
// GBA A reached the GameCube a frame early (row 3,239). Replayed like the load and hook replays: each idle
// stretch of the oracle's bus (the end of every GBA command so far to the start of the next command on any
// GBA port) between kBusyMinCpu and kBusyMaxCpu is a window; a command whose start falls inside one starts
// at its end. Shorter gaps are the hand-over; longer ones are both threads asleep (15 ms), which the port's
// threads do themselves.
constexpr int64_t kBusyMinCpu = 40 * 486, kBusyMaxCpu = 2000 * 486;
std::vector<std::array<int64_t, 2>> g_busy;   // oracle CPU ticks [idle from, next start), ascending
size_t g_busy_at = 0;
int64_t cpu_hold(int64_t start) {
    if (!g_cpu_replay || !g_shared || g_real_boot || g_busy.empty()) return start;
    const int64_t t = start - g_power_on * kCpu;   // oracle CPU ticks
    while (g_busy_at < g_busy.size() && g_busy[g_busy_at][1] <= t) ++g_busy_at;
    if (g_busy_at < g_busy.size() && g_busy[g_busy_at][0] <= t) {
        ffcc::status::count("gba_cpu_replay", "held");
        return g_busy[g_busy_at][1] + g_power_on * kCpu;
    }
    return start;
}

void load_si_replay(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) {
        ffcc::status::set("gba_si_replay_error", "cannot open FFCC_GBA_SI_REPLAY");
        return;
    }
    // An 8 MB stdio buffer: the log is 160-510 MB read in 32-byte records, and with the CRT's default
    // 4 KB buffer that is one 4 KB ReadFile per 128 records. At the tools' low I/O priority
    // (tools/repo.py) on a busy machine, 4 KB reads ran at 1.4 MB/s against 139 MB/s for 8 MB
    // reads: a multiplayer replay spent
    // minutes here before its first frame. Host memory, never MEM1.
    std::setvbuf(f, nullptr, _IOFBF, 8u << 20);
    uint8_t h[32];
    if (std::fread(h, 1, 32, f) != 32 || std::memcmp(h, "FFCSILOG", 8)) {
        ffcc::status::set("gba_si_replay_error", "not an FFCSILOG file");
        std::fclose(f);
        return;
    }
    {
        const int version = h[8] | h[9] << 8;
        const char* e = std::getenv("FFCC_GBA_SDK_TYPES");
        g_sdk_types = version >= 3 && g_compare && !bus_model() && !(e && std::strcmp(e, "0") == 0);
        ffcc::status::set("gba_sdk_types_on", (long long)g_sdk_types);
    }
    int64_t last_end[4] = {};
    int64_t last_any = -1;   // the latest completion on any GBA port (gap_bus)
    uint8_t r[32];
    long long n = 0, hooks = 0;
    int64_t field_end = -1;
    std::vector<int64_t> end_phases;
    while (std::fread(r, 1, 32, f) == 32) {
        const int port = r[0];
        uint32_t row;
        uint64_t s, e;
        std::memcpy(&row, r + 4, 4);
        std::memcpy(&s, r + 8, 8);
        std::memcpy(&e, r + 16, 8);
        if (port == 0xFE) {   // version 2: a VI field end
            field_end = int64_t(s);
            const int64_t ph = int64_t(s) % (675675 * kCpu);
            if (ph > 675675 * kCpu / 2) end_phases.push_back(ph);   // the steady fields (the boot's are half)
            continue;
        }
        if (port == 0xFC && r[1] < 4 && row >= 1 && g_empty_first[r[1]] == 0) {   // v3: SIGetType's return
            uint32_t value;
            std::memcpy(&value, r + 28, 4);
            if (value == uint32_t(SI_ERROR_NO_RESPONSE)) g_empty_first[r[1]] = int64_t(s);
            continue;
        }
        if (port == 0xFF) {   // version 2: row `row`'s hook
            if (field_end >= 0 && row < 1u << 20) {
                if (g_hook_phase.size() <= row) g_hook_phase.resize(size_t(row) + 1, -1);
                g_hook_phase[row] = int64_t(s) - field_end;
                ++hooks;
            }
            continue;
        }
        if (port <= 3 && row == 0)   // the boot's commands (before row 0's hook): the type cache's replay
            g_boot_cmds.push_back({port, int64_t(r[1]) | int64_t(r[2] != 0) << 8, int64_t(s)});
        const int64_t prev_any = last_any;
        if (port <= 3) last_any = std::max(last_any, int64_t(e));
        if (port <= 3) g_si_cmds[port].push_back({int64_t(r[1]), int64_t(s), int64_t(e)});
        if (port > 3 || row == 0) continue;
        if (g_anchor_oracle_cpu < 0 || int64_t(s) < g_anchor_oracle_cpu) g_anchor_oracle_cpu = int64_t(s);
        SiReplay& p = g_si_replay[port];
        p.cmd.push_back(r[1]);
        p.gap.push_back(p.gap.empty() ? 0 : int64_t(s) - last_end[port]);
        p.gap_bus.push_back(prev_any < 0 ? 0 : int64_t(s) - prev_any);
        last_end[port] = int64_t(e);
        p.on = true;
        ++n;
    }
    std::fclose(f);
    for (auto& v : g_si_cmds)
        std::stable_sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a[1] < b[1]; });
    {   // the oracle's CPU-busy windows (cpu_hold's section, above)
        size_t at[4] = {};
        int64_t bus_end = -1;
        for (;;) {
            int k = -1;
            for (int p = 0; p < 4; ++p)
                if (at[p] < g_si_cmds[p].size() && (k < 0 || g_si_cmds[p][at[p]][1] < g_si_cmds[k][at[k]][1])) k = p;
            if (k < 0) break;
            const auto& c = g_si_cmds[k][at[k]++];
            const int64_t gap = c[1] - bus_end;
            if (bus_end >= 0 && gap >= kBusyMinCpu && gap < kBusyMaxCpu) g_busy.push_back({bus_end, c[1]});
            bus_end = std::max(bus_end, c[2]);
        }
        ffcc::status::set("gba_cpu_busy_windows", (long long)g_busy.size());
    }
    for (int port = 0; port < 4; ++port) {   // the oracle's real boots (OracleBoot)
        auto& v = g_si_cmds[port];
        for (size_t i = 0; i < v.size();) {
            if (v[i][0] != core::kJoyWrite) { ++i; continue; }
            size_t j = i, last = i, writes = 0;
            for (; j < v.size() && (v[j][0] == core::kJoyWrite || v[j][0] == core::kJoyPoll); ++j)
                if (v[j][0] == core::kJoyWrite) ++writes, last = j;
            if (writes >= 1000 && i > 0 && v[i - 1][0] == core::kJoyRead) {
                g_oracle_boots[port].push_back({v[i][1] - v[i - 1][2], v[last][2] - v[i][1]});
                char k[48];
                std::snprintf(k, sizeof k, "gba_oracle_boot_p%d", port + 1);
                char val[64];
                std::snprintf(val, sizeof val, "dsp %lld us, transfer %lld ms", (long long)((v[i][1] - v[i - 1][2]) / 486),
                              (long long)((v[last][2] - v[i][1]) / 486000));
                ffcc::status::push(k, val);
            }
            i = j;
        }
        v.clear();
        v.shrink_to_fit();
    }
    ffcc::status::set("gba_si_replay_commands", n);
    ffcc::status::set("gba_hook_replay_rows", hooks);
    if (!end_phases.empty()) {
        std::nth_element(end_phases.begin(), end_phases.begin() + end_phases.size() / 2, end_phases.end());
        g_oracle_extra = cpu_to_tb(675675 * kCpu - end_phases[end_phases.size() / 2]);
        ffcc::status::set("gba_oracle_extra_ticks", (long long)g_oracle_extra);
    }
}

// Reserve the bus for one command of `wire` CPU ticks on `chan`, ready at `ready` (CPU ticks):
// it goes after every command that took the bus before it; returns its start.
// The BIOS route's SI replay (comparison mode with the oracle's log and FFCC_GBA_BOOT=real):
// the oracle's gap on the bus before its matching command (from the previous completion on any GBA
// port: gap_bus), not the channel's own. Measured in mp2_joyboot's boot: the oracle's commands strictly
// alternate between the two GBAs, and its extra gaps (6,690 of up to ~175 us, 0.62 s over 47,128
// writes a GBA; the DSP's key step, 5-7 ms) hold the whole bus: the game CPU late on the SI interrupt
// that starts the next transfer, whichever channel's it is. As a per-channel gap (the preload route's
// replay, in bus_reserve) the same stalls counted twice (+0.6 s); as a bus gap the port's boot takes
// the oracle's time. It also re-anchors at a JoyBoot's reset: before the boot the BIOS answers only
// in its JOY-bus windows, so the port and the oracle may reach a window a few status polls apart
// (the reset is the port's 371st command on a port, the oracle's 378th) and the plain replay ends
// there; from the reset on the two sequences are the SDK's own. Returns the matched oracle command's
// index (bus_reserve takes its gap_bus), or -1.
long long replay_ready(int chan, int cmd) {
    SiReplay& rp = g_si_replay[chan];
    if (rp.cmd.empty()) return -1;
    if (cmd == core::kJoyReset && (!rp.on || (rp.next < rp.cmd.size() && rp.cmd[rp.next] != uint8_t(cmd)))) {
        for (size_t k = rp.next; k < rp.cmd.size() && k < rp.next + 256; ++k) {
            if (rp.cmd[k] == uint8_t(core::kJoyReset)) {
                rp.next = k;
                rp.on = true;
                ffcc::status::count("gba_si_replay", "reanchor");
                break;
            }
        }
    }
    if (!rp.on) return -1;
    const size_t k = rp.next++;
    if (k >= rp.cmd.size() || rp.cmd[k] != uint8_t(cmd)) {
        rp.on = false;
        char key[32];
        std::snprintf(key, sizeof key, "gba_si_replay_end_p%d", chan + 1);
        ffcc::status::set(key, (long long)k);
        return -1;
    }
    return (long long)k;
}

int64_t bus_reserve(int chan, int64_t ready, int64_t wire, int cmd, long long bus_k) {
    Chan& c = g_chan[chan];
    int64_t start = ready;
    const bool replayed = bus_k != -2;   // -2: the preload route's replay below; else the BIOS route's (-1: none)
    if (bus_k >= 0 && g_bus_chan >= 0)   // the oracle's own bus gap before this command (at least the model's)
        start = std::max(start, g_bus_free_cpu + g_si_replay[chan].gap_bus[size_t(bus_k)]);
    if (g_bus_chan >= 0 && g_bus_chan != chan) {
        int skips = 0;
        for (int k = (g_bus_chan + 1) % 4; k != chan; k = (k + 1) % 4)
            if (!present(k)) ++skips;
        start = std::max(start, g_bus_free_cpu + kHandoverCpu + skips * kSkipCpu);
    } else {
        start = std::max(start, g_bus_free_cpu);
    }
    // the first command on the bus (the same event on both sides: the first type probe) at the
    // oracle's tick counted from the GBAs' power-on: the GBAs see every later command at the
    // oracle's GBA time
    static bool first = true;
    const bool replay = bus_model() || g_si_gaps;
    if (replay && first && g_anchor_oracle_cpu >= 0) start = std::max(start, g_power_on * kCpu + g_anchor_oracle_cpu);
    first = false;
    SiReplay& rp = g_si_replay[chan];
    if (replay && rp.on && !replayed) {
        const size_t k = rp.next++;
        if (k >= rp.cmd.size() || rp.cmd[k] != uint8_t(cmd)) {
            rp.on = false;
            char key[32];
            std::snprintf(key, sizeof key, "gba_si_replay_end_p%d", chan + 1);
            ffcc::status::set(key, (long long)k);
        } else if (k > 0) {
            start = std::max(start, c.last_end_cpu + rp.gap[k]);
        }
    }
    start = cpu_hold(start);   // the oracle's CPU-busy windows
    g_bus_free_cpu = start + wire;
    g_bus_chan = chan;
    c.last_end_cpu = start + wire;
    c.last_end = cpu_to_tb(start + wire);
    return start;
}

// The SDK's SIGetType on a GBA channel (SIBios.c): the type cached for 50 ms from its probe's
// issue (unless it was "no response"); else a type probe goes out on the bus (a status command, 1
// byte out, 3 back, SITransfer delay 65 us), Type reads BUSY until it completes, and the call
// returns the old type when the cache is at most 75 ms old, BUSY otherwise. The probe's answer: the
// GBA's (JOY-bus mode), or in play mode a core with no program (a console GBA's BIOS answers).
uint32_t si_get_type(int chan) {
    Chan& c = g_chan[chan];
    const int64_t t = now();
    const uint32_t cur = t * kCpu < c.probe_end_cpu ? uint32_t(SI_ERROR_BUSY) : c.type_result;
    const int64_t diff = t - c.type_time;
    if (diff <= ms(50) && cur != uint32_t(SI_ERROR_NO_RESPONSE)) return cur;
    // asynchronous (no thread waits on it): it takes its place on the bus at the request
    const int64_t s = bus_reserve(chan, ready_cpu(chan, us(65)), wire_cpu(core::kJoyPoll), core::kJoyPoll);
    c.probe_end_cpu = s + wire_cpu(core::kJoyPoll);
    c.type_time = t;
    uint8_t io[5] = {};
    sync_to(chan, cpu_to_tb(s), true);
    const int n = core::joy(chan, core::kJoyPoll, io, cpu_to_tb(s));
    sync_to(chan, cpu_to_tb(c.probe_end_cpu), true);   // then the command's transfer time
    const bool answer = n == 3 || (!g_compare && !core::has_program(chan));
    c.type_result = answer ? uint32_t(SI_GBA) : uint32_t(SI_ERROR_NO_RESPONSE);
    si_log(chan, 0x00, answer ? 3 : 0, s, c.probe_end_cpu);
    ffcc::status::count("gba_joy", "type_probe");
    return diff <= ms(75) ? cur : uint32_t(SI_ERROR_BUSY);
}

// The per-channel model (play mode, and comparison mode without FFCC_GBA_BUS_MODEL): each channel on
// its own (the SDK delay after its last command, then the command's wire time), no type probes on
// the bus. Measured on the oracle's bus model in play mode
// (4 GBAs, no input, 1,200-2,000 rows): the SDK's SIGetType answers BUSY to a JoyBus thread's
// SIProbe while another caller's probe is in flight (in_flight 40-50 times), each one a link reset
// (6 resets; settled at rows 820-1,828 instead of 718), and the oracle has never run play mode with
// several GBAs (its references preload the client), so play mode keeps the model it had.
// SIBios.c's CompleteTransfer on the type cache (the BIOS route, comparison mode with the oracle's
// SI log): a transfer the GBA leaves unanswered sets Type = "no response" (unless a type probe
// holds it BUSY), an answered one refreshes TypeTime at its completion. So the next SIGetType after a
// miss probes and returns "no response" (SIProbe's 0x40 for JoyBus: back to state 0), as the oracle
// did against the BIOS between its JOY-bus windows (mp2_joyboot row 9).
void complete_type(Chan& c, int n) {
    if (!(g_sdk_types && g_real_boot)) return;
    if (n > 0) c.type_time = c.last_end;
    else if (now() * kCpu >= c.probe_end_cpu) c.type_result = uint32_t(SI_ERROR_NO_RESPONSE);
}

int transfer_play(s32 chan, int cmd, uint8_t io[5]) {
    Chan& c = g_chan[chan];
    uint32_t sent;   // a write's word, for the SI log (the transfer overwrites io with the answer)
    std::memcpy(&sent, io, 4);
    if (g_sdk_types) {
        // __GBATransfer: SIGetTypeAsync; a probe in flight queues the call until it completes
        // (GetTypeCallback), and a type other than a GBA's ends it with GBA_NOT_READY
        sync_to(chan, now());
        sdk_get_type(chan);
        if (now() * kCpu < c.probe_end_cpu) {
            sleep_until(c, cpu_to_tb(c.probe_end_cpu));
            sync_to(chan, now());
        }
        if (c.type_result != uint32_t(SI_GBA)) return 0;
    }
    if (g_shared) {   // the oracle's bus arbitration (FFCC_GBA_SHARED_BUS=1)
        const int64_t ready = std::max(now() * kCpu, c.last_end_cpu + c.delay * kCpu + kDelayLatencyCpu);
        sleep_until(c, cpu_to_tb(ready));
        // the BIOS route's replay (FFCC_GBA_BIOS_REPLAY=1, experimental: replay_ready); else the preload route's
        const long long bus_k = bios_replay() ? replay_ready(chan, cmd) : -2;
        const int64_t s = bus_reserve(chan, ready, wire_cpu(cmd), cmd, bus_k);
        sleep_until(c, cpu_to_tb(s));
        int n;
        if (g_dsync) {
            n = dev_command(chan, cmd, io, s, true);
        } else {
            sync_to(chan, now());
            n = core::joy(chan, cmd, io, now());
        }
        c.last_end = cpu_to_tb(s + wire_cpu(cmd));
        const bool data = cmd == core::kJoyRead || cmd == core::kJoyWrite;
        if (data && ++g_xfers == g_late_n) {   // the link_late control: this transfer released a row late
            c.last_end += kRowTicks;
            c.last_end_cpu += kRowTicks * kCpu;
            g_late_fired = 1;
            ffcc::status::set("gba_link_late", int(g_late_n));
            ffcc::status::set("gba_link_late_chan", int(chan));
            ffcc::status::set("gba_link_late_cmd", cmd);
        }
        sleep_until(c, c.last_end);
        complete_type(c, n);
        {   // the port's extra word (as the bus model's log): a write's data, a read's word, else the status
            uint32_t v = io[2];
            if (cmd == core::kJoyRead) std::memcpy(&v, io, 4);
            si_log(chan, cmd, n, s, s + wire_cpu(cmd), cmd == core::kJoyWrite ? sent : v);
        }
        ffcc::status::count("gba_joy", "shared_bus");
        return n;
    }
    const int64_t start = std::max(now(), c.last_end + c.delay);
    sleep_until(c, start);
    int n;
    if (g_dsync) {
        n = dev_command(chan, cmd, io, now() * kCpu, true);
    } else {
        sync_to(chan, now());
        n = core::joy(chan, cmd, io, now());
    }
    si_log(chan, cmd, n, now() * kCpu, now() * kCpu + wire_cpu(cmd), n > 0 ? io[n - 1] : 0);   // the answer's last byte (JOYSTAT)
    c.last_end = now() + wire_cpu(cmd) / kCpu;
    const bool data = cmd == core::kJoyRead || cmd == core::kJoyWrite;
    if (data && ++g_xfers == g_late_n) {   // the link_late control: this transfer released a row late
        c.last_end += kRowTicks;
        g_late_fired = 1;
        ffcc::status::set("gba_link_late", int(g_late_n));
        ffcc::status::set("gba_link_late_chan", int(chan));
        ffcc::status::set("gba_link_late_cmd", cmd);
    }
    sleep_until(c, c.last_end);
    complete_type(c, n);
    ffcc::status::count("gba_joy", cmd == core::kJoyPoll ? "poll" : cmd == core::kJoyReset ? "reset"
                                   : cmd == core::kJoyRead ? "read" : "write");
    if (n == 0) ffcc::status::count("gba_joy", "no_response");
    return n;
}

int transfer(s32 chan, int cmd, uint8_t io[5]) {
    if (!bus_model()) return transfer_play(chan, cmd, io);
    Chan& c = g_chan[chan];
    // __GBATransfer: SIGetTypeAsync first; a probe in flight holds the transfer until it completes,
    // and a type that is not a GBA's ends the call with GBA_NOT_READY (no transfer)
    si_get_type(chan);
    if (now() * kCpu < c.probe_end_cpu) sleep_until(c, cpu_to_tb(c.probe_end_cpu));
    if (c.type_result != uint32_t(SI_GBA)) return 0;
    const int64_t ready = ready_cpu(chan, c.delay);
    sleep_until(c, cpu_to_tb(ready));   // the SDK's delay alarm: the bus stays free for the others
    const int64_t s = bus_reserve(chan, ready, wire_cpu(cmd), cmd);   // ready: exact (the sleep rounds up)
    sleep_until(c, cpu_to_tb(s));
    sync_to(chan, now(), true);
    uint32_t sent;
    std::memcpy(&sent, io, 4);
    const int n = core::joy(chan, cmd, io, now());
    sync_to(chan, cpu_to_tb(s + wire_cpu(cmd)), true);   // then the command's transfer time
    uint32_t word = 0;
    std::memcpy(&word, io, 4);
    si_log(chan, cmd, n, s, s + wire_cpu(cmd), cmd == core::kJoyWrite ? sent : cmd == core::kJoyRead ? word : io[2]);
    const bool data = cmd == core::kJoyRead || cmd == core::kJoyWrite;
    if (data && ++g_xfers == g_late_n) {   // the link_late control: this transfer released a row late
        c.last_end += kRowTicks;
        c.last_end_cpu += kRowTicks * kCpu;
        g_late_fired = 1;
        ffcc::status::set("gba_link_late", int(g_late_n));
        ffcc::status::set("gba_link_late_chan", int(chan));
        ffcc::status::set("gba_link_late_cmd", cmd);
    }
    sleep_until(c, c.last_end);
    ffcc::status::count("gba_joy", cmd == core::kJoyPoll ? "poll" : cmd == core::kJoyReset ? "reset"
                                   : cmd == core::kJoyRead ? "read" : "write");
    if (n == 0) ffcc::status::count("gba_joy", "no_response");
    return n;
}

s32 short_cmd(s32 chan, int cmd, u8* status) {
    uint8_t io[5] = {};
    const int n = transfer(chan, cmd, io);
    if (n != 3 || io[0] != 0x00 || io[1] != 0x04) return GBA_NOT_READY;
    *status = io[2] & GBA_JSTAT_MASK;
    return GBA_READY;
}

s32 read_cmd(s32 chan, u8* dst, u8* status) {
    uint8_t io[5] = {};
    if (transfer(chan, core::kJoyRead, io) != 5) return GBA_NOT_READY;
    xfer_in(chan, io);
    if (g_hold_pending[chan]) {   // the link-up hold (above): field by field until the oracle's row
        g_hold_pending[chan] = false;
        const long long r0 = ffcc::runtime::current_row();
        // until current_row() reaches the oracle's row (measured: released at R - 1 the trace showed the
        // link at R - 1; current_row() counts the row whose hook has run)
        while (ffcc::runtime::current_row() < g_hold_row[chan])
            sleep_until(g_chan[chan], now() + 675675);
        char k[40];
        std::snprintf(k, sizeof k, "gba_link_hold_p%d_from", int(chan) + 1);   // the row the ACK came in
        ffcc::status::set(k, r0 + 1);
        std::snprintf(k, sizeof k, "gba_link_hold_p%d_rows", int(chan) + 1);   // rows it was held
        ffcc::status::set(k, ffcc::runtime::current_row() - r0);
        // (Tried and dropped: resuming the per-channel SI replay here, at the oracle's first command
        // of the next frame: mp2_joyboot's and mp2_minigame's first differences unchanged, 2,709 and 3,866.)
    }
    std::memcpy(dst, io, 4);
    *status = io[4] & GBA_JSTAT_MASK;
    return GBA_READY;
}

s32 write_cmd(s32 chan, const u8* src, u8* status) {
    // link_tests' planted control for M2 (e): FFCC_GBA_PLANT_DROP_WRITES=1 loses every GameCube ->
    // GBA word on the wire (no reply), so no handshake can complete
    static const int drop = [] { const char* p = std::getenv("FFCC_GBA_PLANT_DROP_WRITES"); return p && *p == '1'; }();
    uint8_t io[5] = {};
    std::memcpy(io, src, 4);
    if (drop) {
        bus_reserve(chan, ready_cpu(chan, g_chan[chan].delay), wire_cpu(core::kJoyWrite), core::kJoyWrite);
        sleep_until(g_chan[chan], g_chan[chan].last_end);
        ffcc::status::count("gba_joy", "planted_drop");
        return GBA_NOT_READY;
    }
    if (!g_chan[chan].booting) xfer_out(chan, io);   // a JoyBoot's words are not the data link's
    if (transfer(chan, core::kJoyWrite, io) != 1) return GBA_NOT_READY;
    *status = io[0] & GBA_JSTAT_MASK;
    return GBA_READY;
}

// The SDK's synchronous call shape: busy check, the transfer, the result.
template <typename F>
s32 call(s32 chan, u8* status, const char* name, F&& f) {
    ffcc::status::count("gba_calls", name);
    if (!present(chan)) {   // P1's stub behaviour: no device on the channel
        if (status) *status = 0;
        return GBA_NOT_READY;
    }
    power_on();
    Chan& c = g_chan[chan];
    if (c.busy) return GBA_BUSY;
    c.busy = true;
    const s32 r = f();
    c.busy = false;
    return r;
}

uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
void put_le32(uint8_t* p, uint32_t w) { p[0] = uint8_t(w), p[1] = uint8_t(w >> 8), p[2] = uint8_t(w >> 16), p[3] = uint8_t(w >> 24); }

// Where the real BIOS starts a JoyBooted program: 0x02000000, whose word it has rewritten into
// `b 0x020000E0` (ARM EA000036), the JOY-bus entry of the image's header (the client's joybus_entry:
// it presents the initial code, waits for the SDK's echo, then runs start_vector). Measured on a real BIOS in
// the port's cores (a real boot: the first jump out of the BIOS goes to
// 0x02000000, the next to 0x020000E0; EWRAM's word 0 then EA000036, the disc's image has EA00002E,
// `b 0xC0`): which corrects §2.3's "0xE0 never runs".
constexpr uint32_t kBiosEntry = 0x02000000;
constexpr uint32_t kBiosJoyBranch = 0xEA000036u;

// the boot's timeline in status, "pN:what:field:ms" (VI field, virtual ms since boot) per JoyBoot
// step: begin (the image transfer starts), load (the program is in EWRAM and runs)
void note_boot(int chan, const char* what) {
    char v[64];
    std::snprintf(v, sizeof v, "p%d:%s:%u:%lld", chan + 1, what, port_vi_fields(), (long long)(now() / ms(1)));
    ffcc::status::push("gba_boot_timeline", v);
}

// A JoyBoot's image, held through the call's waits, one buffer a channel, never freed or moved. Never a container on
// the calling thread's stack: a rollback restores that stack, and one across the call's end freed the image a second
// time. The snapshot skips the vectors; a replay of the call's start writes the same bytes again.
std::vector<uint8_t> g_boot_img[kCh];
uint8_t* boot_image(s32 chan, const u8* programp, s32 length) {
    std::vector<uint8_t>& b = g_boot_img[chan];
    if (b.empty()) b.resize(GBA_JOYBOOT_PROGRAM_SIZE_MAX + 0x200);
    std::memcpy(b.data(), programp, size_t(length));
    std::memset(b.data() + length, 0, b.size() - size_t(length));
    return b.data();
}

// The port's JoyBoot on a core with no program (see the header).
s32 hle_boot(s32 chan, const u8* programp, s32 length, u8* status) {
    Chan& c = g_chan[chan];
    uint32_t real_len = (uint32_t(length) + 7) & ~7u;
    if (real_len < 0x200) real_len = 0x200;
    uint8_t* const img = boot_image(chan, programp, length);
    img[0xC4] = 0, img[0xC5] = uint8_t(chan), img[0xC6] = 0, img[0xC7] = 0;   // the SDK: chan << 8 at 0xC4
    put_le32(img, kBiosJoyBranch);   // the BIOS's own word at 0x02000000 (see kBiosJoyBranch)
#ifndef FFCC_GBA_PLANT_NO_BOOT_MODE   // link_tests' planted control (c): the BIOS's byte left out
    img[0xC4] = 1;                                   // the BIOS: boot mode 1 = JOY bus (GBATEK, inferred)
#endif
    const int fixed = g_race_fix ? port_gba_race_fix(img, real_len) : 0;
    ffcc::status::set("gba_race_fix", fixed);
    const uint32_t initial_code = le32(img + 0xAC);
    // the transfer, the core "in the BIOS" (not run): F23 status, F25 reset, F27 status, F29 read
    // of the key; F31's key write, realLength / 4 data writes and the CRC write; F33's read
    c.booting = true;
    c.boot_begin = now();
    c.boot_len = real_len;
    note_boot(chan, "begin");
    c.boot_cur = real_len;   // GBAGetProcessStatus during the modelled transfer (its 5,500 ms scale)
    {
        const uint32_t writes = 1 + real_len / 4 + 1;
        int64_t t = std::max(now(), c.last_end + c.delay);
        t += 3 * (wire_ticks(core::kJoyPoll) + c.delay) + 2 * (wire_ticks(core::kJoyRead) + c.delay);
        c.xfer_t0 = t;   // the first image write (the key's); then one write per word and the CRC's
        t += int64_t(writes) * (wire_ticks(core::kJoyWrite) + c.delay);
        c.xfer_t1 = t;
        if (g_fast_boot) {
            // gba_fast_boot on: the transfer ends as soon as the game is ready for a GBA (g_boot_ready: its
            // title has put GbaQue in controller mode), at the latest at the console's end. On a console the 14.7 s
            // transfer always ends after the title, so JoyBus reads controller mode at the JoyBoot's return and goes
            // straight to the CRC check and the link. Ended before the title (measured with no wait: the program at
            // field 8), the JoyBoot's return reads no controller mode: InitialCode then waits 2 s for a client still
            // at JOYSTAT 0x08 (state 2's timeout, the design notes), and the link ends in state 0x3B (the GBA stopped),
            // which only the JoyBoot's return or an error leaves: never controller mode (state 6), unlike the console.
            // FFCC_GBA_PLANT_FAST_NOW=1 (pane_tests --boot-status's control): that early end, planted
            static const bool now_plant = [] { const char* p = std::getenv("FFCC_GBA_PLANT_FAST_NOW"); return p && *p == '1'; }();
            while (!now_plant && now() < t && !(g_boot_ready && g_boot_ready()))
                sleep_until(c, std::min(t, now() + kRowTicks / 2));
        } else {
            sleep_until(c, t);
        }
    }
    c.last_end = now();
    c.last_end_cpu = now() * kCpu;   // the transfer's time is the console's, not the shared bus's (X1)
    c.booting = false;
    core::load(chan, img, real_len, kBiosEntry, now(), true);
    note_boot(chan, "load");
    ffcc::status::count("gba_boot", g_fast_boot ? "hle_load_fast" : "hle_load");
    // F35: poll until exactly 0x08 (10 s from F33), then F37 / F39 with the 8 ms delay on the read
    const int64_t deadline = now() + ms(10000);
    u8 st = 0;
    for (;;) {
        uint8_t io[5] = {};
        const int n = transfer(chan, core::kJoyPoll, io);
        if (n != 3 || io[0] != 0x00 || io[1] != 0x04) return GBA_NOT_READY;
        st = io[2] & GBA_JSTAT_MASK;
        *status = st;
        if (now() - c.boot_begin >= 0 && deadline <= now()) return GBA_JOYBOOT_UNKNOWN_STATE;
        if (st & 0x32) return GBA_JOYBOOT_UNKNOWN_STATE;
        if (st == 0x08) break;
    }
    c.delay = ms(8);
    u8 code[4];
    s32 r = read_cmd(chan, code, status);
    c.delay = kSdkDelay;
    if (r != GBA_READY) return r;
    if (le32(code) != initial_code) return GBA_JOYBOOT_UNKNOWN_STATE;
    r = write_cmd(chan, code, status);
    if (r != GBA_READY) return r;
    *status = 0;   // F39
    ffcc::status::count("gba_boot", "ok");
    return GBA_READY;
}

// The SDK's opening on a core running a program (see the header).
s32 running_boot(s32 chan, u8* status) {
    Chan& c = g_chan[chan];
    c.open_n = 0;
    s32 r = short_cmd(chan, core::kJoyPoll, status);
    if (r != GBA_READY) return r;
    c.open_st[c.open_n++] = *status;
    r = short_cmd(chan, core::kJoyReset, status);
    if (r != GBA_READY) return r;
    c.open_st[c.open_n++] = *status;
    if (*status != 0x08) return GBA_JOYBOOT_UNKNOWN_STATE;   // F25: D54[37]
    r = short_cmd(chan, core::kJoyPoll, status);
    if (r != GBA_READY) return r;
    c.open_st[c.open_n++] = *status;
    if (*status != 0x18) return GBA_JOYBOOT_UNKNOWN_STATE;   // F27: D54[0]
    u8 key[4];
    r = read_cmd(chan, key, status);   // F27's read of the BIOS key: no program can answer the exchange
    return r != GBA_READY ? r : GBA_JOYBOOT_UNKNOWN_STATE;
}

// ---- the SDK's own GBAJoyBoot ------------------------------------------------
// GBAKey.c's DSP task on the host: the BIOS's challenge (as the GBA holds it: readbuf[0] |
// readbuf[1] << 8 | ..), the logo's palette (0-6) and speed (-4..4) and the program's length give
// keyA (the running key F95 steps per word) and keyB (the first word written: the palette/speed
// code, the length in 8-byte units past the 0x200 header, their byte sum, each byte's top bit set,
// XORed with a word of the ucode's signature). Derived from the game's own DSP ucode (the excluded
// GBAKey.c's GBAKeyDspTaskIram, disassembled; never in git; tools/p3/gba_key.py): the closed form,
// written from that reading;
// the check values (this game's LLE trace: challenge C4AF9AC7, palette 6, speed 2, length 0x2E058 -> keyA ABCBFFB4,
// keyB 8A87D2B8; link_tests --bios checks them). Speed < 0 needs a coefficient-ROM constant no trace
// shows (DROM[0x171B]): refused (false; the SDK path returns GBA_JOYBOOT_UNKNOWN_STATE). The
// game always passes speed 2 (p_minigame.cpp, JoyBus).
bool joyboot_keys(uint32_t challenge, int palette, int speed, int32_t length, uint32_t* key_a, uint32_t* key_b) {
    *key_a = challenge ^ 0x6F646573u;   // 0x0096-0x00C8: XOR "sedo" (DROM-built)
    const uint32_t p = uint32_t(palette) & 0xFFFF;
    const int s = int8_t(uint8_t(speed));
    uint32_t pc;   // the palette/speed code
    if (s > 0) pc = (p << 4 & 0xFFFF) | (uint32_t(2 * (s - 1)) & 0xFFFF);
    else if (s == 0) pc = (p << 1 & 0xFFFF) | 0x70;
    else return *key_b = 0, false;
    const int32_t r8 = (length + 7) & ~7;   // the 8-byte units past the 0x200 header
    const uint32_t n = uint32_t(r8 > 0x200 ? (r8 - 0x200) >> 3 : 0) & 0xFFFF;
    const uint32_t sw = (n & 0x3F80) << 1 | (n & 0x7F);   // 7 bits a byte
    const uint32_t h = pc | (n >> 14 & 1);
    const uint32_t sum = (h & 0xFF) + (sw & 0xFF) + (sw >> 8);
    const uint32_t hi = h | (sum & 0xFF) << 8 | 0x8080, lo = sw | 0x8080;
    *key_b = (hi << 16 | lo) ^ (sw & 0x200 ? 0x6F646573u : 0x6177614Bu);   // "sedo" or "Kawa" by bit 9
    return true;
}

// The GBA's own clock in cycles (frames x 280,896 + VCOUNT x 1,232), for diagnostics.
uint64_t gba_time(s32 chan) {
    return core::stats(chan).frames * 280896ull + uint64_t(core::read8(chan, 0x04000006)) * 1232ull;
}

// F72: the boot CRC (D54's poly 0xA1C1) over one word, low bit first.
uint32_t boot_crc(uint32_t crc, uint32_t w) {
    for (int i = 0; i < 32; ++i, w >>= 1) crc = (w ^ crc) & 1 ? crc >> 1 ^ 0xA1C1u : crc >> 1;
    return crc;
}

// the control (link_tests --bios): FFCC_GBA_PLANT_BAD_KEY=1 flips keyB's low bit, so the BIOS
// refuses the transfer (no client).
bool plant_bad_key() {
    static const bool on = [] { const char* p = std::getenv("FFCC_GBA_PLANT_BAD_KEY"); return p && *p == '1'; }();
    return on;
}

// The decomp's src/gba/GBAJoyBoot.c (CC0) step by step, as GBAJoyBoot runs it (GBAJoyBootAsync, then
// __GBASync), with D54's constants resolved: F23-F27 the opening (status; reset,
// which must answer 0x08; status, 0x18), F29 the challenge read and __GBAX02's DSP task (joyboot_keys:
// its time not modelled, *inferred* small against the 15 s transfer), __GBAX01's checks and keyB,
// F31 per write completion (the flag check, the word, the CRC from 0xC0, the key from 0xC0 on, the
// dummy words around 0x1F8 for F33), F33 the BIOS's answer against their products, F35 the poll for
// status 8 (10 s), F37 the 8 ms delay and the initial-code read, F39 its echo. Every transfer goes
// through the wire model (transfer(): the per-channel or shared-bus model, virtual time).
s32 sdk_boot(s32 chan, s32 palette, s32 speed, const u8* programp, s32 length, u8* status) {
    Chan& c = g_chan[chan];
    struct Booting {   // GBAGetProcessStatus: bootInfo->callback set for the whole call, begin 0 until X01
        Chan& c;
        explicit Booting(Chan& ch) : c(ch) { c.booting = true, c.boot_begin = -1, c.boot_cur = 0; }
        ~Booting() { c.booting = false; }
    } booting(c);
    ffcc::status::count("gba_boot", "sdk");
    const int64_t t_call = now();
    const uint64_t g_call = gba_time(chan);
    c.open_n = 0;
    s32 r = short_cmd(chan, core::kJoyPoll, status);   // F23
    if (r != GBA_READY) return r;
    c.open_st[c.open_n++] = *status;
    r = short_cmd(chan, core::kJoyReset, status);   // F25
    if (r != GBA_READY) return r;
    c.open_st[c.open_n++] = *status;
    if (*status != 0x08) return GBA_JOYBOOT_UNKNOWN_STATE;   // D54[37]
    r = short_cmd(chan, core::kJoyPoll, status);   // F27
    if (r != GBA_READY) return r;
    c.open_st[c.open_n++] = *status;
    if (*status != 0x18) return GBA_JOYBOOT_UNKNOWN_STATE;   // D54[0]
    u8 readbuf[4];
    r = read_cmd(chan, readbuf, status);   // F29 -> __GBAX02: the DSP task
    if (r != GBA_READY) return r;
    uint32_t key_a, key_b;
    if (!joyboot_keys(le32(readbuf), palette, speed, length, &key_a, &key_b)) {
        ffcc::status::count("gba_boot", "sdk_speed_unsupported");
        return GBA_JOYBOOT_UNKNOWN_STATE;
    }
    if (plant_bad_key()) key_b ^= 1;
    // __GBAX01
    if (!readbuf[3] || !readbuf[2] || !(key_a & 0x8000) || !readbuf[1] || !(key_a >> 15) || !readbuf[0])
        return GBA_JOYBOOT_UNKNOWN_STATE;
    uint32_t real_len = (uint32_t(length) + 7) & ~7u;
    if (real_len < 0x200) real_len = 0x200;
    uint32_t crc = 0x15A0, cur = 0, initial_code = 0, dummy[8] = {};
    c.boot_len = real_len;
    c.boot_begin = now();
    note_boot(chan, "begin");
    u8 wb[4];
    // the oracle's boot timing (OracleBoot; comparison mode with its SI log): its DSP key step before
    // keyB, its transfer's length after the last write
    static const bool timing_env = [] { const char* p = std::getenv("FFCC_GBA_BOOT_TIMING"); return !(p && *p == '0'); }();
    const OracleBoot* ob = nullptr;
    if (timing_env && g_sdk_types && g_real_boot && size_t(c.real_boots) < g_oracle_boots[chan].size())
        ob = &g_oracle_boots[chan][size_t(c.real_boots)];
    ++c.real_boots;
    if (ob) {
        sleep_until(c, c.last_end + ob->dsp_cpu / kCpu - c.delay);   // the write's own SDK delay follows
        ffcc::status::count("gba_boot", "oracle_timing");
    }
    const int64_t t_first_write = std::max(now(), c.last_end + c.delay);
    const uint64_t g_first = gba_time(chan);
    put_le32(wb, key_b);
    r = write_cmd(chan, wb, status);
    if (r != GBA_READY) return r;
    // the connection-race fix (on in play and comparison mode, FFCC_GBA_RACE_FIX=0 off) in the
    // bytes sent, as hle_boot loads it and as the oracle's `$Fix GBA connections` patches the image in
    // MEM1 before its JoyBoot sends it; applied only to the original client
    uint8_t* const img = boot_image(chan, programp, length);
    const int fixed = g_race_fix ? port_gba_race_fix(img, size_t(length)) : 0;
    ffcc::status::set("gba_race_fix", fixed);
    core::expect_image(chan, img, size_t(length));   // compared at the hand-over
    const u8* p = img;
    s32 left = length;
    int i = 4;   // bootInfo->i: the byte loop leaves 4; only 0x1FC sets 1 (the dummy-word products)
    for (bool first = true;; ) {   // F31, once per write completion
        if (first) {
            first = false;
        } else if (!(*status & 0x20) || ((*status & 0x10) >> 4) != ((cur & 4) >> 2)) {
            ffcc::status::count("gba_boot", "sdk_bad_flag");
            return GBA_JOYBOOT_UNKNOWN_STATE;
        } else {
            cur += 4;
        }
        c.boot_cur = cur;
        if (cur > real_len) break;
        uint32_t w;
        if (cur < real_len) {
            w = 0;
            for (i = 0; i < 4; ++i)
                if (left != 0) w |= uint32_t(*p++) << (i * 8), --left;
            if (cur == 0xAC) initial_code = w;
            else if (cur == 0xC4) w = uint32_t(chan) << 8;
            if (cur >= 0xC0) crc = boot_crc(crc, w);
            if (cur == 0x1F8) dummy[0] = w;
            else if (cur == 0x1FC) i = 1, dummy[1] = w;
        } else {
            w = crc | cur << 16;
        }
        if (cur > 0xBF) {
            key_a = key_a * 0x6177614Bu + 1;   // F95
            w ^= key_a;
            w ^= uint32_t(-int32_t(cur + 0x2000000));
            w ^= 0x20796220u;
        }
        if (cur == 0x1F8) dummy[2] = w;
        if (i < 4) {   // i == 1: dummyWord[3] = w; [4] = [2] * [3]; [5] = [0] * [1]; [6] = [0] * [3]
            dummy[3] = w;
            dummy[4] = dummy[2] * dummy[3];
            dummy[5] = dummy[0] * dummy[1];
            dummy[6] = dummy[0] * dummy[3];
        }
        put_le32(wb, w);
        {   // a control (the bug it stands for: the data link's planted-CRC control firing on a boot
            // word): FFCC_GBA_PLANT_BOOT_FLIP=offset (hex) flips bit 16 of that word on the wire, in each
            // channel's first boot that reaches it; the BIOS then refuses that boot (no hand-over)
            static const long flip = [] { const char* p = std::getenv("FFCC_GBA_PLANT_BOOT_FLIP"); return p && *p ? std::strtol(p, nullptr, 16) : -1L; }();
            static bool flipped[4] = {};
            if (flip >= 0 && cur == uint32_t(flip) && !flipped[chan]) {
                flipped[chan] = true;
                wb[2] ^= 0x01;
                ffcc::status::count("gba_boot", "planted_flip");
            }
        }
        if (ob) {   // paced to the oracle's transfer: write i starts no earlier than its share of the oracle's length
            const int64_t writes = int64_t(real_len / 4) + 2;   // keyB, the data words, the CRC
            const int64_t i = int64_t(cur / 4) + 1;
            sleep_until(c, t_first_write + ob->xfer_cpu / kCpu * i / writes - c.delay);
        }
        r = write_cmd(chan, wb, status);
        if (r != GBA_READY) return r;
    }
    r = read_cmd(chan, readbuf, status);   // F33: the BIOS's answer
    if (r != GBA_READY) return r;
    const uint32_t answer = le32(readbuf);
    if (answer != dummy[4] && answer != dummy[5] && answer != dummy[6]) {
        ffcc::status::count("gba_boot", "sdk_refused");
        return GBA_JOYBOOT_UNKNOWN_STATE;
    }
    const int64_t start = now();
    const uint64_t g_answer = gba_time(chan);
    int f35_polls = 0;
    u8 f35_first = 0xFF;
    for (;;) {   // F35: until status is exactly 8 (10 s)
        r = short_cmd(chan, core::kJoyPoll, status);
        if (r != GBA_READY) return r;
        if (f35_polls++ == 0) f35_first = *status;
        if (now() - start >= ms(10000) || (*status & 0x32)) return GBA_JOYBOOT_UNKNOWN_STATE;
        if (*status == 8) break;
    }
    // the bytes the BIOS took: EWRAM against the image sent, compared by the core at the BIOS's
    // hand-over, before the program runs (expect_image; at the answer, F33, the BIOS still holds back
    // the image's last 60 bytes, and by F35's status 8 the minigame's manager has already written
    // EWRAM: both measured), but word 0 and 0xC4-0xC7, which the BIOS rewrites
    const long long bytes_diff = core::stats(chan).handover_diff;
    // diagnostics (the look): EWRAM against the bytes sent right after F35 (but word 0 and
    // 0xC4-0xC7), the header's complement, a hash of the image
    int ew_diff = 0;
    uint32_t ew_first = 0xFFFFFFFFu, img_hash = 2166136261u;
    for (s32 o = 0; o < length; ++o) {
        img_hash = (img_hash ^ img[size_t(o)]) * 16777619u;
        if (o < 4 || (o >= 0xC4 && o < 0xC8)) continue;
        if (core::read8(chan, 0x02000000u + uint32_t(o)) != img[size_t(o)]) {
            if (!ew_diff) ew_first = uint32_t(o);
            ++ew_diff;
        }
    }
    uint32_t hsum = 0x19;
    for (int o = 0xA0; o <= 0xBC && o < length; ++o) hsum += img[size_t(o)];
    const bool hdr_ok = length > 0xBD && uint8_t(-int(hsum)) == img[0xBD];
    c.delay = ms(8);   // F35 -> F37: __GBASetDelay around the read
    r = read_cmd(chan, readbuf, status);
    c.delay = kSdkDelay;
    if (r != GBA_READY) return r;
    // (Tried and dropped: resuming the preload route's per-channel SI replay here, at this boot's
    // end in the oracle's sequence: the link came up 7 rows early instead of 5, mp2_minigame's game
    // state parted at row 3,737 instead of 3,866.)
    // every real boot the BIOS took (each judged for correctness, the minigame's second one too):
    // "port:start_ms:ms:entry:c4:c5:bytes_diff:ret:code" (code: the word the program presented, F37)
    const auto boot_log = [&](int ret) {
        char v[128];
        std::snprintf(v, sizeof v, "%d:%lld:%lld:%08X:%u:%u:%lld:%d:%08X", int(chan) + 1, (long long)(t_call / ms(1)),
                      (long long)((now() - t_call) / ms(1)), core::stats(chan).entry, core::read8(chan, 0x020000C4),
                      core::read8(chan, 0x020000C5), bytes_diff, ret, le32(readbuf));
        ffcc::status::push("gba_boot_log", v);
        // diagnostics (the look at the BIOS's refusals): GBA ms from its last HardReset to the
        // call, the first write and the answer; F35's polls, its first status and its ms; the CPU after
        const core::Stats s = core::stats(chan);
        const auto gms = [&](uint64_t g) { return s.hard_reset_at ? (long long)((g - s.hard_reset_at) / 16780) : -1LL; };
        std::snprintf(v, sizeof v, "%d:hr%llu:pf%llu:call%lld:first%lld:answer%lld:f35n%d:f35s%02X:f35ms%lld:pc%08X",
                      int(chan) + 1, (unsigned long long)s.hard_resets, (unsigned long long)s.postflg_fixes, gms(g_call),
                      gms(g_first), gms(g_answer), f35_polls, f35_first, (long long)((now() - start) / ms(1)), s.pc);
        ffcc::status::push("gba_boot_diag", v);
        const uint32_t fw = ew_first & ~3u;
        std::snprintf(v, sizeof v, "%d:ewdiff%d:ewfirst%X:hdr%d:img%08X:c8%08X:ew%08X:sent%08X", int(chan) + 1, ew_diff,
                      ew_first, int(hdr_ok), img_hash, length > 0xCC ? le32(&img[0xC8]) : 0u,
                      ew_diff ? core::read32(chan, 0x02000000u + fw) : 0u, ew_diff ? le32(&img[fw]) : 0u);
        ffcc::status::push("gba_boot_img", v);
    };
    if (le32(readbuf) != initial_code) {
        ffcc::status::count("gba_boot", "sdk_initial_code");
        boot_log(GBA_JOYBOOT_UNKNOWN_STATE);   // the minigame's manager presents its own "AMGR" (p_minigame's ret-3 path)
        return GBA_JOYBOOT_UNKNOWN_STATE;
    }
    boot_log(GBA_READY);
    r = write_cmd(chan, readbuf, status);   // F39
    if (r != GBA_READY) return r;
    *status = 0;
    ffcc::status::count("gba_boot", "sdk_ok");
    note_boot(chan, "load");
    {   // the call's virtual time (corpus.py --tag bios reports it against the oracle's) and the boot
        // correctness: where the BIOS handed over, the header bytes it wrote (0xC4 boot mode, 0xC5 the
        // channel) and EWRAM against the bytes sent (but word 0, which the BIOS rewrites, and 0xC4-0xC7)
        char k[40];
        const int p = int(chan) + 1;
        std::snprintf(k, sizeof k, "gba_boot_p%d_ms", p);
        ffcc::status::set(k, (long long)((now() - t_call) / ms(1)));
        std::snprintf(k, sizeof k, "gba_boot_p%d_entry", p);
        ffcc::status::set(k, (long long)core::stats(chan).entry);
        std::snprintf(k, sizeof k, "gba_boot_p%d_c4", p);
        ffcc::status::set(k, (long long)core::read8(chan, 0x020000C4));
        std::snprintf(k, sizeof k, "gba_boot_p%d_c5", p);
        ffcc::status::set(k, (long long)core::read8(chan, 0x020000C5));
        std::snprintf(k, sizeof k, "gba_boot_p%d_bytes_diff", p);
        ffcc::status::set(k, bytes_diff);
    }
    return GBA_READY;
}

}  // namespace

extern "C" {

void GBAInit(void) {
    read_config();
    ffcc::status::count("gba_calls", "GBAInit");
    for (Chan& c : g_chan) {
        c.delay = kSdkDelay;
        OSInitThreadQueue(&c.queue);
    }
    ffcc::status::set("gba_ports", (long long)g_mask);
    ffcc::status::set("gba_compare", (long long)g_compare);
}

s32 GBAGetStatus(s32 chan, u8* status) {
    chan = link_chan(chan);   // the second JoyBus's channels are 4-7
    return call(chan, status, "GBAGetStatus", [&] { return short_cmd(chan, core::kJoyPoll, status); });
}

s32 GBAReset(s32 chan, u8* status) {
    chan = link_chan(chan);   // the second JoyBus's channels are 4-7
    return call(chan, status, "GBAReset", [&] { return short_cmd(chan, core::kJoyReset, status); });
}

s32 GBARead(s32 chan, u8* dst, u8* status) {
    chan = link_chan(chan);   // the second JoyBus's channels are 4-7
    return call(chan, status, "GBARead", [&] { return read_cmd(chan, dst, status); });
}

s32 GBAWrite(s32 chan, u8* src, u8* status) {
    chan = link_chan(chan);   // the second JoyBus's channels are 4-7
    return call(chan, status, "GBAWrite", [&] { return write_cmd(chan, src, status); });
}

s32 GBAJoyBoot(s32 chan, s32 palette_color, s32 palette_speed, u8* programp, s32 length, u8* status) {
    chan = link_chan(chan);   // the second JoyBus's channels are 4-7
    // GBAJoyBootAsync's validation (GBA_JOYBOOT_ERR_INVALID), before anything touches the channel
    if ((chan & ~3) && !(chan < kCh && present(chan))) return GBA_JOYBOOT_ERR_INVALID;   // 4-7
    if (length == 0 || length > GBA_JOYBOOT_PROGRAM_SIZE_MAX) return GBA_JOYBOOT_ERR_INVALID;
    if (palette_speed < -4 || palette_speed > 4 || palette_color < 0 || palette_color > 6) return GBA_JOYBOOT_ERR_INVALID;
    if (programp[0xAC] * programp[0xAD] * programp[0xAE] * programp[0xAF] == 0) return GBA_JOYBOOT_ERR_INVALID;
    return call(chan, status, "GBAJoyBoot", [&] {
        if (g_real_boot) return sdk_boot(chan, palette_color, palette_speed, programp, length, status);   // M9
        if (core::has_program(chan))   // the client's 08 08 28 either way
            return core::bios() ? sdk_boot(chan, palette_color, palette_speed, programp, length, status)
                                : running_boot(chan, status);
        return hle_boot(chan, programp, length, status);
    });
}

s32 GBAGetProcessStatus(s32 chan, u8* percentp) {
    chan = link_chan(chan);   // the second JoyBus's channels are 4-7
    if (!present(chan)) return GBA_READY;
    const Chan& c = g_chan[chan];
    if (c.booting) {
        u8 percent = u8(uint64_t(c.boot_cur) * 100 / (c.boot_len ? c.boot_len : 1));
        const int64_t t = now() - c.boot_begin;
        if (c.boot_begin >= 0 && t < ms(5500)) percent = u8(int64_t(percent) * t / ms(5500));   // begin != 0
        if (percentp) *percentp = percent >= 100 ? 100 : percent;
        return GBA_BUSY;
    }
    return c.busy ? GBA_BUSY : GBA_READY;
}

// Tests: the host's key step (sdk_boot's) on its own.
void port_gba_joyboot_keys(uint32_t challenge, int palette, int speed, int32_t length, uint32_t* key_a, uint32_t* key_b) {
    joyboot_keys(challenge, palette, speed, length, key_a, key_b);
}

}  // extern "C"
