// The console's view of an address the game computes out of an array's bounds.
// 
//
// Some script syscalls index a game array with a value nothing range-checks, in the script or in
// retail (the pin's asm). On the GameCube the access lands somewhere in MEM1 and reads (or
// writes) whatever lives there; on x64 the same index runs off the port's object, often off the
// image (shop_smith row 1,974: getCaravanEvtWord(0x400, 0x1f) on a fresh class-10 object whose var
// 0 is 0x400 in Dolphin's MEM1 as well; retail 0x800B6D7C: mulli 0xc30, add Game, addi 0x13f0, no
// check).
//
// Fixing the index would change what the console does. Instead the port computes the GameCube
// address the console accesses and, when it lies in a range of the table below, accesses the port
// object that holds the same bytes, in the console's byte order (big-endian). An address outside
// the table is not served: the caller does its original native access, which faults (or reads
// the port's memory) exactly as before; it is counted as unmapped.
//
// Each entry is a console address range, measured as a constant of the boot's fixed allocation
// order (the way runtime.cpp's kVmStackGcBase is), and the port object holding the same bytes.
#ifndef FFCC_PORT_DM_CONSOLE_WILD_H
#define FFCC_PORT_DM_CONSOLE_WILD_H

// CGame Game on the GameCube: the DOL's .bss (`lis/addi Game@ha/@l` = 0x8021DE80 in the retail
// asm; main.elf.MAP). Used to form the console's address, not a table entry: the port's CGame is
// x64-laid-out past m_caravanWorkArr.
constexpr unsigned int kGcGame = 0x8021DE80u;

enum ConsoleWildRegion {
    // CFile::m_readBuffer: 0x100000 bytes at 0x80430E40 (block header 0x80430E00, "file.cpp":43,
    // the boot's CFile::Init). Measured in Dolphin 2609b MEM1 dumps: shop_smith VI field 4,902 and
    // save_load field 11,546 (after its soft reset): the same block both times. It holds raw disc
    // bytes on both sides (DVD reads land there unswapped; consumers copy and swap out of it).
    // Verified: shop_smith's read at 0x8052BC52 (+0xFAE12) is 0x0068 in Dolphin's MEM1 (field
    // 4,902) and in the port's buffer at the same offset in the same frame.
    kWildFileReadBuffer = 0,
    kWildRegionCount
};

struct ConsoleWildRange {
    unsigned int gc_base;
    unsigned int size;
    const char* name;
};

constexpr ConsoleWildRange kConsoleWildTable[kWildRegionCount] = {
    {0x80430E40u, 0x100000u, "file_buffer"},
};

// status: console_wild_served / console_wild_unmapped (counts), console_wild (each distinct
// "what:gc_address:region" once) (port/runtime/runtime.cpp)
extern "C" void port_console_wild(const char* what, unsigned int gc_addr, const char* region, int served);

// The port's bytes for the console's [gc_addr, gc_addr + size), or nullptr when no table entry
// holds them (counted as unmapped; the caller then does its original access). bases[i]: the port
// object for kConsoleWildTable[i] (CFile::m_readBuffer for kWildFileReadBuffer).
static inline unsigned char* console_wild_bytes(const char* what, unsigned int gc_addr, unsigned int size,
                                                unsigned char* const bases[kWildRegionCount]) {
    for (int i = 0; i < kWildRegionCount; ++i) {
        const ConsoleWildRange& r = kConsoleWildTable[i];
        const unsigned int off = gc_addr - r.gc_base;
        if (bases[i] && off < r.size && size <= r.size - off) {
            port_console_wild(what, gc_addr, r.name, 1);
            return bases[i] + off;
        }
    }
    port_console_wild(what, gc_addr, "unmapped", 0);
    return nullptr;
}

// Game.m_caravanWorkArr with the console's addressing. The console's array is 9 x 0xC30;
// the port's CCaravanWork is larger (measured with clang on the game's flags: sizeof 0xC48,
// m_evtFlags at 0x8B8 for the console's 0x8A4, m_evtWordArr at 0x9B8 for 0x9A4), so a console
// offset caravan * 0xC30 + field must not be applied to port memory as is. Of the array, the port
// maps the event region the script syscalls index, [0x8A4, 0xBA4): m_evtFlags[256] then
// m_evtWordArr[256], contiguous on both sides. Its words are the port's native shorts, so a byte
// access there takes the other byte of its halfword (the console's big-endian byte), and a
// halfword access in the flag bytes reads them as the console does (big-endian).
constexpr unsigned int kGcCaravanSize = 0xC30u;
constexpr unsigned int kGcCaravanCount = 9u;
constexpr unsigned int kGcEvtBegin = 0x8A4u;   // m_evtFlags
constexpr unsigned int kGcEvtWords = 0x9A4u;   // m_evtWordArr
constexpr unsigned int kGcEvtEnd = 0xBA4u;

