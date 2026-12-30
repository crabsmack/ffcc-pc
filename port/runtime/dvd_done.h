// port/runtime/dvd_done.h: the oracle's DVD completions as recorded, the load replay's
// table of when each DVD command the game issued became visible to it: plain data and the two release rules, with
// no Windows or Aurora dependency, so port/tests test exactly the code the exe runs.
//
// The table (FFCDVDR1, tools/corpus/dvd_log.py record, from the oracle's DVD log, tools/dolphin/patches/dvdlog.diff):
// per command the game issued (DVDReadAsyncPrio), in issue order: the frame it was issued in and its index there
// (the port's numbering: port/runtime/runtime.cpp on_release), its length (the key's check), the drive's completion
// on the port's clock (the VI field and the ticks into it) and the game's observation: the frame of the first poll
// (CFile::CheckQueue's DVDGetCommandBlockStatus) that read it done and how many polls of it in that frame read it
// busy before.
//
// The port's game code takes no virtual time, so a poll the oracle's game made after a completion inside a frame
// comes before it on the port's clock: placing a completion at the oracle's tick alone would hide it from the poll
// that saw it (tas_y5_meteo row 40,601, two reads issued, finished and closed inside one frame). So a
// replayed command is delivered by whichever rule comes first:
//   - the poll rule: the poll the oracle's game observed it at (a poll in a later frame than the observation's, or
//     in that frame after as many busy polls as the oracle's game made);
//   - the time rule: the oracle's completion tick, from the observation's frame on (a game spinning on the read,
//     CFile::SyncCompleted, polls as often as the console's CPU allows: hundreds of thousands of times on the
//     oracle, once per event on the port, so its poll count says nothing; its clock reaching the oracle's
//     completion does). Before the observation's frame the tick is deferred to the poll rule: no poll of an
//     earlier frame may see a command the oracle's game first saw later.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace ffcc::runtime {

struct DoneEntry {
    int32_t frame;        // issued during this game frame (-1: before the first CPad::Frame)
    uint16_t nth;         // its index among the frame's commands
    uint16_t flags;       // kDoneSync | kDoneKnown | kDoneObserved
    uint32_t length;      // the read's length: the key's check
    uint32_t done_field;  // the drive's completion: VI fields ended before it
    uint32_t done_ticks;  // ... and its 40.5 MHz ticks into the field
    int32_t obs_frame;    // the frame of the first poll that read it done (-2: never observed)
    uint32_t obs_polls;   // busy polls of it in obs_frame before that one
};
constexpr uint16_t kDoneSync = 1, kDoneKnown = 2, kDoneObserved = 4;

struct DoneTable {
    std::vector<DoneEntry> entries;
    std::map<long long, std::pair<uint32_t, uint32_t>> frames;   // frame -> (first entry, count)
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

    // 32-byte header: char magic[8] "FFCDVDR1", u32 version 1, u32 entries, u32 frames, u32 entry bytes (32), u32 0,
    // u32 0; then the entries, little-endian: i32 frame, u16 nth, u16 flags, u32 length, u32 done_field, u32
    // done_ticks, i32 obs_frame, u32 obs_polls, u32 0.
    bool parse(const uint8_t* d, size_t size) {
        auto le32 = [&](size_t o) { return uint32_t(d[o]) | uint32_t(d[o + 1]) << 8 | uint32_t(d[o + 2]) << 16 | uint32_t(d[o + 3]) << 24; };
        auto le16 = [&](size_t o) { return uint16_t(d[o] | d[o + 1] << 8); };
        entries.clear();
        frames.clear();
        if (size < 32 || std::memcmp(d, "FFCDVDR1", 8) != 0 || le32(8) != 1 || le32(20) != 32) {
            error = "not an FFCDVDR1 v1 table";
            return false;
        }
        const uint32_t count = le32(12);
        if (size < 32 + uint64_t(count) * 32) {
            error = "FFCDVDR1: truncated";
            return false;
        }
        entries.resize(count);
        for (uint32_t i = 0; i < count; ++i) {
            const size_t o = 32 + size_t(i) * 32;
            DoneEntry& e = entries[i];
            e.frame = int32_t(le32(o));
            e.nth = le16(o + 4);
            e.flags = le16(o + 6);
            e.length = le32(o + 8);
            e.done_field = le32(o + 12);
            e.done_ticks = le32(o + 16);
            e.obs_frame = int32_t(le32(o + 20));
            e.obs_polls = le32(o + 24);
            auto it = frames.find(e.frame);
            if (it == frames.end()) frames.emplace(e.frame, std::make_pair(i, 1u));
            else ++it->second.second;
        }
        for (const auto& [f, fc] : frames)   // a frame's commands are contiguous and numbered 0..n-1
            for (uint32_t k = 0; k < fc.second; ++k)
                if (entries[fc.first + k].frame != f || entries[fc.first + k].nth != k) {
                    error = "FFCDVDR1: a frame's entries are not contiguous from nth 0";
                    return false;
                }
        return true;
    }

    const DoneEntry* find(long long frame, int nth) const {
        auto it = frames.find(frame);
        if (it == frames.end() || nth < 0 || uint32_t(nth) >= it->second.second) return nullptr;
        return &entries[it->second.first + uint32_t(nth)];
    }
    int count(long long frame) const {
        auto it = frames.find(frame);
        return it == frames.end() ? 0 : int(it->second.second);
    }
    long long last_frame() const { return frames.empty() ? -2 : frames.rbegin()->first; }
};

// The poll rule: a poll in `frame`, `busy_before` busy polls of the command already made in that frame.
inline bool done_poll_delivers(const DoneEntry& e, long long frame, uint32_t busy_before) {
    if (!(e.flags & kDoneObserved)) return false;
    if (frame > e.obs_frame) return true;
    return frame == e.obs_frame && busy_before >= e.obs_polls;
}

// The time rule: the oracle's completion tick delivers in `frame` (a command never observed: always).
inline bool done_time_delivers(const DoneEntry& e, long long frame) {
    return !(e.flags & kDoneObserved) || frame >= e.obs_frame;
}

}  // namespace ffcc::runtime
