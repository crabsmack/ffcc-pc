// port/runtime/game_heap.cpp: the heap check (a discovery aid; FFCC_HEAP_CHECK, off by
// default). Compiled with the game's flags (tools/port/build.py GAME_FLAG_PORT), ffcc.exe only.
//
//   FFCC_HEAP_CHECK=row     walk every MEM1 stage's block chain at each trace row
//   FFCC_HEAP_CHECK=alloc   also at every CStage::alloc / free (memory.cpp patch: port_heap_check)
//
// A stage's chain (memory.cpp initBlock/alloc/free): head (flags 5) at m_heapTop, blocks of
// header 0x40 + payload m_size, tail (flags 6) at m_heapBottom - 0x40. Each block must sit in the
// stage on a 0x40 boundary, carry both magics, link back to its predecessor, and its m_size must
// be the distance to its m_next less the header. The first damage in a stage is reported once to
// stderr with "[heap]": the row, the call site, the damaged block (GameCube address), the check
// that failed, its raw header words, and the block before it (the payload that most likely ran
// over it: its source file and line as the game passed them to `new (stage, file, line)`).
#include "ffcc/memory.h"

#include "rows.h"
#include "../status.h"

namespace {

using CBlock = CMemory::CStage::CBlock;
constexpr unsigned short kStart = 0x4B41;  // memory.cpp kMemoryBlockStartMagic
constexpr unsigned short kEnd = 0x4D49;    // kMemoryBlockEndMagic

void put_hex(char*& p, uint32_t v) {
    *p++ = '0';
    *p++ = 'x';
    for (int s = 28; s >= 0; s -= 4) *p++ = "0123456789abcdef"[(v >> s) & 15];
}
void put_dec(char*& p, long long v) {
    char t[24];
    int k = 0;
    const bool neg = v < 0;
    unsigned long long u = neg ? 0ULL - (unsigned long long)v : (unsigned long long)v;
    do { t[k++] = char('0' + u % 10); u /= 10; } while (u);
    if (neg) *p++ = '-';
    while (k) *p++ = t[--k];
}
void put_str(char*& p, const char* s, int max = 256) {
    for (int i = 0; i < max && s && s[i]; ++i) *p++ = s[i];
}

uint32_t addr(const void* p) { return uint32_t(reinterpret_cast<uintptr_t>(p)); }

void describe(char*& p, const char* label, const CBlock* b) {
    put_str(p, label);
    put_hex(p, addr(b));
    put_str(p, " flags ");
    put_dec(p, b->m_flags);
    put_str(p, " size ");
    put_dec(p, b->m_size);
    put_str(p, " prev ");
    put_hex(p, uint32_t(b->m_prev));
    put_str(p, " next ");
    put_hex(p, uint32_t(b->m_next));
    put_str(p, " src ");
    put_str(p, b->m_source, 0x24);
    put_str(p, ":");
    put_dec(p, b->m_line);
}

constexpr int kMaxStages = 3 * 32;
const CMemory::CStage* g_reported[kMaxStages];
int g_reported_n = 0;
long long g_checks = 0;
const char* g_last_file = "";
int g_last_line = 0;
const char* g_last_what = "";

bool reported(const CMemory::CStage* s) {
    for (int i = 0; i < g_reported_n; ++i)
        if (g_reported[i] == s) return true;
    return false;
}

// Returns false (and reports) at the first damage in the stage.
bool check_stage(const CMemory::CStage* s, const char* where, const char* file, int line) {
    const uint32_t top = s->m_heapTop, bottom = s->m_heapBottom;
    const CBlock* prev = s->m_heapHead;
    const char* why = nullptr;
    const CBlock* bad = nullptr;
    if (addr(prev) != top) {
        why = "head not at heapTop";
        bad = prev;
    }
    long long n = 0;
    while (!why) {
        const uint32_t a = uint32_t(prev->m_next);
        if (a < top || a > bottom - 0x40 || ((a - top) & 0x3F) != 0) {
            why = "m_next out of the stage or off a 0x40 boundary";
            bad = prev;
            break;
        }
        const CBlock* b = reinterpret_cast<const CBlock*>(uintptr_t(a));
        if (uint32_t(b->m_prev) != addr(prev)) {
            why = "m_prev does not link back";
            bad = b;
            break;
        }
        if (b->m_flags & 2) {
            if (b != s->m_heapTail) {
                why = "tail flag on a block that is not m_heapTail";
                bad = b;
            }
            break;
        }
        if (b->m_magicStart != kStart || b->m_magicEnd != kEnd) {
            why = "magic";
            bad = b;
            break;
        }
        if (b->m_flags & 1) {
            why = "head flag inside the chain";
            bad = b;
            break;
        }
        const uint32_t nx = uint32_t(b->m_next);
        if (nx <= a || uint32_t(b->m_size) != nx - a - 0x40) {
            why = "m_size is not the distance to m_next";
            bad = b;
            break;
        }
        prev = b;
        if (++n > 4000000) {
            why = "chain does not end";
            bad = b;
            break;
        }
    }
    if (!why) return true;
    if (reported(s)) return false;
    if (g_reported_n < kMaxStages) g_reported[g_reported_n++] = s;
    static char text[2048];
    char* p = text;
    put_str(p, "DAMAGE row ");
    put_dec(p, ffcc::runtime::heap_check_row());
    put_str(p, " at ");
    put_str(p, where);
    put_str(p, " ");
    put_str(p, file ? file : "");
    put_str(p, ":");
    put_dec(p, line);
    put_str(p, " (previous check: ");
    put_str(p, g_last_what);
    put_str(p, " ");
    put_str(p, g_last_file ? g_last_file : "");
    put_str(p, ":");
    put_dec(p, g_last_line);
    put_str(p, ", check #");
    put_dec(p, g_checks);
    put_str(p, ") stage '");
    put_str(p, s->m_allocationSourceStr, 0xF8);
    put_str(p, "' [");
    put_hex(p, top);
    put_str(p, ", ");
    put_hex(p, bottom);
    put_str(p, ") block #");
    put_dec(p, n);
    put_str(p, ": ");
    put_str(p, why);
    *p = 0;
    ffcc::runtime::heap_log_line(text);
    p = text;
    describe(p, "  damaged ", bad);
    *p = 0;
    ffcc::runtime::heap_log_line(text);
    p = text;
    put_str(p, "  words");
    const uint32_t* w = reinterpret_cast<const uint32_t*>(bad);
    for (int i = 0; i < 16; ++i) {
        *p++ = ' ';
        put_hex(p, w[i]);
    }
    *p = 0;
    ffcc::runtime::heap_log_line(text);
    if (bad != prev) {
        p = text;
        describe(p, "  before  ", prev);
        *p = 0;
        ffcc::runtime::heap_log_line(text);
    }
    return false;
}

}  // namespace

