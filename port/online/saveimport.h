// port/online/saveimport.h: a save brought into single player from outside (the launcher's Play page, "Import a
// save...": before it, a save had to be copied into USA\Card A by hand).
//
// Single player reads the game's file from Aurora's GCI folder, <user>/USA/Card A/01-GCCE-FFCC.gci (one .gci per
// file: the directory entry, 0x40 bytes, then the file's blocks). A player's save comes as
//   - a .gci (Dolphin's Memory Card Manager's export, Dolphin's own GCI folder): taken byte for byte, or
//   - a raw card image (.raw: Dolphin's MemoryCardA.USA.raw, 16 MiB, or any of the GameCube's card sizes): the
//     game's file extracted as Dolphin's export writes it (the active directory's entry + the file's blocks in BAT
//     order; tools/corpus/card.py extract, its format notes: GCMemcard, read not copied).
// Only the USA game's file is taken (game code GCCE, maker 01, file name FFCC, 22 blocks), and only when its header
// sizes agree and every save in it passes the game's own CRC (savefile::crc_ok: the check the game's file list
// runs, which erases a save that fails). Anything else is refused with one plain sentence: the Japanese (GCCJ) or
// European (GCCP) release's save, another game's file, a damaged or cut-short file, a card whose header,
// directory or block table fails its checksum.
//
// This file is bytes only (no file system: the launcher reads and writes through SDL, whose paths are UTF-8 on
// every platform); nothing here touches the game's state.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ffcc::saveimport {

using Bytes = std::vector<uint8_t>;

constexpr const char* kFileName = "01-GCCE-FFCC.gci";   // Aurora's name for GCCE/01/FFCC (CardGciFolder gci_filename)

struct Save {
    std::string kind;          // "gci" or "raw" (the source's)
    Bytes gci;                 // the game's file as a .gci: what goes to <user>/USA/Card A/01-GCCE-FFCC.gci
    uint32_t modified = 0;     // the directory entry's last-modified time: seconds since 2000-01-01 (the console's clock)
    int saves = 0;             // saves in the file (each passed its CRC)
    int other_files = 0;       // raw: the card's other files
};

// The file's bytes (`name`: its file name, for the hints a .gcs or .sav gets): "" and *out filled, or why not.
std::string read(const Bytes& data, const std::string& name, Save* out);
// One .gci's checks alone (the file already in the user dir): "" or why it isn't a usable USA save.
std::string check_gci(const Bytes& gci, Save* out);
// <user>/USA/Card A (the folder Aurora's GCI mode mounts as slot A for the game id GCCE: lib/dolphin/card.cpp)
std::string card_dir(const std::string& user_dir);
// "2026-01-31 18:03" for an entry's modified time
std::string when(uint32_t modified);
// "last saved 2026-01-31 18:03, 3 saves" (the window's one line about a save)
std::string describe(const Save& s);
// the backup's name beside the save for a local time stamp "YYYY-MM-DD-HHMMSS": 01-GCCE-FFCC.gci.<stamp>.bak (not a
// .gci: Aurora's GCI folder loads only canonical *.gci names, so the backup is never mounted beside the save)
std::string backup_name(const std::string& stamp);

}  // namespace ffcc::saveimport
