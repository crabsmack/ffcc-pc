// port/runtime/game_rows.cpp: the v1 trace row's game block from the game's own state,
// read at the entry of CPad::Frame as Dolphin's patch reads MEM1 (tools/dolphin/patches/,
// port/debug/digest_gc.cpp: the USA addresses).
// Compiled with the game's flags and headers (tools/port/build.py GAME_FLAG_PORT) and linked only
// into ffcc.exe; it registers itself with the runtime and registers the dump ranges the first-diff
// report writes (Game, System, CFlat, Pad, File; port/main.cpp adds MEM1).
//
// Per field (the Dolphin source in brackets):
//   frame          System.m_frameCounter [0x80244558]
//   game_frame     Game.m_gameWork.m_frameCounter [0x8021DE9C]
//   rng            MSL rand's `next` (rand.c, port_msl_rand_state) [0x8032DBF0]
//   scene/map/variant  Game.m_currentSceneId / m_currentMapId / m_currentMapVariantId
//   single, paused m_gameWork.m_menuStageMode, m_gamePaused (u8)
//   io_busy        File.m_fileHandle.m_next != &File.m_fileHandle (the queue sentinel)
//   step_mode      low byte of System.m_scenegraphStepMode
//   script_hash    FNV-1a 32 of Game.m_currentScriptName
//   timerA, script_time, vm_event_flags (CFlat.m_eventFlags)
//   input[i]       Pad.m_padInputs[i].button[0]
//   party[i]       Game.m_scriptFoodBase[i] (hp, maxhp, status_crc, gil) and m_partyObjArr[i]
//                  (m_worldPosition, m_rotationY)
//   flags/inventory/caravan/mon/vm_crc  digest_native.h over Game and CFlat
//   frame_crc      0 (reported only: the port has no XFB in RAM)
// Trace v2 (trace_schema.py "Digests" names every byte):
//   link_flags     Joybus m_threadInitFlag, m_binLoaded, m_exitThreadFlag, m_threadRunningMask
//   link_state[i]  m_threadParams[i] m_state, m_subState, m_ctrlModeArr[i], m_nextModeTypeArr[i],
//                  m_gbaStatus, m_padType
//   link_io[i]     m_cmdCount[i], m_txWordCount[i], link_io_crc (counters, queues, buffers, letter)
//   gbaque_crc     GbaQue's declared integer fields (gbaque_crc below: GameCube offsets, read at
//                  the x64 offsets the semaphores shift them to)
//   gba_core/diag  the GBA layer's row source (port/sdk/gba.cpp row_source, rows.h), 0 on a port
//                  without a GBA
#include "ffcc/cflat_runtime2.h"
#include "ffcc/file.h"
#include "ffcc/game.h"
#include "ffcc/gbaque.h"
#include "ffcc/joybus.h"
#include "ffcc/monobj.h"
#include "ffcc/monobj_boss.h"
#include "ffcc/pad.h"
#include "ffcc/partyobj.h"
#include "ffcc/quadobj.h"
#include "ffcc/system.h"
#include "ffcc/memorycard.h"
#include "ffcc/p_menu.h"

// No host C++ library headers here (the game's flags put MSL's first): rows.h, the debug
// headers and digest_native.h use only <cstddef>/<cstdint>/<cstring> and compiler builtins.
#include "../debug/crc32.h"
#include "../debug/debug.h"
#include "digest_native.h"
#include "rows.h"
#include "../status.h"

namespace ffcc::trace { bool enabled(); }   // debug/trace.h
namespace ffcc::playrec { bool due(); }     // debug/play_record.h

extern "C" u32 port_msl_rand_state(void);
extern "C" int port_change_map_probe(int* stage, int* map, long long* row);   // runtime.cpp: FFCC_CHANGE_MAP
extern "C" int port_gba_link_late_fired(void);   // port/sdk/gba.cpp: the link_late control
extern "C" int port_writes_take(long long row, int* kind, int* index, unsigned* value, int* is_max,
                                unsigned* words);   // runtime.cpp: FFCC_WRITES
extern "C" void port_msl_rand_restore(u32 state);   // rand.c (TARGET_PC)
extern volatile unsigned int m_AutoID;   // RedSound.cpp: the SE/stream/wave auto-ID counter (FFCC_PARTY_LOG's aid)

static_assert(sizeof(CFlatRuntime::CCodeIndex) == 4, "CCodeIndex must be the VM's one 32-bit word (cflat_runtime.h)");

namespace {

// FFCC_VM_LOG=FROM:TO (a discovery aid): at each row's hook whose System frame counter is in
// [FROM, TO], print the VM's nonzero globals and its script objects (id as the GameCube address,
// class, code position, wait) to stderr, in the form a Dolphin
// MEM1 dump's are listed in, so the first differing global or object can be read off.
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
void put_str(char*& p, const char* s) {
    while (*s) *p++ = *s++;
}

void vm_log(uint32_t frame) {
    if (!ffcc::runtime::vm_log_wanted(frame)) return;
    using namespace ffcc::runtime;
    const uint32_t base = vm_stack_gc_base();
    const uintptr_t stack = reinterpret_cast<uintptr_t>(CFlat.m_stackStorage);
    static char line[64 * 1024];
    char* p = line;
    put_str(p, "frame ");
    put_dec(p, frame);
    put_str(p, " card result ");
    put_dec(p, MemoryCardMan.m_result);
    put_str(p, " done ");
    put_dec(p, MemoryCardMan.m_opDoneFlag);
    put_str(p, " state ");
    put_dec(p, MemoryCardMan.m_state);
    put_str(p, " slot ");
    put_dec(p, (unsigned char)MemoryCardMan.m_currentSlot);
    put_str(p, " mcreq ");
    put_dec(p, MenuPcs.m_mcRequest);
    put_str(p, " mcstate ");
    put_dec(p, MenuPcs.m_mcCtrl.m_state);
    put_str(p, " globals ");
    put_dec(p, CFlat.m_permanentVarCount);
    put_str(p, ":");
    for (int i = 0; i < CFlat.m_permanentVarCount && i < 4096 && p < line + sizeof line - 64; ++i) {
        if (!CFlat.m_permanentVarValues[i]) continue;
        *p++ = ' ';
        put_dec(p, i);
        *p++ = '=';
        put_hex(p, CFlat.m_permanentVarValues[i]);
    }
    *p = 0;
    vm_log_line(line);
    const auto* sentinel = &CFlat.m_objectSentinel;
    int n = 0;
    for (const auto* o = sentinel->m_next; o && o != sentinel && n < 200; o = o->m_next, ++n) {
        p = line;
        put_str(p, "  id ");
        put_hex(p, uint32_t(base + (uint32_t(o->m_id) - uint32_t(stack))));
        put_str(p, " class ");
        put_dec(p, o->m_classIndex);
        put_str(p, " codepos ");
        put_hex(p, uint32_t(o->m_codePos));
        put_str(p, " wait ");
        put_dec(p, o->m_waitCounter);
        *p = 0;
        vm_log_line(line);
    }
}

}  // namespace