// FFCC_HEAP_WALK (a discovery aid): every stage of modes 0 and 1 at a row, one "[heapwalk]" line per
// stage (S row mode name top bottom) and per block (B offset-from-top size used src:line), the format
// tools/port/heap_layout.py reads beside an oracle MEM1 dump's walk.
static void heap_walk(long long row) {
    char text[256];
    for (int m = 0; m < 2; ++m) {
        CMemory::CMode& mode = Memory.Mode(m);
        const CMemory::CStage* head = &mode.m_activeList;
        if (!head->m_next) continue;
        int k = 0;
        for (const CMemory::CStage* s = head->m_next; s && s != head && k < 64; s = s->m_next, ++k) {
            if (s->m_allocationMode == 2 || !s->m_heapHead) continue;
            const uint32_t top = s->m_heapTop, bottom = s->m_heapBottom;
            char* p = text;
            put_str(p, "S ");
            put_dec(p, row);
            put_str(p, " ");
            put_dec(p, m);
            put_str(p, " ");
            put_hex(p, top);
            put_str(p, " ");
            put_hex(p, bottom);
            put_str(p, " ");
            put_str(p, s->m_allocationSourceStr, 0x60);
            *p = 0;
            ffcc::runtime::heap_walk_line(text);
            const CBlock* b = s->m_heapHead;
            for (long long n = 0; n < 4000000; ++n) {
                const uint32_t a = uint32_t(b->m_next);
                if (a < top || a > bottom - 0x40) break;
                b = reinterpret_cast<const CBlock*>(uintptr_t(a));
                if (b->m_flags & 2) break;   // the tail
                p = text;
                put_str(p, "B ");
                put_hex(p, a + 0x40 - top);
                put_str(p, " ");
                put_hex(p, uint32_t(b->m_size));
                put_str(p, (b->m_flags & 4) ? " 1 " : " 0 ");
                put_str(p, b->m_source, 0x24);
                put_str(p, ":");
                put_dec(p, b->m_line);
                *p = 0;
                ffcc::runtime::heap_walk_line(text);
            }
        }
    }
}

