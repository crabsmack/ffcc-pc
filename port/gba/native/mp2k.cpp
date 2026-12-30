// port/gba/native/mp2k.cpp: the BIOS's MP2K routines, natively (mp2k.h has the sources and the
// rules). Struct offsets are the decomp's (gba/lib/asm/m4a_constants.inc, m4a_internal.h; wasm32
// keeps the GBA's layout); field names below are theirs.
#include "mp2k.h"

extern "C" {
#include "gba_bus.h"
}

namespace ffcc::gba::mp2k {
namespace {

constexpr uint32_t kId = 0x68736D53;             // 'Smsh'
constexpr uint32_t kSoundInfoPtr = 0x03007FF0;
constexpr uint32_t kPcm = 0x350, kPcmHalf = 0x630;   // SoundInfo.pcmBuffer, PCM_DMA_BUF_SIZE

bool g_plant_track_cmd = false;

struct M {
    gba_bus* b;
    uint32_t r8(uint32_t a) { uint8_t v; gba_bus_read_n(b, a, &v, 1); return v; }
    int32_t s8(uint32_t a) { return (int8_t)r8(a); }
    uint32_t r16(uint32_t a) { uint16_t v; gba_bus_read_n(b, a, &v, 2); return v; }
    uint32_t r32(uint32_t a) { uint32_t v; gba_bus_read_n(b, a, &v, 4); return v; }
    void w8(uint32_t a, uint32_t v) { uint8_t x = (uint8_t)v; gba_bus_write_n(b, a, &x, 1); }
    void w16(uint32_t a, uint32_t v) { uint16_t x = (uint16_t)v; gba_bus_write_n(b, a, &x, 2); }
    void w32(uint32_t a, uint32_t v) { gba_bus_write_n(b, a, &v, 4); }
};

// ---- MusicPlayerTrack fields ----
constexpr uint32_t kFlags = 0x00, kPatternLevel = 0x02, kRepN = 0x03, kKeyShift = 0x0A, kTune = 0x0C,
                   kBend = 0x0E, kBendRange = 0x0F, kVol = 0x12, kPan = 0x14, kModM = 0x16, kMod = 0x17,
                   kModT = 0x18, kLfoSpeed = 0x19, kLfoSpeedC = 0x1A, kLfoDelay = 0x1B, kPriority = 0x1D,
                   kChan = 0x20, kTone = 0x24, kCmdPtr = 0x40, kPatternStack = 0x44, kKey = 0x05;
// ---- MusicPlayerInfo fields ----
constexpr uint32_t kTempoD = 0x1C, kTempoU = 0x1E, kTempoI = 0x20, kFadeOI = 0x24, kFadeOC = 0x26,
                   kFadeOV = 0x28, kMpTone = 0x30, kMpIdent = 0x34, kStatus = 0x04;
// ---- SoundChannel fields ----
constexpr uint32_t kChStatus = 0x00, kChType = 0x01, kChRight = 0x02, kChLeft = 0x03, kChAttack = 0x04,
                   kChDecay = 0x05, kChSustain = 0x06, kChRelease = 0x07, kChEv = 0x09, kChEr = 0x0A,
                   kChEl = 0x0B, kChIev = 0x0C, kChIel = 0x0D, kChMk = 0x11, kChCount = 0x18, kChFw = 0x1C,
                   kChFreq = 0x20, kChWav = 0x24, kChCp = 0x28, kChTrack = 0x2C, kChPrev = 0x30, kChNext = 0x34;

// the next command byte of the track (cmdPtr post-incremented)
uint32_t arg(M& m, uint32_t track)
{
    uint32_t p = m.r32(track + kCmdPtr);
    m.w32(track + kCmdPtr, p + 1);
    return m.r8(p);
}

void clear_chain(M& m, uint32_t ch)
{
    uint32_t track = m.r32(ch + kChTrack);
    if (!track)
        return;
    uint32_t next = m.r32(ch + kChNext), prev = m.r32(ch + kChPrev);
    if (prev)
        m.w32(prev + kChNext, next);
    else
        m.w32(track + kChan, next);
    if (next)
        m.w32(next + kChPrev, prev);
    m.w32(ch + kChTrack, 0);
}

// FINE (0xB1) and the unused commands: the track's notes stopped, its channel chain dropped
void fine(M& m, uint32_t track)
{
    uint32_t ch = m.r32(track + kChan);
    while (ch) {
        uint32_t st = m.r8(ch + kChStatus);
        if (st & 0xC7)
            m.w8(ch + kChStatus, st | 0x40);
        clear_chain(m, ch);
        ch = m.r32(ch + kChNext);
    }
    m.w32(track + kChan, 0);
    m.w8(track + kFlags, 0);
}

// GOTO's target: four bytes at cmdPtr, little-endian, any alignment
void go(M& m, uint32_t track)
{
    uint32_t p = m.r32(track + kCmdPtr);
    m.w32(track + kCmdPtr, m.r8(p) | m.r8(p + 1) << 8 | m.r8(p + 2) << 16 | m.r8(p + 3) << 24);
}

void clear_modm(M& m, uint32_t track)
{
    m.w8(track + kModM, 0);
    m.w8(track + kLfoSpeedC, 0);
    m.w8(track + kFlags, m.r8(track + kFlags) | (m.r8(track + kModT) ? 0x03 : 0x0C));
}

void set_flags(M& m, uint32_t track, uint32_t f) { m.w8(track + kFlags, m.r8(track + kFlags) | f); }

}  // namespace

Fn jump_entry(int i)
{
    static const Fn k[kJumpList] = {
        Fn::Fine, Fn::Goto, Fn::Patt, Fn::Pend, Fn::Rept, Fn::Fine, Fn::Fine, Fn::Fine,
        Fn::Fine, Fn::Prio, Fn::Tempo, Fn::Keysh, Fn::Voice, Fn::Vol, Fn::Pan, Fn::Bend,
        Fn::Bendr, Fn::Lfos, Fn::Lfodl, Fn::Mod, Fn::Modt, Fn::Fine, Fn::Fine, Fn::Tune,
        Fn::Fine, Fn::Fine, Fn::Fine, Fn::Port, Fn::Fine, Fn::EndTie, Fn::SampleFreqSet, Fn::TrackStop,
        Fn::FadeOutBody, Fn::TrkVolPitSet, Fn::ClearChain, Fn::Clear64,
    };
    return i >= 0 && i < kJumpList ? k[i] : Fn::Fine;
}

void run(Env& e, Fn f, uint32_t mp, uint32_t track)
{
    M m{e.bus};
    switch (f) {
    case Fn::Fine: fine(m, track); return;
    case Fn::Goto: go(m, track); return;
    case Fn::Patt: {
        uint32_t lvl = m.r8(track + kPatternLevel);
        if (lvl >= 3) {
            fine(m, track);
            return;
        }
        m.w32(track + kPatternStack + 4 * lvl, m.r32(track + kCmdPtr) + 4);
        m.w8(track + kPatternLevel, lvl + 1);
        go(m, track);
        return;
    }
    case Fn::Pend: {
        uint32_t lvl = m.r8(track + kPatternLevel);
        if (!lvl)
            return;
        lvl--;
        m.w8(track + kPatternLevel, lvl);
        m.w32(track + kCmdPtr, m.r32(track + kPatternStack + 4 * lvl));
        return;
    }
    case Fn::Rept: {
        uint32_t p = m.r32(track + kCmdPtr);
        uint32_t n = m.r8(p);
        m.w32(track + kCmdPtr, p + 1);
        if (n == 0) {   // repeat forever
            go(m, track);
            return;
        }
        uint32_t rep = (m.r8(track + kRepN) + 1) & 0xFF;
        m.w8(track + kRepN, rep);
        if (rep < n) {
            go(m, track);
            return;
        }
        m.w8(track + kRepN, 0);
        m.w32(track + kCmdPtr, p + 5);
        return;
    }
    case Fn::Prio: m.w8(track + kPriority, arg(m, track)); return;
    case Fn::Tempo: {
        uint32_t d = (arg(m, track) * 2) & 0xFFFF;
        m.w16(mp + kTempoD, d);
        m.w16(mp + kTempoI, (d * m.r16(mp + kTempoU)) >> 8);
        return;
    }
    case Fn::Keysh: m.w8(track + kKeyShift, arg(m, track)); set_flags(m, track, 0x0C); return;
    case Fn::Voice: {
        uint32_t t = m.r32(mp + kMpTone) + arg(m, track) * 12;
        for (uint32_t k = 0; k < 12; k += 4)
            m.w32(track + kTone + k, m.r32(t + k));
        return;
    }
    case Fn::Vol: m.w8(track + kVol, arg(m, track) + (g_plant_track_cmd ? 1 : 0)); set_flags(m, track, 0x03); return;
    case Fn::Pan: m.w8(track + kPan, arg(m, track) - 0x40); set_flags(m, track, 0x03); return;
    case Fn::Bend: m.w8(track + kBend, arg(m, track) - 0x40); set_flags(m, track, 0x0C); return;
    case Fn::Bendr: m.w8(track + kBendRange, arg(m, track)); set_flags(m, track, 0x0C); return;
    case Fn::Lfos: {
        uint32_t v = arg(m, track);
        m.w8(track + kLfoSpeed, v);
        if (!v)
            clear_modm(m, track);
        return;
    }
    case Fn::Lfodl: m.w8(track + kLfoDelay, arg(m, track)); return;
    case Fn::Mod: {
        uint32_t v = arg(m, track);
        m.w8(track + kMod, v);
        if (!v)
            clear_modm(m, track);
        return;
    }
    case Fn::Modt: {
        uint32_t v = arg(m, track);
        if (v != m.r8(track + kModT)) {
            m.w8(track + kModT, v);
            set_flags(m, track, 0x0F);
        }
        return;
    }
    case Fn::Tune: m.w8(track + kTune, arg(m, track) - 0x40); set_flags(m, track, 0x0C); return;
    case Fn::Port: {
        uint32_t reg = 0x04000060 + arg(m, track);
        m.w8(reg, arg(m, track));
        return;
    }
    case Fn::EndTie: {
        uint32_t p = m.r32(track + kCmdPtr), key = m.r8(p);
        if (key < 0x80) {
            m.w8(track + kKey, key);
            m.w32(track + kCmdPtr, p + 1);
        } else {
            key = m.r8(track + kKey);
        }
        for (uint32_t ch = m.r32(track + kChan); ch; ch = m.r32(ch + kChNext)) {
            uint32_t st = m.r8(ch + kChStatus);
            if ((st & 0x83) && !(st & 0x40) && m.r8(ch + kChMk) == key) {
                m.w8(ch + kChStatus, st | 0x40);
                break;
            }
        }
        return;
    }
    case Fn::ClearChain: clear_chain(m, mp); return;
    case Fn::Clear64:
        for (uint32_t k = 0; k < 64; k += 4)
            m.w32((mp & ~3u) + k, 0);
        return;
    default:   // SampleFreqSet, TrackStop, FadeOutBody, TrkVolPitSet: the client's (MPlayExtender)
        return;
    }
}

uint32_t midi_key_to_freq(Env& e, uint32_t wav, uint32_t key, uint32_t fine)
{
    // GBATEK: WaveData.freq * 2^((180 - key - fine/256) / 12). The BIOS's table, read off its outputs
    // (key 168-178 at fine 0 with freq 0xFFFFFFFF): round(2^31 * 2^(n/12)), one octave, shifted
    // down per octave; fine interpolates linearly to the next key (8.24 fixed point); keys past 178
    // are 178 at fine 255.
    static const uint32_t kOct[13] = {2147483648u, 2275179671u, 2410468894u, 2553802834u, 2705659852u,
                                      2866546760u, 3037000500u, 3217589947u, 3408917802u, 3611622603u,
                                      3826380858u, 4053909305u, 0};
    M m{e.bus};
    fine &= 0xFF;
    if (key > 178) {
        key = 178;
        fine = 255;
    }
    auto val = [](uint32_t k) { return kOct[k % 12] >> (14 - k / 12); };
    uint32_t v1 = val(key), v2 = val(key + 1);
    uint32_t v = v1 + (uint32_t)(((uint64_t)(v2 - v1) * ((uint64_t)fine << 24)) >> 32);
    return (uint32_t)(((uint64_t)m.r32(wav + 4) * v) >> 32);
}

void music_player_continue(Env& e, uint32_t mp)
{
    M m{e.bus};
    if (m.r32(mp + kMpIdent) != kId)
        return;
    m.w32(mp + kMpIdent, kId + 1);
    m.w32(mp + kStatus, m.r32(mp + kStatus) & 0x7FFFFFFFu);
    m.w32(mp + kMpIdent, kId);
}

void music_player_fade_out(Env& e, uint32_t mp, uint32_t speed)
{
    M m{e.bus};
    if (m.r32(mp + kMpIdent) != kId)
        return;
    m.w32(mp + kMpIdent, kId + 1);
    m.w16(mp + kFadeOC, speed);
    m.w16(mp + kFadeOI, speed);
    m.w16(mp + kFadeOV, 64 << 2);
    m.w32(mp + kMpIdent, kId);
}

namespace {

// one byte of the PCM buffer += (vol * sample) >> 8, wrapping (the BIOS adds bytes without carry)
inline void mix(M& m, uint32_t a, int32_t prod) { m.w8(a, m.r8(a) + (uint32_t)(prod >> 8)); }

// the envelope step of one channel; false: the channel is off (status 0 written)
bool envelope(M& m, uint32_t ch, uint32_t wav, uint32_t& st, uint32_t& ev)
{
    auto off = [&] { m.w8(ch + kChStatus, 0); return false; };
    auto echo = [&] {   // the pseudo echo: the release ended, the echo volume holds
        ev = m.r8(ch + kChIev);
        if (!ev)
            return off();
        st |= 0x04;
        m.w8(ch + kChStatus, st);
        return true;
    };
    if (st & 0x80) {   // START
        if (st & 0x40)
            return off();
        st = 0x03;   // attack
        m.w8(ch + kChStatus, st);
        m.w32(ch + kChCp, wav + 0x10);
        m.w32(ch + kChCount, m.r32(wav + 0x0C));
        ev = 0;
        m.w8(ch + kChEv, 0);
        m.w32(ch + kChFw, 0);
        if (m.r8(wav + 0x03) & 0xC0) {
            st |= 0x10;   // loop
            m.w8(ch + kChStatus, st);
        }
    } else {
        ev = m.r8(ch + kChEv);
        if (st & 0x04) {   // pseudo echo: counts down
            uint32_t n = m.r8(ch + kChIel);
            m.w8(ch + kChIel, n - 1);
            if (n > 1)
                return true;
            return off();
        }
        if (st & 0x40) {   // released
            ev = (ev * m.r8(ch + kChRelease)) >> 8;
            if (ev > m.r8(ch + kChIev))
                return true;
            return echo();
        }
        uint32_t phase = st & 3;
        if (phase == 2) {   // decay
            ev = (ev * m.r8(ch + kChDecay)) >> 8;
            uint32_t su = m.r8(ch + kChSustain);
            if (ev > su)
                return true;
            ev = su;
            if (!ev)
                return echo();
            st -= 1;
            m.w8(ch + kChStatus, st);
            return true;
        }
        if (phase != 3)
            return true;   // sustain
    }
    ev += m.r8(ch + kChAttack);   // attack
    if (ev >= 0xFF) {
        ev = 0xFF;
        st -= 1;
        m.w8(ch + kChStatus, st);
    }
    return true;
}

}  // namespace

void sound_main(Env& e)
{
    M m{e.bus};
    uint32_t si = m.r32(kSoundInfoPtr);
    if (m.r32(si) != kId)
        return;
    m.w32(si, kId + 1);
    auto vcount = [&] {
        uint32_t v = m.r8(0x04000006);
        return v < 160 ? v + 228 : v;
    };
    uint32_t limit = m.r8(si + 0x0C);
    if (limit)
        limit += vcount();
    if (uint32_t head = m.r32(si + 0x20))
        e.call(e.ctx, head, 1, m.r32(si + 0x24), 0, 0);
    e.call(e.ctx, m.r32(si + 0x28), 0, 0, 0, 0);
    si = m.r32(kSoundInfoPtr);
    const uint32_t samples = m.r32(si + 0x10);
    const uint32_t cnt = m.r8(si + 0x04);
    uint32_t buf = si + kPcm;
    if (cnt > 1)
        buf += (m.r8(si + 0x0B) - (cnt - 1)) * samples;
    if (uint32_t reverb = m.r8(si + 0x05)) {
        uint32_t other = cnt == 2 ? si + kPcm : buf + samples;
        for (uint32_t i = 0; i < samples; i++) {
            int32_t a = m.s8(buf + i + kPcmHalf) + m.s8(buf + i) + m.s8(other + i + kPcmHalf) + m.s8(other + i);
            int32_t v = (a * (int32_t)reverb) >> 9;
            if (v & 0x80)
                v += 1;
            m.w8(buf + i + kPcmHalf, (uint32_t)v);
            m.w8(buf + i, (uint32_t)v);
        }
    } else {
        for (uint32_t i = 0; i < (samples & ~3u); i += 4) {
            m.w32(buf + i, 0);
            m.w32(buf + i + kPcmHalf, 0);
        }
    }
    const uint32_t pcm_freq = m.r32(si + 0x14);
    const uint32_t div = m.r32(si + 0x18);
    const uint32_t master = m.r8(si + 0x07);
    int32_t left = (int32_t)m.r8(si + 0x06);
    for (uint32_t ch = si + 0x50;; ch += 0x40) {
        if (limit && vcount() >= limit)
            break;
        uint32_t wav = m.r32(ch + kChWav);
        uint32_t st = m.r8(ch + kChStatus);
        uint32_t ev = 0;
        if ((st & 0xC7) && envelope(m, ch, wav, st, ev)) {
            m.w8(ch + kChEv, ev);
            uint32_t e2 = (ev * (master + 1)) >> 4;
            uint32_t er = (m.r8(ch + kChRight) * e2) >> 8, el = (m.r8(ch + kChLeft) * e2) >> 8;
            m.w8(ch + kChEr, er);
            m.w8(ch + kChEl, el);
            er &= 0xFF;
            el &= 0xFF;
            const bool loop = st & 0x10;
            uint32_t loop_start = 0;
            int32_t loop_len = 0;
            if (loop) {
                uint32_t ls = m.r32(wav + 0x08);
                loop_start = wav + 0x10 + ls;
                loop_len = (int32_t)(m.r32(wav + 0x0C) - ls);
            }
            int32_t ct = (int32_t)m.r32(ch + kChCount);
            uint32_t cp = m.r32(ch + kChCp);
            bool stopped = false;
            if (m.r8(ch + kChType) & 0x08) {   // fixed frequency: one sample per output sample
                for (uint32_t i = 0; i < samples; i++) {
                    int32_t v = m.s8(cp);
                    mix(m, buf + i, (int32_t)er * v);
                    mix(m, buf + i + kPcmHalf, (int32_t)el * v);
                    cp++;
                    if (--ct <= 0) {
                        if (!loop) {
                            stopped = true;
                            break;
                        }
                        ct = loop_len;
                        cp = loop_start;
                    }
                }
            } else {
                // interpolated. Measured on the BIOS (probes over ramps; the fuzz): fw is a phase
                // accumulator in Hz, not a binary fraction. Before each output sample the position
                // moves on while fw >= pcmFreq (fw -= pcmFreq each step), then the sample is
                // cur + ((fw * divFreq) * (next - cur) >> 23), then fw += freq.
                uint32_t fw = m.r32(ch + kChFw);
                const uint32_t freq = m.r32(ch + kChFreq);
                for (uint32_t i = 0; i < samples && !stopped; i++) {
                    while (fw >= pcm_freq) {
                        fw -= pcm_freq;
                        cp++;
                        if (--ct == 0) {
                            if (!loop) {
                                stopped = true;
                                break;
                            }
                            cp = loop_start;
                            ct = loop_len;
                        }
                    }
                    if (stopped)
                        break;
                    int32_t cur = m.s8(cp), diff = m.s8(cp + 1) - cur;
                    int32_t v = cur + ((int32_t)(fw * div * (uint32_t)diff) >> 23);
                    mix(m, buf + i, (int32_t)er * v);
                    mix(m, buf + i + kPcmHalf, (int32_t)el * v);
                    fw += freq;
                }
                if (!stopped)
                    m.w32(ch + kChFw, fw);
            }
            if (stopped) {
                m.w8(ch + kChStatus, 0);
            } else {
                m.w32(ch + kChCount, (uint32_t)ct);
                m.w32(ch + kChCp, cp);
            }
        }
        if (--left <= 0)
            break;
    }
    m.w32(si, kId);
}

void plant_track_cmd(bool on) { g_plant_track_cmd = on; }

}  // namespace ffcc::gba::mp2k
