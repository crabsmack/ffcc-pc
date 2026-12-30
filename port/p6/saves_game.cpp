// port/p6/saves_game.cpp: the game's own visit copy, CMemoryCardMan::Odekake (decomp memorycard.cpp:1864-1960),
// called on two decoded saves for `ffcc.exe --saves-selftest` (port/p6/saves.h): the reference the port's
// savefile::visit_out and strip_guest are compared with. Compiled with the game's flags and headers and
// linked into ffcc.exe only (tools/port/build.py GAME_FLAG_PORT, SKELETON_SKIP); never called in a session.
#include "ffcc/memorycard.h"

extern "C" int port_saves_game_odekake(int mode, void* src, int src_member, void* dst, int dst_member) {
    MemoryCardMan.Odekake(mode, *static_cast<Mc::SaveDat*>(src), src_member, *static_cast<Mc::SaveDat*>(dst), dst_member);
    return 1;
}