// The check over every stage of modes 0 and 1 (mode 2, ARAM, keeps block arrays: not walked).
// `where` names the caller ("row", "alloc", "free"), file/line its site when known.
extern "C" void port_heap_check(const char* where, const char* file, int line) {
    if (where[0] == 'r' && ffcc::runtime::heap_walk_wanted(ffcc::runtime::heap_check_row())) {
        heap_walk(ffcc::runtime::heap_check_row());
    }
    const int level = ffcc::runtime::heap_check_level();
    if (level == 0) return;
    if (level == 1 && where[0] != 'r') return;
    ++g_checks;
    for (int m = 0; m < 2; ++m) {
        CMemory::CMode& mode = Memory.Mode(m);
        const CMemory::CStage* head = &mode.m_activeList;
        if (!head->m_next) continue;
        int k = 0;
        for (const CMemory::CStage* s = head->m_next; s && s != head && k < 64; s = s->m_next, ++k) {
            if (s->m_allocationMode == 2 || !s->m_heapHead) continue;
            check_stage(s, where, file, line);
        }
    }
    g_last_what = where;
    g_last_file = file;
    g_last_line = line;
}

// The console's heap layout, modelled beside the port's (memory.cpp patch hooks).
// The console's allocator fills a stage with 0xCD once, when the stage is created
// (initBlock), and never on alloc or free: a field the game never writes reads 0xCD where no block
// was before, or what an earlier block left there. The port runs the same allocator, but x64 objects
// are larger (CChara::CModel 0x180 against 0x140, CCharaPcs::CHandle 0x2C0 against 0x1C0: 41 of 157
// allocation sites at tas_y3_kinoko's row 4,825, tools/port/heap_layout.py), so a stage's blocks stop
// lining up with the console's at its first such alloc, and a fresh port block lands on what other port
// objects left where the console's block was never used. Measured (tas_y3_kinoko): a watching
// monster's CModel::m_drawMtx is never written before CGMonObj::checkCol reads it through
// CalcNodeWorldMatrix (a game bug: a monster no camera has drawn); the console's block held the fill,
// the port's a dead block header and vtable, so the vision cone saw the player only on the console.
//
// The model replays every stage's allocs and frees with the console's block sizes (kSites: the
// GameCube size per allocation site, measured against the oracle's MEM1 walks) and keeps each stage's
// high-water mark: the console bytes no block has covered since the stage was created. A fresh port
// block whose console twin lies above it gets the 0xCD fill there too, so it reads what the console's
// reads. Where the console reuses memory, its bytes are what earlier objects left in the GameCube
// layout, which no port object holds: those keep the port's own bytes (the residual). Only the
// stages in kStages are modelled (the ones `heap_model.py verify` found block-for-block equal to the
// oracle's at every walk), and one whose allocs include a request kSites does not cover stops being
// modelled until it is created again (status heap_model_unknown_sites): a guess never fills. Measured:
// with the model tas_y3_kinoko is equal on all 11,400 rows (1,735 blocks filled); filling every fresh
// block with 0xCD instead parts it at row 4,826, where the console's block held a dead object's zeros.
//
//   FFCC_HEAP_MODEL=0     no model, no fill (the port's allocator as is: the control)
//   FFCC_HEAP_FILL=XX     every fresh payload filled with XX instead (the fill twin's detector,
//                         tools/port/fill_twin.py: a scenario that moves with XX reads bytes nobody wrote)
//   FFCC_HEAP_LOG=1       every stage event, alloc and free as a "[heaplog]" line (heap_model.py's input)
namespace {

struct SiteRule {
    const char* stage;  // nullptr: any stage
    const char* file;
    int line;
    char kind;          // 'E' request e64 -> size; 'S' the request; 'H' half of it; 'A' c32 + n * e32
    unsigned size;
    unsigned e64, c64, e32, c32;
};
// The console's size per allocation site (tools/port/heap_model.py rules: the oracle's walks beside
// the port's log). An alloc no entry covers ends the model of the stage it allocates in.
#include "heap_sites.inc"

// The model's state is plain data keyed by MEM1 addresses (no host pointer): a statics section of the
// rollback snapshot like the rest of port/runtime (port_runtime), restored with the MEM1 it describes, and
// the same in the Windows and Linux builds. Measured: a rollback across a stage's
// allocations replays equal (dungeon, 237 rollbacks of 8 fields over rows 1,000-1,300, 1,896 replayed fields
// compared, 0 differ); with these statics left out of the snapshot (FFCC_RB_SKIP_STATICS=sym:?g_ms@) the
// replay differs at row 1,079 (port_runtime). The snapshot compares the statics with a shadow at every
// save (state.cpp find_dirty: ~51 us a MiB on this machine), so the table is kept small: only a modeled
// stage takes a slot (kStages: 18 names, each live once at a time, at most 18 at once in dungeon), and a
// block is 12 bytes (used = its port address, never 0 in MEM1): 24 stages of 2,048 blocks (the most seen:
// 797, CCharaPcs LoadModel), 576 KiB, was 1 MiB. A modeled stage with no free slot is not modeled (status
// heap_model_no_slot): a guess never fills.
constexpr int kMaxStagesM = 24;
constexpr int kMaxBlocks = 2048;
struct MBlock {
    uint32_t off;       // the header's offset from the stage's top
    uint32_t size;      // the payload's size
    uint32_t port;      // the port block's payload address (a used block; 0: free)
};
static_assert(sizeof(MBlock) == 12, "the snapshot compares this table every save: keep it packed");
struct MStage {
    uint32_t top;       // the stage's m_heapTop (0: a free slot)
    uint32_t span;
    uint32_t hwm;       // console bytes at and above this offset were never covered since initBlock
    int modeled;
    int n;
    MBlock b[kMaxBlocks];
};
MStage g_ms[kMaxStagesM];
long long g_model_fills = 0;
long long g_model_fill_bytes = 0;

MStage* mstage(const CMemory::CStage* s, bool create) {
    MStage* freeslot = nullptr;
    const uint32_t top = s->m_heapTop;
    for (MStage& m : g_ms) {
        if (m.top == top) return &m;
        if (!m.top && !freeslot) freeslot = &m;
    }
    if (!create || !freeslot) return nullptr;
    freeslot->top = top;
    return freeslot;
}

// The console's request for an alloc, or 0 when no entry covers it: the stage's own entries first.
uint32_t console_request(const char* stage, const char* file, int line, uint32_t request) {
    if (!file) return 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (const SiteRule& r : kSites) {
            if (r.line != line || __builtin_strcmp(r.file, file) != 0) continue;
            if (pass == 0 ? !(r.stage && __builtin_strcmp(r.stage, stage) == 0) : r.stage != nullptr) continue;
            switch (r.kind) {
            case 'E':
                if (r.e64 == request) return r.size;
                break;
            case 'S':
                return request ? request : 0x40;   // alloc: a request of 0 takes 0x40
            case 'H':
                return (request + 1) / 2;
            case 'A':
                if (r.e64 && request >= r.c64) return r.c32 + (request - r.c64) / r.e64 * r.e32;
                break;
            }
        }
    }
    return 0;
}

