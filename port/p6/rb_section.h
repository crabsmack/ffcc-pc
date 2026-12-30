/* port/p6/rb_section.h: the contract of every serialized rollback section.
 *
 * port/p6/state.cpp saves some state as serialized sections (irq, dvd, held, gba_bridge, gba_backend, drawonly);
 * the code that owns each format writes it and reads it back. Two rules, both from the held flip, which
 * the counted held section turned into a no-op without a word (the flip appended a hand-copied record after
 * the blob; the restore stopped at the format's last field and never read it):
 *   1. Every restore returns how many bytes of its blob it read, or PORT_RB_SHORT when the blob ended before its
 *      format did. state.cpp reports anything but the blob's whole length (status rb_section_unread {section:
 *      bytes}, rb_section_short {section: restores}); tools/port/run.py fails a run with either, so a format change
 *      on one side is caught in every rollback run, not only in the probe.
 *   2. Every format's owner provides its R2 plant (one change of its live state, through its own code), so
 *      state.cpp's mutation self-test never hand-encodes another file's layout.
 * Header-only: the sdk's unit tests compile these owners without state.cpp or the status JSON. */
#pragma once

#include <stddef.h>

#define PORT_RB_SHORT ((size_t)-1)
