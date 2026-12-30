// See digest_gc.h. Written from the definitions in tools/dolphin/trace_schema.py (this
// repo); checked against Dolphin's rows by
// tools/port/debug_tests.py (group "digest", when a Dolphin MEM1 dump is available).
#include "digest_gc.h"

#include <cstring>

#include "crc32.h"

namespace ffcc::trace {
namespace {

// USA (GCCE01) effective addresses
constexpr uint32_t kSysFrame = 0x80244558, kSysStepMode = 0x80244554;
constexpr uint32_t kGameFrame = 0x8021DE9C, kTimerA = 0x8021DE94, kScriptTime = 0x8021DE98;
constexpr uint32_t kRand = 0x8032DBF0;
constexpr uint32_t kScene = 0x8022A670, kMap = 0x8022A668, kVariant = 0x8022A66C, kScriptName = 0x8022A674;
constexpr uint32_t kSingle = 0x8021DE88, kPaused = 0x8021F25C;
constexpr uint32_t kFileQueue = 0x8021DD0C;
constexpr uint32_t kPad = 0x80243104, kPadStride = 0x54;
constexpr uint32_t kPartyObj = 0x8022A430, kPartyWork = 0x8022A440;
constexpr uint32_t kEventFlags = 0x8021EF54, kEventWork = 0x8021F054;
constexpr uint32_t kCaravans = 0x8021F270, kCaravanSize = 0xC30, kCaravanCount = 9;
constexpr uint32_t kMons = 0x80226020, kMonSize = 0x110, kMonCount = 64;
constexpr uint32_t kCFlat = 0x80298F20;
constexpr uint32_t kVarCount = kCFlat + 0x4, kVarValues = kCFlat + 0xC, kSentinel = kCFlat + 0x8CC;
constexpr uint32_t kVmEventFlags = kCFlat + 0x12A0, kBoss = kCFlat + 0x12E8, kSpawn = kCFlat + 0x12F0;
constexpr uint32_t kXfbBytes = 640 * 448 * 2;
constexpr uint32_t kVarCap = 4096, kObjCap = 1024;

// A range of declared big-endian fields, as stored; zeros of the same length if unreadable.
bool range(Crc32& c, const GcImage& m, uint32_t addr, uint32_t len) {
    if (const uint8_t* p = m.ptr(addr, len)) {
        c.bytes(p, len);
        return true;
    }
    c.zeros(len);
    return false;
}

uint32_t vm_crc(const GcImage& m, uint32_t* bad) {
    Crc32 c;
    const uint32_t count = m.u32(kVarCount), values = m.u32(kVarValues);
    c.be32(count);
    if (count > kVarCap || (count != 0 && !m.valid(values, count * 4))) *bad |= 1u << 8;
    else if (count) range(c, m, values, count * 4);
    range(c, m, kBoss, 8);
    range(c, m, kSpawn, 9 * 8);
    uint32_t n = 0;
    for (uint32_t obj = m.u32(kSentinel + 0x24); obj != kSentinel; obj = m.u32(obj + 0x24)) {
        if (n >= kObjCap || !m.valid(obj, 0x2C)) {
            *bad |= 1u << 9;
            break;
        }
        c.be32(m.u32(obj + 0x0)).be16(m.u16(obj + 0x14)).be32(m.u32(obj + 0x1C)).be32(m.u32(obj + 0x28));
        ++n;
    }
    c.be32(n);
    return c.value;
}

}  // namespace

uint32_t row_from_gc_image(const GcImage& m, uint32_t xfb_addr, Row* r) {
    std::memset(r, 0, sizeof(*r));
    uint32_t bad = 0;
    r->frame = m.u32(kSysFrame);
    r->game_frame = int32_t(m.u32(kGameFrame));
    r->rng = m.u32(kRand);
    r->scene = int32_t(m.u32(kScene));
    r->map = m.u32(kMap);
    r->variant = m.u32(kVariant);
    r->single = m.u8(kSingle);
    r->paused = m.u8(kPaused);
    r->io_busy = m.u32(kFileQueue) != kFileQueue;
    r->step_mode = uint8_t(m.u32(kSysStepMode));
    char name[257] = {};
    for (uint32_t i = 0; i < 256; ++i) name[i] = char(m.u8(kScriptName + i));
    r->script_hash = fnv1a32(name);
    r->timerA = int32_t(m.u32(kTimerA));
    r->script_time = int32_t(m.u32(kScriptTime));
    r->vm_event_flags = m.u32(kVmEventFlags);
    for (uint32_t i = 0; i < 4; ++i) r->input[i] = m.u16(kPad + i * kPadStride);
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t obj = m.u32(kPartyObj + 4 * i), work = m.u32(kPartyWork + 4 * i);
        const bool obj_ok = obj && m.valid(obj, 0x17C), work_ok = work && m.valid(work, kCaravanSize);
        if (obj && !obj_ok) bad |= 1u << i;
        if (work && !work_ok) bad |= 1u << (4 + i);
        Party& p = r->party[i];
        if (work_ok) {
            p.hp = m.u16(work + 0x1C);
            p.maxhp = m.u16(work + 0x1A);
            Crc32 s;
            range(s, m, work + 0x3E, 39 * 2);
            range(s, m, work + 0x8C, 16 * 2);
            p.status_crc = s.value;
            r->gil[i] = int32_t(m.u32(work + 0x200));
        }
        if (obj_ok) {
            p.x = from_bits(m.u32(obj + 0x15C));
            p.y = from_bits(m.u32(obj + 0x160));
            p.z = from_bits(m.u32(obj + 0x164));
            p.rot_y = from_bits(m.u32(obj + 0x178));
        }
    }
    Crc32 flags;
    range(flags, m, kEventFlags, 256);
    range(flags, m, kEventWork, 256 * 2);
    for (uint32_t c = 0; c < kCaravanCount; ++c) {
        const uint32_t cw = kCaravans + c * kCaravanSize;
        range(flags, m, cw + 0x8A4, 256);
        range(flags, m, cw + 0x9A4, 256 * 2);
    }
    r->flags_crc = flags.value;
    Crc32 inv, car;
    for (uint32_t c = 0; c < kCaravanCount; ++c) {
        const uint32_t cw = kCaravans + c * kCaravanSize;
        range(inv, m, cw + 0xAC, 0x1FE - 0xAC);
        range(inv, m, cw + 0x200, 0x214 - 0x200);
        range(car, m, cw + 0x04, 0x0C - 0x04);
        range(car, m, cw + 0x10, 0x24 - 0x10);
        range(car, m, cw + 0x28, 0xBAC - 0x28);
        range(car, m, cw + 0xBC4, kCaravanSize - 0xBC4);
    }
    r->inventory_crc = inv.value;
    r->caravan_crc = car.value;
    Crc32 mon;
    for (uint32_t i = 0; i < kMonCount; ++i) {
        const uint32_t mw = kMons + i * kMonSize;
        range(mon, m, mw + 0x04, 0x0C - 0x04);
        range(mon, m, mw + 0x10, 0x24 - 0x10);
        range(mon, m, mw + 0x28, kMonSize - 0x28);
    }
    r->mon_crc = mon.value;
    r->vm_crc = vm_crc(m, &bad);
    if (xfb_addr) {
        Crc32 f;
        if (!range(f, m, 0x80000000u | xfb_addr, kXfbBytes)) bad |= 1u << 10;
        r->frame_crc = f.value;
    }
    r->bad_reads = bad;
    return bad;
}

}  // namespace ffcc::trace