void log_line(const char* tag, const CMemory::CStage* s, uint32_t a, uint32_t b, const char* file, int line) {
    if (!ffcc::runtime::heap_log_wanted()) return;
    char text[256];
    char* p = text;
    put_str(p, tag);
    put_str(p, " ");
    put_dec(p, ffcc::runtime::heap_check_row());
    put_str(p, " ");
    put_hex(p, addr(s));
    put_str(p, " ");
    put_hex(p, a);
    put_str(p, " ");
    put_hex(p, b);
    if (file) {
        put_str(p, " ");
        put_str(p, file, 0x24);
        put_str(p, ":");
        put_dec(p, line);
    }
    *p = 0;
    ffcc::runtime::heap_model_line(text);
}

void unknown_site(MStage* m, const CMemory::CStage* s, const char* file, int line) {
    if (!m->modeled) return;
    m->modeled = 0;
    m->top = 0;   // the slot back to the pool: the stage is not modeled until it is created again
    char t[160];
    char* q = t;
    put_str(q, s->m_allocationSourceStr, 0x40);
    put_str(q, "@");
    put_str(q, file ? file : "", 0x24);
    put_str(q, ":");
    put_dec(q, line);
    *q = 0;
    ffcc::status::push("heap_model_unknown_sites", t);
}

}  // namespace

