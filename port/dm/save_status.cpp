// the game's save checks, reported in the run's status JSON (tools/port/card_tests.py reads
// them). src/memorycard.cpp's ChkCrc calls this under TARGET_PC (game/patches/src/memorycard.cpp.patch):
//   save_crc   {"ok": n, "bad": n}   every ChkCrc of a decoded save (the file list checks each slot
//                                     that has a town name, the load checks the chosen one again)
#include "../status.h"

extern "C" void port_save_crc_checked(int ok) {
    ffcc::status::count("save_crc", ok ? "ok" : "bad", 1);
}
