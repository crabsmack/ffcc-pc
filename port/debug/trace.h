// The port's trace writer and first-diff dump (base, N5c; schema v2 since P3). The port
// fills a Row (trace_v1.gen.h, generated from tools/dolphin/trace_schema.toml) at the top of its
// CPad::Frame and calls ffcc::trace::frame(row). Digests: crc32.h (and digest_gc.h for their
// definitions). A schema-v1 FFCC_TRACE_REF is compared on its v1 columns.
//
//   FFCC_TRACE=path          write the rows (64-byte header, then 500-byte big-endian rows). Each
//                            row is written straight to the file (no buffer to lose in a crash).
//   FFCC_TRACE_ROWS=N        frame() returns false once N rows are written (the port stops)
//   FFCC_TRACE_REF=path      compare each row, lockstep (row i with the reference's row i, as
//                            under load replay), with compare.py's semantics: key/exact fields
//                            equal, float fields within FFCC_TRACE_TOL (default 1e-3, absolute or
//                            relative above 1, NaN == NaN), reported/producer fields ignored
//   FFCC_FIRST_DIFF=path     where the first differing row is described (default: first_diff.json
//                            next to FFCC_TRACE, else in the working directory), with a dump of
//                            every range registered by ffcc::debug::register_dump in
//                            <first_diff>.dump/NAME.bin
//   FFCC_TRACE_STOP=1        frame() returns false at the first differing row
//   FFCC_TRACE_FIELDS=A,B    a diagnostic: only these columns are compared (the first diff and its dumps where
//                            one of them parts, e.g. a reported field behind earlier differences)
//   FFCC_PLANT=field:ROW[:NAME]  the row written at index ROW has field NAME (default rng)
//                            changed: integers xor 1, floats with exponent bit 30 flipped (well
//                            outside any tolerance). The negative control for N5c/N7.
//                            field:ROW-END[:NAME]: every row from ROW to END (the gbaque controls)
#pragma once

#include "trace_v1.gen.h"

namespace ffcc::trace {

// Reads the environment (called by the first frame() if not called before).
void init();
bool enabled();
// One row. Returns false when the run should stop (FFCC_TRACE_ROWS reached, or a first diff
// with FFCC_TRACE_STOP=1).
bool frame(const Row& row);
int rows_written();

struct FirstDiff {
    int row;           // -1 = none yet
    const char* field; // the first differing column, compare.py's order (exact/key, then float)
    double ref, got;
};
FirstDiff first_diff();
void close();

}  // namespace ffcc::trace