// initBlock (created 1: the stage filled with 0xCD, head, one free block, tail) or quitBlock (0)
extern "C" void port_heap_stage_hook(CMemory::CStage* s, int created) {
    log_line(created ? "S" : "Q", s, s->m_heapTop, s->m_heapBottom, s->m_allocationSourceStr, 0);
    if (MStage* old = mstage(s, false)) old->top = 0;   // a quit stage, or one created again over it: slot freed
    if (!created) return;
    int modeled = 0;
    if (const char* only = ffcc::runtime::heap_model_stages()) {   // FFCC_HEAP_MODEL_STAGES=a|b (a diagnostic)
        const char* name = s->m_allocationSourceStr;
        for (const char* p = only; *p;) {
            const char* e = p;
            while (*e && *e != '|') ++e;
            if (size_t(e - p) == __builtin_strlen(name) && __builtin_strncmp(p, name, size_t(e - p)) == 0) modeled = 1;
            p = *e ? e + 1 : e;
        }
    } else if (ffcc::runtime::heap_model_on()) {   // only a stage the model reproduced at every oracle walk (kStages)
        for (const char* const* n = kStages; *n; ++n)
            if (__builtin_strcmp(*n, s->m_allocationSourceStr) == 0) modeled = 1;
    }
    if (!modeled) return;   // only a modeled stage takes a slot
    MStage* m = mstage(s, true);
    if (!m) {
        ffcc::status::push("heap_model_no_slot", s->m_allocationSourceStr);
        return;
    }
    m->span = s->m_heapBottom - s->m_heapTop;
    m->modeled = 1;
    m->n = 1;
    m->b[0] = MBlock{0x40, m->span - 0x40 - 0x80, 0};   // memory.cpp initBlock: head at 0, tail at span - 0x40
    m->hwm = 0x80;
}

namespace {
// A fresh block holds what earlier blocks left, addresses in this build's image among it (vtables, a block header's
// source file). The digest masks such a word only while it is whole: a new owner that writes half of it leaves the
// other half, different in each build, and two players' states then "differ" though the game never reads it (the
// chalice's texture coordinates, pppYmMana.cpp 0x3FA, three halfwords a point of which two are written). So the words
// are cleared before the owner gets the block, on every build alike; and before alloc writes the header of the piece it
// splits off, whose end mark is half a word.
void clear_image_words(void* payload, uint32_t size) {
    using namespace ffcc::runtime;
    auto* w = static_cast<uint32_t*>(payload);
    for (uint32_t i = 0; i < size / 4; ++i)
        if (w[i] - uint32_t(kImgWinLo) < uint32_t(kImgWinHi - kImgWinLo)) w[i] = 0;
}

}  // namespace
extern "C" void port_heap_clear_image_words(void* at, unsigned int size) { clear_image_words(at, size); }
namespace {

// A successful CStage::alloc: `request` as the game asked (x64 bytes), the port's block at `payload`.
void model_alloc(CMemory::CStage* s, void* payload, uint32_t request, const char* file, int line) {
    const uint32_t port_size = (request ? (request + 0x3Fu) : 0x40u) & ~0x3Fu;
    log_line("A", s, addr(payload) - s->m_heapTop, uint32_t(request), file, line);
    clear_image_words(payload, port_size);
    const int fill = ffcc::runtime::heap_fill_byte();
    if (fill >= 0) {   // the detector: every fresh payload, whatever the console held
        __builtin_memset(payload, fill, port_size);
        return;
    }
    MStage* m = mstage(s, false);
    if (!m || !m->modeled) return;
    uint32_t want = console_request(s->m_allocationSourceStr, file, line, request);
    if (want == 0) {
        unknown_site(m, s, file, line);
        return;
    }
    want = (want + 0x3Fu) & ~0x3Fu;
    // memory.cpp alloc: the first free block that fits, split when the rest holds a header and more
    int i = 0;
    for (; i < m->n; ++i)
        if (!m->b[i].port && want <= m->b[i].size) break;
    if (i == m->n || m->n + 1 >= kMaxBlocks) {   // the console's stage would be full: the model is off
        unknown_site(m, s, file, line);
        return;
    }
    MBlock& b = m->b[i];
    if (want < b.size - 0x40) {
        for (int k = m->n; k > i + 1; --k) m->b[k] = m->b[k - 1];
        ++m->n;
        m->b[i + 1] = MBlock{uint32_t(b.off + 0x40 + want), uint32_t(b.size - want - 0x40), 0};
        b.size = uint32_t(want);
    }
    b.port = addr(payload);   // used
    const uint32_t start = b.off + 0x40, end = start + b.size;
    if (end > m->hwm) {   // console bytes [max(start, hwm), end) never covered: 0xCD on the console
        const uint32_t from = start > m->hwm ? start : m->hwm;
        const uint32_t skip = from - start;
        if (skip < port_size) {
            __builtin_memset(static_cast<char*>(payload) + skip, 0xCD, port_size - skip);
            ++g_model_fills;
            g_model_fill_bytes += (long long)(port_size - skip);
            ffcc::status::set("heap_model_fills", g_model_fills);
            ffcc::status::set("heap_model_fill_bytes", g_model_fill_bytes);
        }
    }
    uint32_t top = end;
    if (i + 1 < m->n && m->b[i + 1].off == end) top = end + 0x40;   // the split's new header
    if (top > m->hwm) m->hwm = top;
}

}  // namespace

