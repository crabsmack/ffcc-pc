// port/runtime/replay.h: the two replays the port's runtime drives from a Dolphin run, as plain data structures with no Windows or Aurora dependency, so port/tests/w12_*.cpp test
// exactly the code the exe runs.
//
//   RefTrace      the columns of a v1 reference trace (tools/dolphin/trace_schema.toml) the
//                 replays need: io_busy, vi, input0, rows.
//   LoadSchedule  the load-latency replay mapping (FFCC_LOAD_REPLAY): which port frame each
//                 asynchronous DVD completion is released in.
//   PadReplay     the FFCCPAD1 pad replay file (FFCC_PAD_REPLAY, tools/port/run.py's format).
//
// The load-latency mapping ("the boot-to-title trace (rows 0-482) must be equal under
// replay"). Row r is written at the entry of the game's r-th CPad::Frame; "frame r" is the game
// frame that follows (calc, the Flip's VI wait, draws). In the reference, a busy run [a, b] is a
// maximal span of rows with io_busy = 1 (the File queue holds a handle at the row's hook): the
// game opened a file in frame a-1 whose read was still outstanding at rows a..b and was done and
// closed in frame b (io_busy 0 at row b+1). The port numbers its asynchronous DVD commands in
// issue order (Aurora patch 0003's submit hook, port/sdk/aurora_bridge.cpp); a command issued
// during frame r (r = -1 before the first hook) is
//   - held, if r+1 lies in a busy run [a, b] of the reference: released at the first VI field
//     boundary of frame b - lead (lead = 1: delivered in that frame's Flip, so the game's poller in
//     frame b sees it done and closes the file, as the reference's io_busy 0 at row b+1 says), or
//     at the next field if b - lead <= r;
//   - released at the next field (the default) if row r+1 is not busy in the reference: the read
//     finished inside the frame it was issued in, as Dolphin's synchronous and short reads do;
//   - unmatched if r+1 is past the reference's last row: released at the next field, logged and
//     counted (status load_replay_unmatched).
// A busy run no port command was held for is counted as unused (load_replay_runs_unused): the
// port was idle where Dolphin was loading. The issue-order numbering is what ties a command to the
// reference: completions are delivered in id order at their release fields (port/sdk/irq.cpp).
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace ffcc::runtime {

// ---- the reference trace ------------------------------------------------------------------------
struct RefTrace {
    std::vector<uint8_t> io_busy;
    std::vector<uint32_t> vi;
    std::vector<uint16_t> input0;
    std::string error;
    size_t rows() const { return io_busy.size(); }

    // v1 or v2 file: 64-byte header ("FFCTRACE", u16 schema 1 or 2, u16 header bytes, u16 row
    // bytes, ...), then big-endian rows (204 or 500 bytes: a v2 row starts with its v1 row, so the
    // offsets hold in both); io_busy at +26 (u8), input0 at +44 (u16), vi at +188 (u32).
    bool load(const char* path) {
        error.clear();
        FILE* f = std::fopen(path, "rb");
        if (f) std::setvbuf(f, nullptr, _IOFBF, 1u << 20);   // big reads at low I/O priority (tools/port/lowio_scan.py)
        if (!f) {
            error = std::string("cannot open ") + path;
            return false;
        }
        std::vector<uint8_t> data;
        uint8_t buf[1 << 16];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
        std::fclose(f);
        return parse(data.data(), data.size());
    }
    bool parse(const uint8_t* d, size_t size) {
        auto u16 = [&](size_t o) { return uint32_t(d[o] << 8 | d[o + 1]); };
        auto u32 = [&](size_t o) { return uint32_t(d[o]) << 24 | uint32_t(d[o + 1]) << 16 | uint32_t(d[o + 2]) << 8 | d[o + 3]; };
        if (size < 64 || std::memcmp(d, "FFCTRACE", 8) != 0 || (u16(8) != 1 && u16(8) != 2)) {
            error = "not a v1/v2 FFCTRACE file";
            return false;
        }
        const uint32_t hdr = u16(10), row = u16(12);
        if (hdr != 64 || row != (u16(8) == 1 ? 204u : 500u)) {
            error = "unexpected header/row size";
            return false;
        }
        const size_t rows = (size - hdr) / row;
        io_busy.resize(rows);
        vi.resize(rows);
        input0.resize(rows);
        for (size_t i = 0; i < rows; ++i) {
            const size_t o = hdr + i * row;
            io_busy[i] = d[o + 26];
            input0[i] = uint16_t(u16(o + 44));
            vi[i] = u32(o + 188);
        }
        return true;
    }
};

// ---- the load-latency replay --------------------------------------------------------------------
class LoadSchedule {
public:
    enum Kind : uint8_t { Default, Held, Unmatched };
    struct Decision {
        Kind kind;
        int release_frame;  // the frame whose first field boundary delivers it (Held); -1 otherwise
        int run;            // the reference busy run (Held), -1 otherwise
    };
    struct Run {
        int first, last;
        int held;  // port commands held for it
    };

    void init(const std::vector<uint8_t>& busy, int lead = 1) {
        lead_ = lead;
        rows_ = int(busy.size());
        runs_.clear();
        run_of_.assign(busy.size(), -1);
        for (int i = 0; i < rows_;) {
            if (!busy[i]) {
                ++i;
                continue;
            }
            int j = i;
            while (j + 1 < rows_ && busy[j + 1]) ++j;
            for (int k = i; k <= j; ++k) run_of_[k] = int(runs_.size());
            runs_.push_back({i, j, 0});
            i = j + 1;
        }
    }
    int rows() const { return rows_; }
    int lead() const { return lead_; }
    const std::vector<Run>& runs() const { return runs_; }

    // A command issued during frame `frame` (-1: before the first CPad::Frame).
    Decision issue(int frame) {
        const int next = frame + 1;
        if (next < 0 || next >= rows_) return {Unmatched, -1, -1};
        const int run = run_of_[next];
        if (run < 0) return {Default, -1, -1};
        runs_[run].held++;
        int rel = runs_[run].last - lead_;
        if (rel < frame) rel = frame;  // already due: the next field
        return {Held, rel, run};
    }
    int runs_unused() const {
        int n = 0;
        for (const Run& r : runs_) n += r.held == 0;
        return n;
    }

private:
    int lead_ = 1;
    int rows_ = 0;
    std::vector<Run> runs_;
    std::vector<int> run_of_;
};

// ---- the pad replay ----------------------------------------------------------------------------
// FFCCPAD1 (tools/port/run.py): little-endian 32-byte header (char magic[8], u32 version 1, u32
// rows, u32 pads 4, u32 record_bytes 12, u32 first_poll, u32 flags), then rows x pads records of
// {u16 button, s8 stickX, stickY, substickX, substickY, u8 triggerL, triggerR, analogA, analogB,
// s8 err, u8 pad}. Record k (pad p) is what PADRead returns during game frame k. Past the end:
// pad 1 neutral (err 0), pads 2-4 absent (err -1). flags: bit 0 = run.py dropped a press; bit 1 (kPadPorts) = a
// played run's recording (debug/play_record.h): a port holds a controller in the rows whose record has one, not
// in the whole run.
constexpr uint32_t kPadPorts = 2;
struct PadRecord {
    uint16_t button;
    int8_t stickX, stickY, substickX, substickY;
    uint8_t triggerL, triggerR, analogA, analogB;
    int8_t err;
};

struct PadReplay {
    uint32_t rows = 0, pads = 0, first_poll = 0, flags = 0;
    std::vector<PadRecord> records;  // rows * pads
    std::string error;

    bool load(const char* path) {
        error.clear();
        FILE* f = std::fopen(path, "rb");
        if (f) std::setvbuf(f, nullptr, _IOFBF, 1u << 20);   // big reads at low I/O priority (tools/port/lowio_scan.py)
        if (!f) {
            error = std::string("cannot open ") + path;
            return false;
        }
        std::vector<uint8_t> data;
        uint8_t buf[1 << 16];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
        std::fclose(f);
        return parse(data.data(), data.size());
    }
    bool parse(const uint8_t* d, size_t size) {
        auto le32 = [&](size_t o) { return uint32_t(d[o]) | uint32_t(d[o + 1]) << 8 | uint32_t(d[o + 2]) << 16 | uint32_t(d[o + 3]) << 24; };
        if (size < 32 || std::memcmp(d, "FFCCPAD1", 8) != 0 || le32(8) != 1) {
            error = "not an FFCCPAD1 v1 file";
            return false;
        }
        rows = le32(12);
        pads = le32(16);
        const uint32_t rec = le32(20);
        first_poll = le32(24);
        flags = le32(28);
        if (pads != 4 || rec != 12 || size < 32 + uint64_t(rows) * pads * rec) {
            error = "FFCCPAD1: bad pads/record size or truncated";
            return false;
        }
        records.resize(size_t(rows) * pads);
        for (size_t i = 0; i < records.size(); ++i) {
            const uint8_t* p = d + 32 + i * rec;
            PadRecord& r = records[i];
            r.button = uint16_t(p[0] | p[1] << 8);
            r.stickX = int8_t(p[2]);
            r.stickY = int8_t(p[3]);
            r.substickX = int8_t(p[4]);
            r.substickY = int8_t(p[5]);
            r.triggerL = p[6];
            r.triggerR = p[7];
            r.analogA = p[8];
            r.analogB = p[9];
            r.err = int8_t(p[10]);
        }
        return true;
    }
    // The record pad `pad` reads during game frame `frame`.
    PadRecord at(long long frame, int pad) const {
        if (frame >= 0 && uint64_t(frame) < rows && pad >= 0 && uint32_t(pad) < pads)
            return records[size_t(frame) * pads + pad];
        PadRecord r{};
        r.err = pad == 0 ? 0 : -1;
        return r;
    }
};

}  // namespace ffcc::runtime