// The game is at its memory card: from the mount to the unmount of a save, a load or the file list (McUnmount and McEnd
// leave the state 2 or 0 and no slot). A save writes its header some frames before its data, so an end between the two loses it.
extern "C" int port_card_busy(void) {
    return static_cast<signed char>(MemoryCardMan.m_currentSlot) != -1 || MemoryCardMan.m_state == 1;
}

// The VM's system-function calls under FFCC_VM_LOG (cflat_runtime.cpp objectFrame, TARGET_PC):
// the calling object's class, the function's kind/index/name, its return and result.
extern "C" void port_vm_syscall_log(int cls, int kind, int index, int ret, int result, const char* name) {
    if (!ffcc::runtime::vm_log_wanted(System.m_frameCounter)) return;
    char line[160];
    char* p = line;
    put_str(p, "  call class ");
    put_dec(p, cls);
    put_str(p, " sys ");
    put_dec(p, kind);
    *p++ = '/';
    put_dec(p, index);
    *p++ = ' ';
    for (int i = 0; i < 0x20 && name[i]; ++i) *p++ = name[i];
    put_str(p, " ret ");
    put_dec(p, ret);
    put_str(p, " result ");
    put_dec(p, result);
    *p = 0;
    ffcc::runtime::vm_log_line(line);
}

// The VM's arithmetic under FFCC_VM_LOG plus FFCC_VM_FOP=1 (cflat_runtime.cpp calc, TARGET_PC):
// "  op class C pos P op O lhs L rhs R -> X", operands as raw words (floats'
// bits), one line per calc, so a script's float chain can be read off and compared.
extern "C" int port_vm_fop_on(void) { return ffcc::runtime::vm_fop_wanted() ? 1 : 0; }
extern "C" void port_vm_calc_log(int cls, unsigned int code_pos, int op, unsigned int lhs, unsigned int rhs,
                                 unsigned int result) {
    if (!ffcc::runtime::vm_log_wanted(System.m_frameCounter)) return;
    char line[160];
    char* p = line;
    put_str(p, "  op class ");
    put_dec(p, cls);
    put_str(p, " pos ");
    put_hex(p, code_pos);
    put_str(p, " op ");
    put_hex(p, uint32_t(op));
    put_str(p, " lhs ");
    put_hex(p, lhs);
    put_str(p, " rhs ");
    put_hex(p, rhs);
    put_str(p, " -> ");
    put_hex(p, result);
    *p = 0;
    ffcc::runtime::vm_log_line(line);
}