enum CaravanMapKind {
    kCaravanMapNative = 0,   // the port's element at port_rel, native order
    kCaravanMapConsole = 1,  // the console's bytes at port_rel (read / write big-endian)
    kCaravanMapOther = 2,    // inside the console's array, outside the mapped region
    kCaravanMapOutside = 3,  // outside the console's array (console_wild_bytes' business)
};
struct CaravanMap {
    int kind;
    unsigned int port_rel;   // byte offset from the port's m_caravanWorkArr
};

// rel: the console's byte offset from m_caravanWorkArr (caravan * 0xC30 + field, 32-bit wrap);
// size: 1 (a flag byte) or 2 (an event word)
static inline CaravanMap caravan_console_map(unsigned int rel, unsigned int size, unsigned int port_stride,
                                             unsigned int port_evt_off) {
    const unsigned int total = kGcCaravanSize * kGcCaravanCount;
    if (rel >= total || size > total - rel) return {kCaravanMapOutside, 0};
    const unsigned int c = rel / kGcCaravanSize;
    const unsigned int off = rel % kGcCaravanSize;
    if (off < kGcEvtBegin || off + size > kGcEvtEnd) return {kCaravanMapOther, 0};
    unsigned int prel = c * port_stride + port_evt_off + (off - kGcEvtBegin);
    if (off >= kGcEvtWords) {
        if (size == 1) prel ^= 1u;   // the console's byte of a big-endian halfword, in a native short
        return {kCaravanMapNative, prel};
    }
    return {size == 1 ? kCaravanMapNative : kCaravanMapConsole, prel};
}

// A read past a heap block that lands in another block's payload. MEM1
// is committed at 0x80000000 and the port's CMemory replays the console's allocations at the
// console's addresses (game_heap.cpp), so the block the console reads sits at the same address in
// the port; only its contents are in the port's byte order. A table entry names the owner by the
// allocation's source and line (the block header's m_source / m_line, as Dolphin's MEM1 shows them)
// and gives its element layout as a per-byte map, console byte k of an element = the port's byte
// k ^ xor_map[k] (1 for the bytes of a halfword field, 3 for a word's, 0 for single bytes).
struct ConsoleWildOwner {
    const char* source;
    unsigned short line;
    unsigned char elem;        // element size, at most 8
    unsigned char xor_map[8];
    const char* name;
};

constexpr ConsoleWildOwner kConsoleWildOwners[] = {
    // CFlatRuntime::m_permanentVarDefs, `new CVal[m_permanentVarCount]` in Create's 'VAL ' chunk:
    // CVal {s8 m_type, s8 m_flags, s16 m_value}. Measured: new_game's SetBonusCondition at stage
    // index 28 (of 15) reads 0x80639F82 / 0x80639F84 and 0x8063A0EA / 0x8063A0EC there (status
    // console_wild); the console's values, 0x0209 and 0x0401 (caravan 0's m_artifactRelated[3..4]
    // in Dolphin's MEM1 at VI field 19,902), are a CVal's m_value and the next one's type / flags.
    {"cflat_runtime.cpp", 0x96, 4, {0, 0, 1, 1}, "cflat_val"},
};
constexpr int kConsoleWildOwnerCount = sizeof(kConsoleWildOwners) / sizeof(kConsoleWildOwners[0]);

// The console's big-endian halfword at byte `off` of a block's payload (size `payload_size`),
// owned by source:line; false (counted unmapped) when no table entry describes that owner or the
// halfword is not inside the payload. gc_addr is for the report only.
static inline bool console_wild_owner_u16(const char* what, unsigned int gc_addr, const char* source,
                                          unsigned int line, const unsigned char* payload,
                                          unsigned int payload_size, unsigned int off, unsigned short* out) {
    for (int i = 0; i < kConsoleWildOwnerCount; ++i) {
        const ConsoleWildOwner& o = kConsoleWildOwners[i];
        if (o.line != line || __builtin_strcmp(o.source, source) != 0) continue;
        if (off >= payload_size || payload_size - off < 2) break;
        const unsigned int a = off - off % o.elem + (off % o.elem ^ o.xor_map[off % o.elem]);
        const unsigned int b = (off + 1) - (off + 1) % o.elem + ((off + 1) % o.elem ^ o.xor_map[(off + 1) % o.elem]);
        *out = static_cast<unsigned short>(payload[a] << 8 | payload[b]);
        port_console_wild(what, gc_addr, o.name, 1);
        return true;
    }
    port_console_wild(what, gc_addr, "unmapped", 0);
    return false;
}

#endif /* FFCC_PORT_DM_CONSOLE_WILD_H */
