// port/debug/play_record.cpp: a playtest build's recording of a played run's inputs (play_record.h).
#include "play_record.h"

#include <dolphin/pad.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../online/room.h"
#include "../runtime/runtime.h"
#include "../sdk/port_sdk.h"
#include "../status.h"
#include "crc32.h"
#include "trace.h"

#ifndef _WIN32
extern char** environ;
#endif

namespace ffcc::playrec {
namespace {

constexpr uint32_t kDigestFields = 60;
constexpr int kPadBytes = 11;

FILE* s_file = nullptr;
bool s_wrote = false;   // lines since the last flush
bool s_have_digest = false;
uint32_t s_digest_field = 0;
uint8_t s_pad[4][kPadBytes];
trace::Crc32 s_crc;   // the players' inputs of every row since the last digest

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

void pack(const PADStatus& s, uint8_t* b) {
    const uint8_t v[kPadBytes] = {uint8_t(s.button),    uint8_t(s.button >> 8), uint8_t(s.stickX), uint8_t(s.stickY),
                                  uint8_t(s.substickX), uint8_t(s.substickY),   s.triggerLeft,     s.triggerRight,
                                  s.analogA,            s.analogB,              uint8_t(s.err)};
    std::memcpy(b, v, sizeof v);
}

void keys_set(int chan, unsigned short keys, long long tick) {
    if (!s_file) return;
    std::fprintf(s_file, "G %lld %d %u\n", tick, chan, unsigned(keys));
    s_wrote = true;
}

void environment() {
#ifdef _WIN32
    char** e = _environ;
#else
    char** e = ::environ;
#endif
    for (; e && *e; ++e) {
        const char* eq = std::strchr(*e, '=');
        if (std::strncmp(*e, "FFCC_", 5) || !eq || !eq[1]) continue;
        if (!std::strncmp(*e, "FFCC_RA_", 8)) continue;   // the achievements' account
        if (std::strpbrk(eq + 1, "/\\\r\n")) std::fprintf(s_file, "path %.*s\n", int(eq - *e), *e);
        else std::fprintf(s_file, "env %s\n", *e);
    }
}

uint32_t digest(const trace::Row& r) {
    static uint8_t b[trace::kRowBytes];   // static: the game's threads have small stacks
    trace::serialize(r, b);
    for (const trace::Column& c : trace::kColumns)
        if (c.kind == trace::Kind::Reported || c.kind == trace::Kind::Producer) std::memset(b + c.offset, 0, c.size);
    s_crc.bytes(b, sizeof b);
    const uint32_t v = s_crc.value;
    s_crc = {};
    return v;
}

}  // namespace

void start(const std::string& card) {
    const char* path = env("FFCC_PLAY_RECORD");
    if (!path || !std::strcmp(path, "0") || env("FFCC_PAD_REPLAY") || env("FFCC_GBA_KEY_REPLAY") || env("FFCC_NET")) return;
    s_file = std::fopen(path, "wb");
    if (!s_file) {
        std::fprintf(stderr, "[record] this run's inputs aren't recorded: the file can't be written\n");
        ffcc::status::set("play_record", "failed");
        return;
    }
    std::fprintf(s_file, "ffcc-pc play recording 1\nbuild %s\n", room_version().c_str());
    environment();
    std::fprintf(s_file, "card %s\nbegin\n", card.c_str());
    std::fflush(s_file);
    PADStatus none{};
    none.err = PAD_ERR_NO_CONTROLLER;
    for (auto& p : s_pad) pack(none, p);
    port_gba_set_keys_observer(&keys_set);
    const char* name = path;
    for (const char* c = path; *c; ++c)
        if (*c == '/' || *c == '\\') name = c + 1;
    std::fprintf(stderr, "[record] a playtest build: this run's inputs go to %s\n", name);
    ffcc::status::set("play_record", "on");
}

bool due() { return s_file && (!s_have_digest || port_vi_fields() - s_digest_field >= kDigestFields); }

void row(long long row, const trace::Row& r) {
    if (!s_file) return;
    for (const uint16_t in : r.input) {   // the row's own byte order
        const uint8_t b[2] = {uint8_t(in >> 8), uint8_t(in)};
        s_crc.bytes(b, sizeof b);
    }
    if (!due()) return;
    s_have_digest = true;
    s_digest_field = port_vi_fields();
    std::fprintf(s_file, "S %lld %u %08x\n", row, unsigned(s_digest_field), unsigned(digest(r)));
    s_wrote = true;
}

void inputs(long long row, const PADStatus* pads, const int* requests) {
    if (!s_file) return;
    for (int p = 0; p < 4; ++p) {
        uint8_t b[kPadBytes];
        pack(pads[p], b);
        if (std::memcmp(b, s_pad[p], sizeof b)) {
            std::memcpy(s_pad[p], b, sizeof b);
            char hex[2 * kPadBytes + 1];
            for (int i = 0; i < kPadBytes; ++i) std::snprintf(hex + 2 * i, 3, "%02x", unsigned(b[i]));
            std::fprintf(s_file, "P %lld %d %s\n", row, p, hex);
            s_wrote = true;
        }
        if (requests[p] >= 0) {
            std::fprintf(s_file, "C %lld %d %d\n", row, p, requests[p]);
            s_wrote = true;
        }
    }
    if (s_wrote) std::fflush(s_file);   // with the row's digest and the GBA keys set since the last row
    s_wrote = false;
}

void finish(const char* reason) {
    if (!s_file) return;
    std::fprintf(s_file, "E %lld %s\n", runtime::current_row(), reason);
    std::fclose(s_file);
    s_file = nullptr;
}

}  // namespace ffcc::playrec
