// port/runtime/rows.h: the trace-row source interface between the runtime (port flags) and
// game_rows.cpp (compiled with the game's flags: MSL headers first on the include path, so nothing
// here may include a host C++ library header).
#pragma once

#include "../debug/trace_v1.gen.h"

namespace ffcc::runtime {

// Fills a row's game block from the game's state; returns the bad_reads bits. Registered by
// game_rows.cpp (linked only into ffcc.exe; the skeleton has none and writes frame counters only).
using RowSource = uint32_t (*)(ffcc::trace::Row* row);
void set_row_source(RowSource source);
// The number of CFile handles queued and not yet read (m_completionStatus 1 or 4: what CFile::kick
// starts next), for the load replay's chained release (runtime.cpp). Registered by game_rows.cpp.
using QueueProbe = int (*)();
void set_file_queue_probe(QueueProbe probe);
// Called on the game thread at each row's hook, before the row is read (game_rows.cpp: the
// FFCC_CHANGE_MAP probe).
using RowAction = void (*)(long long row);
void set_row_action(RowAction action);

// Trace v2: the per-GBA-core block of a row (trace_schema.toml gba_core, gba_diag) for SI
// port `port` (0-3), called on the game thread at each row's hook after the GameCube fields are
// read. The hook for the port's GBA layer (the embedded mGBA cores): register a source that,
// for a port holding a core, drains/syncs that core to the current virtual time and fills every
// member as trace_schema.py "Digests" defines it (EWRAM/IWRAM/VRAM CRCs, joy_crc over JOYCNT,
// JOYSTAT, JOY_RECV, JOY_TRANS as the GBA's little-endian halfwords; diag: frame counter, the
// latest finished frame's CRC, the raw JOY registers, the last polled keys, present = 1, the
// wire log), and leaves both zero for a port without one: port/sdk/gba.cpp's row_source registers
// itself. A port without a core stays 0, which is what Dolphin writes for a port without a GBA
// (single player stays equal).
using GbaRowSource = void (*)(int port, ffcc::trace::Gbacore* core, ffcc::trace::Gbadiag* diag);
void set_gba_row_source(GbaRowSource source);
GbaRowSource gba_row_source();

// Both builds link their image in this one window (port/p6/state.cpp has why). A 32-bit word of game memory in it
// reads as 0 in the portable digest, and a fresh heap block's words in it are cleared (game_heap.cpp).
constexpr uint64_t kImgWinLo = 0x84000000u, kImgWinHi = 0x88000000u;

// FFCC_VM_STACK_GC_BASE (hex; default the measured 0x80928A80, runtime.cpp): see digest_native.h vm_crc.
uint32_t vm_stack_gc_base();

// FFCC_VM_LOG=FROM:TO (runtime.cpp; a discovery aid): whether rows whose System frame counter is
// `frame` are logged, and the sink for one log line (written to stderr with a "[vm] " prefix).
bool vm_log_wanted(uint32_t frame);
bool vm_fop_wanted();   // FFCC_VM_FOP=1: also each VM calc (port_vm_calc_log)
bool file_log_wanted(uint32_t frame);   // FFCC_FILE_LOG=FROM:TO (game_rows.cpp's CFile queue log)
void vm_log_line(const char* text);

// FFCC_HEAP_CHECK=row|alloc (runtime.cpp; W15, a discovery aid, off by default): 0 off, 1 at each
// row, 2 also at every CStage alloc/free; the row being produced; the sink ("[heap] " on stderr).
int heap_check_level();
long long heap_check_row();
// The console's heap layout model (game_heap.cpp). FFCC_HEAP_FILL=XX: the byte every
// fresh CStage payload is filled with instead of the model (the fill twin's detector), -1 when unset;
// status "heap_fill". FFCC_HEAP_MODEL=0: no model (default on); status "heap_model".
// FFCC_HEAP_LOG=1: the model's events as "[heaplog]" lines on stderr (tools/port/heap_model.py).
int heap_fill_byte();
bool heap_model_on();
bool heap_log_wanted();
// FFCC_HEAP_MODEL_STAGES=NAME|NAME (a diagnostic): model and fill exactly these stages instead of kStages
const char* heap_model_stages();
// FFCC_PLANT=heap_read[:ROW]: the fill twin's planted read of a never-written heap word (game_heap.cpp); -1 off
long long heap_plant_row();
void heap_model_line(const char* text);
// FFCC_HEAP_WALK=FROM[:TO] (runtime.cpp; a discovery aid): at those rows every MEM1 stage's blocks as
// "[heapwalk]" lines (game_heap.cpp), to set beside an oracle MEM1 dump's (tools/port/heap_layout.py).
bool heap_walk_wanted(long long row);
void heap_walk_line(const char* text);
void heap_log_line(const char* text);

}  // namespace ffcc::runtime

// game_heap.cpp: walks every MEM1 stage's block chain, reports the first damage per stage.
extern "C" void port_heap_check(const char* where, const char* file, int line);
// game_heap.cpp also holds the console's heap layout model: port_heap_stage_hook, port_heap_alloc_hook and
// port_heap_free_hook, declared where they are called (the memory.cpp patch).