extern "C" void port_msl_rand_restore(unsigned int state);
extern "C" unsigned int port_msl_rand_state(void);

// uint32_t, not the patch's `unsigned long`: the Linux build's mirror makes the game's `long` an `int` (tools/linux/
// inwsl.py long32), this file is not mirrored, and a C-linkage name carries no type (clong_scan.py)
extern "C" void port_heap_alloc_hook(CMemory::CStage* s, void* payload, uint32_t request, const char* file, int line) {
    model_alloc(s, payload, request, file, line);
    // FFCC_PLANT=heap_read[:ROW] (the fill twin's planted control, tools/port/fill_twin.py): the first fresh
    // payload at or after ROW (default 300) is read before anything writes it and its last word added to
    // MSL rand's state, so the game's draws from then on depend on bytes nobody wrote: a twin run with
    // another FFCC_HEAP_FILL must part there, one with the same must not.
    static bool done = false;
    const long long at = ffcc::runtime::heap_plant_row();
    if (at < 0 || done || ffcc::runtime::heap_check_row() < at) return;
    done = true;
    const uint32_t port_size = (request ? (request + 0x3Fu) : 0x40u) & ~0x3Fu;
    unsigned int w;
    __builtin_memcpy(&w, static_cast<char*>(payload) + port_size - 4, 4);
    port_msl_rand_restore(port_msl_rand_state() + w);
    ffcc::status::set("heap_plant_row", ffcc::runtime::heap_check_row());
}

// CStage::free, before the console's merge with free neighbours
extern "C" void port_heap_free_hook(CMemory::CStage* s, void* payload) {
    log_line("F", s, addr(payload) - s->m_heapTop, 0, nullptr, 0);
    MStage* m = mstage(s, false);
    if (!m || !m->modeled) return;
    int i = 0;
    for (; i < m->n; ++i)
        if (m->b[i].port == addr(payload)) break;
    if (i == m->n) {
        unknown_site(m, s, "free of a block the model never placed", 0);
        return;
    }
    m->b[i].port = 0;   // free
    if (i + 1 < m->n && !m->b[i + 1].port) {   // merge the next free block (its header stays as bytes)
        m->b[i].size += m->b[i + 1].size + 0x40;
        for (int k = i + 1; k + 1 < m->n; ++k) m->b[k] = m->b[k + 1];
        --m->n;
    }
    if (i > 0 && !m->b[i - 1].port) {
        m->b[i - 1].size += m->b[i].size + 0x40;
        for (int k = i; k + 1 < m->n; ++k) m->b[k] = m->b[k + 1];
        --m->n;
    }
}


