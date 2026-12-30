// port/present_log.h: what the window is shown, present by present (a measurement aid, and the
// flicker test's probe: tools/port/present_tests.py). Every aurora_end_frame is a present of the
// XFB (Aurora's record_xfb_present); with FFCC_PRESENT_LOG set, a stream of present readbacks
// (Aurora patch 0012, the composited picture as the window gets it) is armed at the first present
// of row >= FFCC_PRESENT_ROW and each of the next FFCC_PRESENT_COUNT presents is logged.
//
// Env:
//   FFCC_PRESENT_LOG=PREFIX   PREFIX.csv: one line per present read back:
//                             seq,row,field,kind,copied,fnv64,mean_r,mean_g,mean_b,lit,uniform,width,height
//                             seq = presents since start (Aurora's count, checked against ours),
//                             row/field = the game frame and VI field when it was presented, kind =
//                             vi (a VIWaitForRetrace) | split (port_gx_split_frame) | once (finish),
//                             copied = the frame updated the XFB (with the present hold, Aurora
//                             patch 0013: it drew or asked for a display copy; 0 = the present
//                             repeats the held picture; hold off: always 0), fnv64 = FNV-1a over
//                             the RGBA bytes, lit = the fraction of pixels with any channel above
//                             16, uniform = 1 when every pixel has one RGB colour
//   FFCC_PRESENT_ROW=R        the first row (default 0)
//   FFCC_PRESENT_COUNT=N      presents to read back (default 16, at most 4096)
//   FFCC_PRESENT_PIXELS=K     also write PREFIX.<seq>.rgba for the first K of them (default 0)
//   FFCC_PRESENT_PIXELS_FROM=S  ... for the K presents from sequence S on instead (a closer look at
//                             what the tile log found)
//   FFCC_PRESENT_TILES=1      also PREFIX.tiles: per present logged, u64 seq, u16 tw, u16 th, then
//                             tw x th x 3 bytes, the mean RGB of each 16x16 tile (E7's
//                             present-by-present judge over thousands of presents,
//                             tools/port/present_tests.py --frame-rate)
#pragma once

#include <cstdint>
#include <vector>

namespace ffcc::presents {

void init();
// Just before each aurora_end_frame: `kind` as above.
void before_end_frame(long long row, const char* kind);
// The sequence number the next before_end_frame gives its present (the log joins on it).
unsigned long long seq();
// After aurora_end_frame (and the next aurora_begin_frame): collects finished readbacks.
void after_present();
// At exit: a few more presents via `present` while readbacks are in flight.
void finish(void (*present)());

// the screenshot key's share of the stream. Aurora has one present readback at a time (patches
// 0011, 0012: a single readback is refused while a stream is armed), so a press while this log streams
// takes its picture from the stream: the same readback of the same present.
// covers(seq): the stream is armed, not done, and present `seq` is one of its count.
bool covers(unsigned long long seq);
// want(seq): keep present `seq`'s RGBA when the stream delivers it (one at a time; replaces a want).
void want(unsigned long long seq);
// take(): 1 = the wanted present's RGBA (rows top first) in `px`, w x h; 0 = not read back yet;
// -1 = its readback failed or the stream ended without it.
int take(std::vector<uint8_t>& px, uint32_t& w, uint32_t& h);

}  // namespace ffcc::presents