namespace {

bool file_queue_busy() {
    // CFile::CHandle's first member is its private m_next (file.h); the queue is empty when the
    // sentinel links to itself (Dolphin: u32 at 0x8021DD0C != 0x8021DD0C)
    const CFile::CHandle* sentinel = &File.m_fileHandle;
    const CFile::CHandle* next = nullptr;
    __builtin_memcpy(&next, static_cast<const void*>(sentinel), sizeof(void*));
    return next != sentinel;
}

// CFile::CHandle's private links and status, reached the standard way (an explicit instantiation
// may name a private member): the queue is walked as CFile::kick walks it (m_previous from the
// sentinel), counting the reads still to come: handles waiting to be read (m_completionStatus 1,
// or 4 = retry) and a read in flight (2) that doesn't reach its file's end.
template <class Tag, typename Tag::type M>
struct Steal {
    friend typename Tag::type get(Tag) { return M; }
};
struct PrevTag {
    using type = CFile::CHandle* CFile::CHandle::*;
    friend type get(PrevTag);
};
struct StatusTag {
    using type = int CFile::CHandle::*;
    friend type get(StatusTag);
};
struct LengthTag {
    using type = int CFile::CHandle::*;
    friend type get(LengthTag);
};
struct ChunkTag {
    using type = unsigned int CFile::CHandle::*;
    friend type get(ChunkTag);
};
struct OffsetTag {
    using type = unsigned int CFile::CHandle::*;
    friend type get(OffsetTag);
};
struct NameTag {
    using type = char (CFile::CHandle::*)[64];
    friend type get(NameTag);
};
template struct Steal<PrevTag, &CFile::CHandle::m_previous>;
template struct Steal<StatusTag, &CFile::CHandle::m_completionStatus>;
template struct Steal<LengthTag, &CFile::CHandle::m_length>;
template struct Steal<ChunkTag, &CFile::CHandle::m_chunkSize>;
template struct Steal<OffsetTag, &CFile::CHandle::m_currentOffset>;
template struct Steal<NameTag, &CFile::CHandle::m_name>;

int file_queue_pending() {
    CFile::CHandle* const sentinel = &File.m_fileHandle;
    int n = 0, guard = 0;
    for (CFile::CHandle* h = sentinel->*get(PrevTag{}); h && h != sentinel && guard < 4096; h = h->*get(PrevTag{}), ++guard) {
        const int s = h->*get(StatusTag{});
        n += s == 1 || s == 4;
        // a read in flight that isn't its file's last chunk: the game reads the rest after it
        // (measured: dvd/sound/wave/wave0105.wd, 1,479,512 bytes, read as 1 MiB + 430,936)
        if (s == 2 && (long long)(h->*get(OffsetTag{})) + (h->*get(ChunkTag{})) < (long long)(h->*get(LengthTag{}))) ++n;
    }
    return n;
}

// FFCC_FILE_LOG=FROM:TO (a discovery aid): at each row's hook in [FROM, TO] (System frame
// counter), print the CFile queue (name, status, offset, chunk, length) to stderr.
void file_log(uint32_t frame) {
    if (!ffcc::runtime::file_log_wanted(frame)) return;
    static char line[8192];
    char* p = line;
    put_str(p, "[file] frame ");
    put_dec(p, frame);
    CFile::CHandle* const sentinel = &File.m_fileHandle;
    int guard = 0;
    for (CFile::CHandle* h = sentinel->*get(PrevTag{}); h && h != sentinel && guard < 32 && p < line + sizeof line - 160;
         h = h->*get(PrevTag{}), ++guard) {
        put_str(p, " | ");
        char name[65];
        __builtin_memcpy(name, h->*get(NameTag{}), 64);
        name[64] = 0;
        put_str(p, name);
        put_str(p, " st ");
        put_dec(p, h->*get(StatusTag{}));
        put_str(p, " off ");
        put_dec(p, h->*get(OffsetTag{}));
        put_str(p, " chunk ");
        put_dec(p, h->*get(ChunkTag{}));
        put_str(p, " len ");
        put_dec(p, h->*get(LengthTag{}));
    }
    *p = 0;
    ffcc::runtime::vm_log_line(line);
}

// ---- trace v2: the GBA link, GameCube side ---------------------------------------------------
// link_io[i].io_crc, field by field in trace_schema.py's order (Dolphin's LinkIoCrc reads the same
// fields out of MEM1).
uint32_t link_io_crc(int i) {
    using ffcc::runtime::Digest;
    Digest d;
    const JoyBus& jb = Joybus;
    const ThreadParam& tp = jb.m_threadParams[i];
    d.all(jb.m_cmdCount[i], jb.m_secCmdCount[i], jb.m_txWordIndex[i], jb.m_pposWordIndex[i], jb.m_txWordCount[i]);
    d.all(tp.m_recvWriteIdx, tp.m_recvReadIdx, tp.m_initialCodeReceived, tp.m_gbaBootFlag, tp.m_bootRetryCount);
    d.all(tp.m_prevState, tp.m_altState, tp.m_pposCounter, tp.m_unk3, tp.m_errorRetry, tp.m_counter0x2B,
          tp.m_skipProcessingFlag, tp.m_sentStartFlag, tp.m_flags);
    d.all(jb.m_stageFlags[i], jb.m_modeXArr[i], jb.m_stateCodeArr[i], jb.m_stateFlagArr[i]);
    d.all(jb.m_cmdQueueData[i]);
    // the received words as they came off the wire (memory order, as GbaQue's m_queue below: joybus.cpp reads them
    // as bytes and hands them to GbaQue.SetQueue): digested as they lie, the console's big-endian read
    {
        const uint8_t* w = reinterpret_cast<const uint8_t*>(jb.m_recvQueueEntriesArr[i]);
        for (size_t k = 0; k < sizeof jb.m_recvQueueEntriesArr[i]; ++k) d.put(w[k]);
    }
    const JoyBus::JoyBusRecvBuffer& rb = jb.m_recvBuffer[i];
    d.all(rb.m_length, rb.m_cmdFlags, rb.m_unk05, rb.m_crc);
    const int n = rb.m_length <= 0 ? 0 : rb.m_length > 0x400 ? 0x400 : rb.m_length;
    for (int k = 0; k < n; ++k) d.put(rb.m_payload[k]);
    d.all(jb.m_joyDataPacketBuffer[i], jb.m_playerPosPacketBuffer[i]);
    const unsigned int size = jb.m_letterSizeArr[i];
    d.put(size);
    if (const char* letter = jb.m_letterBuffer[i]) {
        const unsigned int take = size < 0x2800u ? size : 0x2800u;
        for (unsigned int k = 0; k < take; ++k) d.put(uint8_t(letter[k]));
    }
    return d.crc.value;
}

// gbaque_crc: GbaQueue's members are private and hold no pointers after its four semaphores, and
// every one is naturally aligned, so on x64 each sits at its GameCube offset shifted by the
// semaphores' growth (0x30 on the GameCube, 4 x sizeof(OSSemaphore) here); the size assert below
// proves nothing else moved. Each element is read at its width and digested big-endian.
// m_queue (0x30) holds the words the JoyBus threads received as they came off the wire: joybus.cpp and ExecutQueue
// read them as bytes (cmdBytes[0] is the command), so its memory equals the console's byte for byte and a word's
// value as a little-endian number is the console's reversed. It is digested in memory order (size 0: four bytes as
// they lie), which is what the console's big-endian read of the same bytes digests (mp2_cmake
// row 1,487, player 1's craft packet 1C 95 F5 00 pending at the row hook, digested as 0x00F5951C).
struct QueRun {
    uint16_t off;
    uint8_t size;   // 1, 2 or 4: a number of that width; 0: a 4-byte word in memory order
    uint16_t count;
};
constexpr QueRun kQueHead[] = {{0x30, 0, 256}, {0x430, 4, 4}, {0x440, 1, 4}, {0x444, 4, 2}, {0x44C, 1, 1}, {0x44E, 2, 2}};
constexpr QueRun kQuePInfo[] = {{0x00, 1, 0x14}, {0x14, 2, 1}, {0x16, 1, 0x0E}, {0x24, 4, 4}, {0x36, 2, 0x4E}, {0xD2, 1, 9}};
constexpr QueRun kQueEntity[] = {{0x00, 1, 4}, {0x04, 2, 8}};
constexpr QueRun kQueMid[] = {{0x2A74, 1, 0x81}, {0x2AF8, 4, 1}, {0x2AFC, 1, 1}, {0x2B00, 1, 1}, {0x2B04, 4, 1}};
constexpr QueRun kQueMapObj[] = {{0x00, 1, 1}, {0x04, 2, 4}};
constexpr QueRun kQueFlags[] = {{0x2C88, 1, 6}, {0x2C8E, 2, 4}, {0x2C96, 1, 4}, {0x2C9C, 4, 4}, {0x2CAC, 1, 6}};
constexpr QueRun kQueCMake[] = {{0x00, 1, 2}, {0x02, 2, 2}, {0x06, 1, 0x1A}};
constexpr QueRun kQueTail[] = {{0x2D32, 1, 0x11}, {0x2D44, 2, 8}, {0x2D54, 1, 0x0E}};
constexpr size_t kGcQueSemaphores = 0x30, kGcQueSize = 0x2D64;
constexpr size_t kQueShift = 4 * sizeof(OSSemaphore) - kGcQueSemaphores;
static_assert(sizeof(GbaQueue) == (4 * sizeof(OSSemaphore) + kGcQueSize - kGcQueSemaphores + alignof(GbaQueue) - 1) /
                                          alignof(GbaQueue) * alignof(GbaQueue),
              "GbaQueue's x64 layout is the GameCube's shifted by its semaphores");

template <size_t N>
void que_runs(ffcc::runtime::Digest& d, const uint8_t* q, size_t base, const QueRun (&runs)[N]) {
    for (const QueRun& r : runs)
        for (int k = 0; k < r.count; ++k) {
            const uint8_t* p = q + base + r.off + kQueShift + size_t(k) * (r.size ? r.size : 4u);
            if (r.size == 0) {
                for (int b = 0; b < 4; ++b) d.put(p[b]);
            } else if (r.size == 1) {
                d.put(p[0]);
            } else if (r.size == 2) {
                uint16_t v;
                __builtin_memcpy(&v, p, 2);
                d.put(v);
            } else {
                uint32_t v;
                __builtin_memcpy(&v, p, 4);
                d.put(v);
            }
        }
}

uint32_t gbaque_crc() {
    ffcc::runtime::Digest d;
    const uint8_t* q = reinterpret_cast<const uint8_t*>(&GbaQue);
    que_runs(d, q, 0, kQueHead);
    for (size_t k = 0; k < 8; ++k) que_runs(d, q, 0x454 + k * 0xDC, kQuePInfo);
    for (size_t k = 0; k < 400; ++k) que_runs(d, q, 0xB34 + k * 0x14, kQueEntity);
    que_runs(d, q, 0, kQueMid);
    for (size_t k = 0; k < 32; ++k) que_runs(d, q, 0x2B08 + k * 12, kQueMapObj);
    que_runs(d, q, 0, kQueFlags);
    for (size_t k = 0; k < 4; ++k) que_runs(d, q, 0x2CB2 + k * 0x20, kQueCMake);
    que_runs(d, q, 0, kQueTail);
    return d.crc.value;
}

void fill_link(ffcc::trace::Row* r) {
    const JoyBus& jb = Joybus;
    r->link_flags = uint32_t(jb.m_threadInitFlag) << 24 | uint32_t(uint8_t(jb.m_binLoaded)) << 16 |
                    uint32_t(uint8_t(jb.m_exitThreadFlag)) << 8 | uint32_t(uint8_t(jb.m_threadRunningMask));
    for (int i = 0; i < 4; ++i) {
        const ThreadParam& tp = jb.m_threadParams[i];
        ffcc::trace::Linkstate& s = r->link_state[i];
        s.state = tp.m_state;
        s.sub = uint8_t(tp.m_subState);
        s.ctrl_mode = jb.m_ctrlModeArr[i];
        s.next_mode = jb.m_nextModeTypeArr[i];
        s.status = tp.m_gbaStatus;
        s.pad_type = tp.m_padType;
        ffcc::trace::Linkio& io = r->link_io[i];
        io.cmd_count = jb.m_cmdCount[i];
        io.tx_count = jb.m_txWordCount[i];
        io.io_crc = link_io_crc(i);
    }
    r->gbaque_crc = gbaque_crc();
    if (const ffcc::runtime::GbaRowSource gba = ffcc::runtime::gba_row_source())
        for (int i = 0; i < 4; ++i) gba(i, &r->gba_core[i], &r->gba_diag[i]);
}
// with no trace written or compared nothing reads the row, and its digests (each GBA's 384 KB among them) were
// 9 % of the game thread on a slow two-core PC. What stays is what the row does to the state: the clients run to now
void skip_row(ffcc::trace::Row* r) {
    if (const ffcc::runtime::GbaRowSource gba = ffcc::runtime::gba_row_source())
        for (int i = 0; i < 4; ++i) gba(i, nullptr, nullptr);
    vm_log(r->frame);
    file_log(r->frame);
}

uint32_t fill(ffcc::trace::Row* r) {
    using namespace ffcc::runtime;
    __builtin_memset(r, 0, sizeof *r);
    port_heap_check("row", nullptr, 0);   // FFCC_HEAP_CHECK (game_heap.cpp; off by default)
    uint32_t bad = 0;
    const CGame::CGameWork& gw = Game.m_gameWork;
    r->frame = System.m_frameCounter;
    for (int i = 0; i < 4; ++i) r->input[i] = Pad.m_padInputs[i].button[0];   // every row: a recording's digests take them
    if (!ffcc::trace::enabled() && !ffcc::playrec::due()) {
        skip_row(r);
        return 0;
    }
    r->game_frame = gw.m_frameCounter;
    r->rng = port_msl_rand_state();
    r->scene = Game.m_currentSceneId;
    r->map = Game.m_currentMapId;
    r->variant = Game.m_currentMapVariantId;
    r->single = gw.m_menuStageMode;
    r->paused = gw.m_gamePaused;
    r->io_busy = file_queue_busy();
    r->step_mode = uint8_t(System.m_scenegraphStepMode);
    r->script_hash = ffcc::trace::fnv1a32(Game.m_currentScriptName, sizeof Game.m_currentScriptName);
    r->timerA = gw.m_timerA;
    r->script_time = gw.m_scriptGlobalTime;
    r->vm_event_flags = CFlat.m_eventFlags;
    for (int i = 0; i < 4; ++i) {
        ffcc::trace::Party& p = r->party[i];
        if (const CCaravanWork* w = Game.m_scriptFoodBase[i]) {
            p.hp = w->m_hp;
            p.maxhp = w->m_maxHp;
            p.status_crc = status_crc(*w);
            r->gil[i] = w->m_gil;
        }
        if (const CGPartyObj* o = Game.m_partyObjArr[i]) {
            p.x = o->m_worldPosition.x;
            p.y = o->m_worldPosition.y;
            p.z = o->m_worldPosition.z;
            p.rot_y = o->m_rotationY;
        }
    }
    r->flags_crc = flags_crc(gw, Game.m_caravanWorkArr);
    r->inventory_crc = inventory_crc(Game.m_caravanWorkArr);
    r->caravan_crc = caravan_crc(Game.m_caravanWorkArr);
    r->mon_crc = mon_crc(Game.m_monWorkArr);
    r->vm_crc = vm_crc(CFlat, vm_stack_gc_base(), &bad);
    r->frame_crc = 0;
    fill_link(r);
    vm_log(r->frame);
    file_log(r->frame);
    return bad;
}

// the ChangeMap probe (FFCC_CHANGE_MAP=stage,map[,row]): at that row's hook, on the game
// thread, the map load the CFlat syscall does (cflat_r2system.cpp:593: ChangeMap(stage, map, 0, 1)):
// geometry and the field .pdt, no script events; for maps no `-f SCRIPT` start reaches.
// FFCC_WRITES (runtime.cpp parses it): this row's named writes, applied where the
// oracle's DOLPHIN_WRITES applies them (patches/writes.diff: the row hook, before the row is read) and
// listed in the status's `writes` as "ROW:TARGET:VALUE" with the value written ("...:absent" when the
// party slot or monster work has no object: Dolphin skips those too).
// the oracle's patches/poswrites.diff: kinds 3-5 write party slot N's kinematic state,
// the floats' bits as given: pos (m_worldPosition; the 8 attack and 8 damage colliders' world positions moved
// by the same float delta first, so this frame's update() copies them into the attack colliders' previous
// positions and hit() sweeps from there, not across the move), rot (m_rotBaseY, m_rotTargetY), vel
// (m_groundHitOffset). Listed as "ROW:posN:XXXXXXXX/YYYYYYYY/ZZZZZZZZ" (the oracle's log line).
static float bits_f(unsigned b) { float f; __builtin_memcpy(&f, &b, 4); return f; }

static void apply_kin_write(char*& p, int kind, int index, const unsigned* words) {
    put_str(p, kind == 3 ? ":pos" : (kind == 4 ? ":rot" : ":vel"));
    if (index == 8) {
        put_str(p, "C");   // the chalice object (Game.m_chaliceObject), position only
    } else {
        put_dec(p, index);
    }
    CGObject* o = index == 8 ? Game.m_chaliceObject : static_cast<CGObject*>(Game.m_partyObjArr[index]);
    if (!o) {
        put_str(p, ":absent");
        return;
    }
    if (kind == 3) {
        float d[3];
        float* pos = &o->m_worldPosition.x;
        for (int k = 0; k < 3; ++k) d[k] = bits_f(words[k]) - pos[k];
        for (int c = 0; c < 8; ++c) {
            float* a = &o->m_attackColliders[c].m_worldPosition.x;
            float* b = &o->m_damageColliders[c].m_worldPosition.x;
            for (int k = 0; k < 3; ++k) {
                a[k] = a[k] + d[k];
                b[k] = b[k] + d[k];
            }
        }
        for (int k = 0; k < 3; ++k) pos[k] = bits_f(words[k]);
    } else if (kind == 4) {
        o->m_rotBaseY = bits_f(words[0]);
        o->m_rotTargetY = bits_f(words[1]);
    } else {
        o->m_groundHitOffset.x = bits_f(words[0]);
        o->m_groundHitOffset.y = bits_f(words[1]);
        o->m_groundHitOffset.z = bits_f(words[2]);
    }
    const int n = kind == 4 ? 2 : 3;
    *p++ = ':';
    for (int k = 0; k < n; ++k) {
        if (k) *p++ = '/';
        for (int sh = 28; sh >= 0; sh -= 4) *p++ = "0123456789abcdef"[(words[k] >> sh) & 0xF];
    }
}

void apply_writes(long long row) {
    int kind = 0, index = 0, is_max = 0;
    unsigned value = 0;
    unsigned words[3] = {0u, 0u, 0u};
    while (port_writes_take(row, &kind, &index, &value, &is_max, words)) {
        char s[96] = "";
        char* p = s;
        put_dec(p, row);
        if (kind == 11) {
            // the monster object's bg collision bits cleared (damagedFuncMeteoParasiteC clears
            // 0x80000 as it enters a phase), as the oracle's patches/bosswrites.diff does
            put_str(p, ":mbg");
            put_dec(p, index);
            CGMonObj* o = static_cast<CGMonObj*>(Game.m_monObjects[index]);
            if (!o) {
                put_str(p, ": absent");
            } else {
                o->m_bgColMask &= ~value;
                put_str(p, ":");
                put_dec(p, value);
            }
        } else if (kind == 10) {
            // CGPrgObj::changeStat's fields (and CGCharaObj::onChangeStat's bit), as the oracle's
            // patches/bosswrites.diff writes them; skipped when the object is in the state already
            put_str(p, ":mst");
            put_dec(p, index);
            CGMonObj* o = static_cast<CGMonObj*>(Game.m_monObjects[index]);
            if (!o) {
                put_str(p, ": absent");
            } else {
                put_str(p, ":");
                put_dec(p, int(value));
                if (o->m_lastStateId == int(value)) {
                    put_str(p, " (already)");
                } else {
                    o->m_stateArg = 0;
                    o->m_lastStateId = int(value);
                    o->m_stateFrame = 0;
                    o->m_stateFrameGate = 1;
                    o->m_subState = 0;
                    o->m_subFrame = 0;
                    o->m_subFrameGate = 1;
                    o->m_unk63CBits.m_bit80 = 0;
                }
            }
        } else if (kind == 9) {
            // meteo_2's boss's core-damage counter as JP's (damagedFuncMeteoParasiteC's
            // phase 103 on the hit that takes it to 50; addHp feeds it, so an HP write alone leaves it behind)
            reinterpret_cast<MeteoParasiteCBossWork*>(CGMonObj::m_boss)->m_coreDamage = int(value);
            put_str(p, ":mpcd:");
            put_dec(p, int(value));
        } else if (kind >= 6) {
            // m_gameWork's dungeon progress (the scripts' sys(-455)[N] and event flags)
            // and the chalice's element, as JP's peek (e7-peek3.diff) has them
            if (kind == 6) {
                Game.m_gameWork.m_eventWork[index] = static_cast<short>(int(value));
                put_str(p, ":ew");
            } else if (kind == 7) {
                Game.m_gameWork.m_eventFlags[index] = static_cast<signed char>(int(value));
                put_str(p, ":ef");
            } else {
                Game.m_gameWork.m_chaliceElement = int(value);
                put_str(p, ":el");
            }
            if (kind != 8) put_dec(p, index);
            put_str(p, ":");
            put_dec(p, int(value));
        } else if (kind >= 3) {
            apply_kin_write(p, kind, index, words);
        } else if (kind == 0) {
            port_msl_rand_restore(value);
            put_str(p, ":rand:");
            for (int sh = 28; sh >= 0; sh -= 4) *p++ = "0123456789abcdef"[(value >> sh) & 0xF];
        } else {
            CGObjWork* w = kind == 1 ? static_cast<CGObjWork*>(Game.m_scriptFoodBase[index])
                                     : static_cast<CGObjWork*>(&Game.m_monWorkArr[index]);
            put_str(p, kind == 1 ? ":hp" : ":mhp");
            put_dec(p, index);
            if (!w) {
                put_str(p, ":absent");
            } else {
                const unsigned short v = is_max ? w->m_maxHp : (unsigned short)value;
                w->m_hp = v;
                put_str(p, ":");
                put_dec(p, v);
            }
        }
        *p = 0;
        ffcc::status::push("writes", s);
    }
}

// FFCC_PARTY_LOG=FROM:TO[:EVERY] (a discovery aid, runtime.cpp parses it): one
// stderr line per row of what the TAS slices' stops read and the trace does not carry. Per party slot
// 0-1: the position, the carried object (`-` none, `C` the chalice Game.m_chaliceObject, else its
// CFlat id), the prg state (m_lastStateId, the script's csys(-25)), the script members id/c_flag/uc
// (Player classes' members 0, 2, 4), whether its bg mask tests map-jump quads (0x10000) and how many
// quads hold its base point (gobject.cpp objectCollision's onPush test). Then the script globals named
// by FFCC_PARTY_GLOBALS=I,J,.. (indices into m_permanentVarValues), and every live monster object:
// its work (index into Game.m_monWorkArr or `x` outside it), hp/max, its prg state.
extern "C" int port_party_log_row(long long row);
extern "C" void port_party_log_line(const char* s);
extern "C" int port_party_log_globals(int* out, int cap);
// The same state as the JP peek's DOLPHIN_PEEK_STATE (tools/dolphin/patches/e7-peek3.diff), in its form: a
// "[pstate] ROW key=value ..." line on each row (of FFCC_PARTY_LOG's range, every row) where any changed,
// with only what changed: c0/c1 carried object (0, C the chalice, else 1), s0/s1 prg state, el the chalice's
// element, cx/cy/cz the chalice's position (the floats' bits, hex), fN m_eventFlags[N], wN m_eventWork[N],
// mN monster work N's hp (`-` while its maxHp is 0).
static void party_state_log(long long row) {
    enum { kEl = 4, kCx = 5, kF = 8, kW = kF + 256, kM = kW + 256, kN = kM + 64 };
    static long long first = -1;
    static unsigned int prev[kN];
    unsigned int cur[kN];
    int k = 0;
    for (int i = 0; i < 2; ++i) {
        CGPartyObj* o = Game.m_partyObjArr[i];
        CGObject* c = o ? o->m_partyData.carryObject : nullptr;
        cur[k++] = !c ? 0u : (c == Game.m_chaliceObject ? 1u : 2u);
        cur[k++] = o ? unsigned(o->m_lastStateId) : 0xFFFFFFFFu;
    }
    cur[k++] = unsigned(Game.m_gameWork.m_chaliceElement);
    for (int i = 0; i < 3; ++i) {
        unsigned b = 0;
        if (Game.m_chaliceObject) __builtin_memcpy(&b, &(&Game.m_chaliceObject->m_worldPosition.x)[i], 4);
        cur[k++] = b;
    }
    for (int i = 0; i < 256; ++i) cur[k++] = static_cast<unsigned char>(Game.m_gameWork.m_eventFlags[i]);
    for (int i = 0; i < 256; ++i) cur[k++] = static_cast<unsigned short>(Game.m_gameWork.m_eventWork[i]);
    for (int i = 0; i < 64; ++i)
        cur[k++] = Game.m_monWorkArr[i].m_maxHp ? Game.m_monWorkArr[i].m_hp : 0xFFFFFFFFu;
    const bool all = first < 0;
    if (all) first = row;
    char line[8192];
    char* p = line;
    put_str(p, "[pstate] ");
    put_dec(p, row);
    const char* start = p;
    for (int i = 0; i < k && p < line + sizeof line - 32; ++i) {
        if (!all && cur[i] == prev[i]) continue;
        *p++ = ' ';
        if (i < kEl) {
            *p++ = (i % 2) ? 's' : 'c';
            put_dec(p, i / 2);
        } else if (i == kEl) {
            put_str(p, "el");
        } else if (i < kF) {
            *p++ = 'c';
            *p++ = "xyz"[i - kCx];
        } else if (i < kW) {
            *p++ = 'f';
            put_dec(p, i - kF);
        } else if (i < kM) {
            *p++ = 'w';
            put_dec(p, i - kW);
        } else {
            *p++ = 'm';
            put_dec(p, i - kM);
        }
        *p++ = '=';
        if (i < kEl && (i % 2) == 0) {
            put_str(p, cur[i] == 0 ? "0" : (cur[i] == 1 ? "C" : "1"));
        } else if (i >= kCx && i < kF) {
            for (int sh = 28; sh >= 0; sh -= 4) *p++ = "0123456789abcdef"[(cur[i] >> sh) & 0xF];
        } else if (i >= kM && cur[i] == 0xFFFFFFFFu) {
            *p++ = '-';
        } else if (i >= kW && i < kM) {
            put_dec(p, int(static_cast<short>(cur[i])));
        } else {
            put_dec(p, int(cur[i]));
        }
    }
    for (int i = 0; i < k; ++i) prev[i] = cur[i];
    if (p == start) return;
    *p++ = '\n';
    *p = 0;
    port_party_log_line(line);
}

// the live monsters in the JP monster peek's form (tools/dolphin/patches/e7-peek4.diff,
// DOLPHIN_PEEK_MON): a "[pmon] ROW N:px/py/pz/rb/rt/st/sub/sf/ai/tp/hp ..." line on each row of FFCC_PARTY_LOG's
// range with a monster work N (Game.m_monWorkArr[N], its maxHp nonzero) whose object Game.m_monObjects[N] is set:
// position, m_rotBaseY and m_rotTargetY as the floats' bits (hex); m_lastStateId, m_subState, m_stateFrame,
// m_aiState, m_targetPartyIndex, hp (decimal).
static void put_bits(char*& p, float f) {
    unsigned b;
    __builtin_memcpy(&b, &f, 4);
    for (int sh = 28; sh >= 0; sh -= 4) *p++ = "0123456789abcdef"[(b >> sh) & 0xF];
}

static void mon_state_log(long long row) {
    char line[8192];
    char* p = line;
    put_str(p, "[pmon] ");
    put_dec(p, row);
    const char* start = p;
    for (int i = 0; i < 64 && p < line + sizeof line - 160; ++i) {
        const CMonWork& w = Game.m_monWorkArr[i];
        if (!w.m_maxHp) continue;
        CGMonObj* o = static_cast<CGMonObj*>(Game.m_monObjects[i]);
        if (!o) continue;
        *p++ = ' ';
        put_dec(p, i);
        *p++ = ':';
        put_bits(p, o->m_worldPosition.x);
        *p++ = '/';
        put_bits(p, o->m_worldPosition.y);
        *p++ = '/';
        put_bits(p, o->m_worldPosition.z);
        *p++ = '/';
        put_bits(p, o->m_rotBaseY);
        *p++ = '/';
        put_bits(p, o->m_rotTargetY);
        const long long ints[] = {o->m_lastStateId, o->m_subState, o->m_stateFrame, o->m_aiState,
                                  o->m_targetPartyIndex, w.m_hp};
        for (long long v : ints) {
            *p++ = '/';
            put_dec(p, v);
        }
    }
    if (p == start) return;
    // the boss phase's own state, a "bs:BOSSSTATE/COREINDEX/COREDAMAGE" token (CFlat.m_bossState,
    // the area scripts' getSysControl(3); MeteoParasiteCBossWork's m_coreIndex and m_coreDamage, meaningful in meteo_2
    // only). tools/e7's readers skip a token whose name is not a work number.
    const MeteoParasiteCBossWork* bw = reinterpret_cast<const MeteoParasiteCBossWork*>(CGMonObj::m_boss);
    put_str(p, " bs:");
    put_dec(p, CFlat.m_bossState);
    *p++ = '/';
    put_dec(p, bw->m_coreIndex);
    *p++ = '/';
    put_dec(p, bw->m_coreDamage);
    *p++ = '\n';
    *p = 0;
    port_party_log_line(line);
}

// the hot spot each port's A press read in the last frame (partyobj.cpp's note, made before
// the frame clears secondaryTarget), -1 none; a diagnostic of FFCC_PARTY_LOG's [party] line only
static int g_party_tgt2[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
extern "C" void port_party_tgt2_note(int port, int particle_id) {
    if (port >= 0 && port < 8) g_party_tgt2[port] = particle_id;
}

// a party object's HP loss and its source (charaobj.cpp addHp's note), as a "[phit] ROW port
// delta hp_after src_id src_state src_work" line in FFCC_PARTY_LOG's range; ROW is the row the frame is computing (the
// last hook's row + 1)
static long long g_party_row = -1;
extern "C" void port_party_hit_note(int port, int delta, int hp_after, int src_id, int src_state, int src_work) {
    const long long row = g_party_row + 1;
    if (g_party_row < 0 || !port_party_log_row(-1 - row)) return;
    char line[160];
    char* p = line;
    put_str(p, "[phit] ");
    const long long v[] = {row, port, delta, hp_after, src_id, src_state, src_work};
    for (int i = 0; i < 7; ++i) {
        if (i) *p++ = ' ';
        put_dec(p, v[i]);
    }
    *p++ = '\n';
    *p = 0;
    port_party_log_line(line);
}

static void party_log(long long row) {
    g_party_row = row;
    if (port_party_log_row(-1 - row)) {   // the state lines: every row of the range
        party_state_log(row);
        mon_state_log(row);
    }
    if (!port_party_log_row(row)) return;
    char line[2048];
    char* p = line;
    put_str(p, "[party] row ");
    put_dec(p, row);
    put_str(p, " map ");
    put_dec(p, Game.m_currentMapId);
    put_str(p, "/");
    put_dec(p, Game.m_currentMapVariantId);
    put_str(p, " chalice ");
    put_dec(p, Game.m_chaliceObject ? Game.m_chaliceObject->m_particleId : -1);
    if (Game.m_chaliceObject) {
        put_str(p, " at ");
        put_dec(p, int(Game.m_chaliceObject->m_worldPosition.x * 10.0f));
        put_str(p, ",");
        put_dec(p, int(Game.m_chaliceObject->m_worldPosition.z * 10.0f));
    }
    for (int i = 0; i < 2; ++i) {
        CGPartyObj* o = Game.m_partyObjArr[i];
        put_str(p, " | p");
        put_dec(p, i);
        if (!o) {
            put_str(p, " absent");
            continue;
        }
        Vec base;
        base.x = o->m_worldPosition.x + o->m_groundHitOffset.x;
        base.y = o->m_worldPosition.y + o->m_groundHitOffset.y;
        base.z = o->m_worldPosition.z + o->m_groundHitOffset.z;
        put_str(p, " x ");
        put_dec(p, int(o->m_worldPosition.x * 10.0f));
        put_str(p, " z ");
        put_dec(p, int(o->m_worldPosition.z * 10.0f));
        put_str(p, " carry ");
        CGObject* c = o->m_partyData.carryObject;
        if (!c) {
            put_str(p, "-");
        } else if (c == Game.m_chaliceObject) {
            put_str(p, "C");
        } else {
            put_dec(p, c->m_particleId);
        }
        put_str(p, " st ");
        put_dec(p, o->m_lastStateId);
        // what the A press reads (partyobj.cpp command()): the hot spot it talks to
        // (secondaryTarget: command 12, the desert's teleport) and the command mode's bits
        put_str(p, " tgt2 ");
        const int port_i = o->m_animStateMisc;
        if (port_i >= 0 && port_i < 8 && g_party_tgt2[port_i] >= 0) {
            put_dec(p, g_party_tgt2[port_i]);
        } else {
            put_str(p, "-");
        }
        put_str(p, " cm ");
        put_dec(p, int(o->m_partyData.commandMode));
        const unsigned int* m = o->m_thisBase;
        if (m) {
            put_str(p, " id ");
            put_dec(p, int(m[0]));
            put_str(p, " cf ");
            put_dec(p, int(m[2]));
            put_str(p, " uc ");
            put_dec(p, int(m[4]));
            put_str(p, " prg ");
            put_dec(p, int(m[5]));
        }
        put_str(p, " bgq ");
        put_dec(p, (o->m_bgColMask & 0x10000) ? 1 : 0);
        int inner = 0, quads = 0;
        for (CGQuadObj* q = CFlat.FindGQuadObjFirst(); q; q = CFlat.FindGQuadObjNext(q)) {
            ++quads;
            if (q->isInner(&base)) ++inner;
        }
        put_str(p, " quads ");
        put_dec(p, inner);
        put_str(p, "/");
        put_dec(p, quads);
    }
    put_str(p, " | ew");   // m_gameWork.m_eventWork (the scripts' sys(-455)[i]): nonzero entries
    for (int i = 0; i < 256; ++i) {
        if (!Game.m_gameWork.m_eventWork[i]) continue;
        put_str(p, " ");
        put_dec(p, i);
        put_str(p, "=");
        put_dec(p, Game.m_gameWork.m_eventWork[i]);
    }
    int gk[32];
    const int gn = port_party_log_globals(gk, 32);
    if (gn > 0) put_str(p, " | g");
    for (int i = 0; i < gn; ++i) {
        put_str(p, " ");
        put_dec(p, gk[i]);
        put_str(p, "=");
        put_dec(p, (gk[i] >= 0 && gk[i] < CFlat.m_permanentVarCount) ? int(CFlat.m_permanentVarValues[gk[i]]) : -1);
    }
    // the objects an A press could talk to near player 0: the hot spots (m_worldParamA 0x23:
    // command 12's target) within 80 units and any other non-party object within 20: id/kind (worldParamA), position,
    // whether they talk (bg mask 8) and their attack-collision radius (onTalk's reach)
    put_str(p, " | spots");
    if (CGPartyObj* p0 = Game.m_partyObjArr[0]) {
        for (CGObject* so = CFlat.FindGObjFirst(); so && p < line + sizeof line - 96; so = CFlat.FindGObjNext(so)) {
            const float dx = so->m_worldPosition.x - p0->m_worldPosition.x;
            const float dz = so->m_worldPosition.z - p0->m_worldPosition.z;
            const float lim = so->m_worldParamA == 0x23 ? 80.0f : 20.0f;
            if (so == p0 || so == Game.m_partyObjArr[1] || dx * dx + dz * dz > lim * lim) continue;
            put_str(p, " ");
            put_dec(p, so->m_particleId);
            put_str(p, "/");
            put_dec(p, so->m_worldParamA);
            put_str(p, ":");
            put_dec(p, int(so->m_worldPosition.x * 10.0f));
            put_str(p, ",");
            put_dec(p, int(so->m_worldPosition.z * 10.0f));
            put_str(p, (so->m_bgColMask & 8) ? ":t" : ":-");
            put_dec(p, int(so->m_attackColRadius * 10.0f));
        }
    }
    put_str(p, " | aid ");   // RedSound's auto-ID counter (RedSound.cpp m_AutoID; USA .sbss 0x8032E4A4)
    put_dec(p, m_AutoID);
    put_str(p, " | mon");
    const auto* sentinel = &CFlat.m_objectSentinel;
    int n = 0;
    for (const auto* o = sentinel->m_next; o && o != sentinel && n < 400 && p < line + sizeof line - 96;
         o = o->m_next, ++n) {
        if (o->m_engineObject != o) continue;
        CGBaseObj* b = static_cast<CGBaseObj*>(const_cast<CFlatRuntime::CObject*>(o));
        if (!b->IsKindOf(0xAD)) continue;
        CGObject* mo = static_cast<CGObject*>(b);
        CGObjWork* w = mo->m_scriptHandle;
        put_str(p, " ");
        put_dec(p, o->m_particleId);
        put_str(p, ":");
        const CMonWork* arr = Game.m_monWorkArr;
        if (w && reinterpret_cast<const char*>(w) >= reinterpret_cast<const char*>(arr) &&
            reinterpret_cast<const char*>(w) < reinterpret_cast<const char*>(arr + 64)) {
            put_dec(p, int(static_cast<const CMonWork*>(w) - arr));
        } else {
            put_str(p, "x");
        }
        if (w) {
            put_str(p, ":");
            put_dec(p, w->m_hp);
            put_str(p, "/");
            put_dec(p, w->m_maxHp);
        }
        put_str(p, ":s");
        put_dec(p, static_cast<CGPrgObj*>(mo)->m_lastStateId);
    }
    *p++ = '\n';
    *p = 0;
    port_party_log_line(line);
}

void row_action(long long row) {
    apply_writes(row);
    party_log(row);
    // the link_late control (port/sdk/gba.cpp FFCC_GBA_LINK_LATE): the first row hook after the late
    // transfer was issued (tools/port/corpus.py --tag multiplayer reads it from the status)
    static bool late_noted = false;
    if (!late_noted && port_gba_link_late_fired()) {
        late_noted = true;
        ffcc::status::set("gba_link_late_row", int(row));
    }
    static int stage = -1, map = -1;
    static long long at = -1;
    static bool parsed = false;
    if (!parsed) {
        parsed = true;
        if (!port_change_map_probe(&stage, &map, &at)) at = -1;
    }
    if (at < 0 || row != at) return;
    Game.ChangeMap(stage, map, 0, 1);
    char s[48] = "";
    char* p = s;
    put_dec(p, stage);
    put_str(p, ",");
    put_dec(p, map);
    put_str(p, "@");
    put_dec(p, row);
    *p = 0;
    ffcc::status::set("change_map", s);
}

struct Register {
    Register() {
        ffcc::runtime::set_row_source(&fill);
        ffcc::runtime::set_file_queue_probe(&file_queue_pending);
        ffcc::runtime::set_row_action(&row_action);
        ffcc::debug::register_dump("Game", &Game, sizeof Game);
        ffcc::debug::register_dump("System", &System, sizeof System);
        ffcc::debug::register_dump("CFlat", &CFlat, sizeof CFlat);
        ffcc::debug::register_dump("Pad", &Pad, sizeof Pad);
        ffcc::debug::register_dump("File", &File, sizeof File);
        ffcc::debug::register_dump("Joybus", &Joybus, sizeof Joybus);   // trace v2's link fields
        ffcc::debug::register_dump("GbaQue", &GbaQue, sizeof GbaQue);
    }
} s_register;

}  // namespace
