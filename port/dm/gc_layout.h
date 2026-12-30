// The GameCube layout gate's assert.
//
// GC_LAYOUT_ASSERT(Type, expr, expected) fails the build with "GC_LAYOUT:Type" in the message when a
// layout-bound type (read in place from a file, placed at a .pdt-given offset, a .cfd row, the card
// image) loses its GameCube layout on the host. tools/port/gen_layout_gate.py writes every use, from the
// decomp's own STATIC_ASSERT lines; the build counts the asserts and the `GC_LAYOUT:` failures
// (compile with -ferror-limit=0 so every failure is reported).
#ifndef FFCC_PORT_DM_GC_LAYOUT_H
#define FFCC_PORT_DM_GC_LAYOUT_H

#define GC_LAYOUT_ASSERT(Type, expr, expected) static_assert((expr) == (expected), "GC_LAYOUT:" #Type)

#endif