// A failed CStage::alloc (memory.cpp patch: the noError == 0 branch, where the game's own
// System.Printf + heapWalker report it in a debug build; always on, it runs only on a failure the
// game treats as fatal): one "[heap] FULL" line with the request, the stage's span, its used and
// free bytes (headers included) and largest free block, then the used blocks grouped by the
// allocator's file:line (count, payload bytes), the 24 largest groups. Once per stage per run.
extern "C" void port_heap_alloc_failed(const CMemory::CStage* s, uint32_t size, const char* file, int line) {
    if (!s || !s->m_heapHead) return;
    static const CMemory::CStage* done[16];
    static int done_n = 0;
    for (int i = 0; i < done_n; ++i)
        if (done[i] == s) return;
    if (done_n < 16) done[done_n++] = s;

    struct Group { char src[0x24]; int line; long long n, bytes; };
    static Group g[256];
    int gn = 0;
    long long used = 0, freeb = 0, largest = 0, blocks = 0;
    const uint32_t top = s->m_heapTop, bottom = s->m_heapBottom;
    const CBlock* b = s->m_heapHead;
    for (long long k = 0; k < 4000000; ++k) {
        const uint32_t a = uint32_t(b->m_next);
        if (a < top || a > bottom - 0x40) break;
        b = reinterpret_cast<const CBlock*>(uintptr_t(a));
        if (b->m_flags & 2) break;   // the tail
        ++blocks;
        const long long sz = (long long)(unsigned)b->m_size;
        if (b->m_flags & 4) {         // kMemoryBlockUsedFlag
            used += 0x40 + sz;
            int i = 0;
            for (; i < gn; ++i)
                if (g[i].line == b->m_line && __builtin_strncmp(g[i].src, b->m_source, 0x23) == 0) break;
            if (i == gn && gn < 256) {
                __builtin_memset(g[gn].src, 0, sizeof g[gn].src);
                __builtin_strncpy(g[gn].src, b->m_source, 0x23);
                g[gn].line = b->m_line;
                g[gn].n = g[gn].bytes = 0;
                ++gn;
            }
            if (i < gn) {
                ++g[i].n;
                g[i].bytes += sz;
            }
        } else {
            freeb += 0x40 + sz;
            if (sz > largest) largest = sz;
        }
    }
    static char text[512];
    char* p = text;
    put_str(p, "FULL row ");
    put_dec(p, ffcc::runtime::heap_check_row());
    put_str(p, " stage '");
    put_str(p, s->m_allocationSourceStr, 0xF8);
    put_str(p, "' span ");
    put_dec(p, (long long)bottom - top);
    put_str(p, " request ");
    put_dec(p, (long long)size);
    put_str(p, " from ");
    put_str(p, file ? file : "");
    put_str(p, ":");
    put_dec(p, line);
    put_str(p, " used ");
    put_dec(p, used);
    put_str(p, " free ");
    put_dec(p, freeb);
    put_str(p, " largest_free ");
    put_dec(p, largest);
    put_str(p, " blocks ");
    put_dec(p, blocks);
    *p = 0;
    ffcc::runtime::heap_log_line(text);
    {   // status stage_alloc_failures (the G5 walk's crash classes): "stage:request@file:line"
        char line_s[160];
        char* q = line_s;
        put_str(q, s->m_allocationSourceStr, 0x60);
        put_str(q, ":");
        put_dec(q, (long long)size);
        put_str(q, "@");
        put_str(q, file ? file : "", 0x40);
        put_str(q, ":");
        put_dec(q, line);
        *q = 0;
        ffcc::status::push("stage_alloc_failures", line_s);
    }
    for (int shown = 0; shown < 24 && shown < gn; ++shown) {
        int best = shown;
        for (int i = shown + 1; i < gn; ++i)
            if (g[i].bytes > g[best].bytes) best = i;
        const Group t = g[shown];
        g[shown] = g[best];
        g[best] = t;
        p = text;
        put_str(p, "  ");
        put_str(p, g[shown].src, 0x23);
        put_str(p, ":");
        put_dec(p, g[shown].line);
        put_str(p, " n ");
        put_dec(p, g[shown].n);
        put_str(p, " bytes ");
        put_dec(p, g[shown].bytes);
        *p = 0;
        ffcc::runtime::heap_log_line(text);
    }
}
