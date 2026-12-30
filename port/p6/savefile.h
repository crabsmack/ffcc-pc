// port/p6/savefile.h: the game's save file outside the game (design in
// §4.1). Everything here works on bytes: a raw card image
// (the GameCube's 2043-block format, as Aurora's raw mode and tools/corpus/card.py read it), a .gci (a
// directory entry + the file's blocks, Aurora's GCI folder), the game's file "FFCC" in either (a 0x4000
// header and 4 saves of 0xA000 bytes from 0x4000), and one save decoded to the game's native
// Mc::SaveDat (port/dm/save_codec.h: the port's own encode/decode, so the bytes are the console's).
//
// Offsets are Mc::SaveDat's and Mc::CharaDat's (game/include/ffcc/memorycard.h; the decomp asserts them
// at memorycard.cpp:121-196). Nothing here includes the game's headers or touches the game's state: it
// runs before tick 0 and after confirmed saves, outside the simulation.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace ffcc::savefile {

using Bytes = std::vector<uint8_t>;

constexpr size_t kSlotBytes = 0xA000;        // one save on the card
constexpr size_t kDatBytes = 0x8BD0;         // sizeof(Mc::SaveDat)
constexpr size_t kFileBytes = 0x2C000;       // the file "FFCC": a 0x4000 header + 4 saves
constexpr size_t kGciHeader = 0x40;
constexpr int kSaves = 4, kMembers = 8;
constexpr size_t kChars = 0x14D0, kChar = 0x9C0;   // m_characters, sizeof(CharaDat)

// Mc::CharaDat offsets (memorycard.h)
namespace cd {
constexpr size_t food = 0x12;          // m_letterMeta[8]: the member's food likes (8 x u16; research note §4.3)
constexpr size_t food_block = 0x12;    // 0x12..0x23: the likes and m_unknown022, copied together by Odekake
constexpr size_t item_count = 0x28, equip = 0x34, items = 0x3C, artifacts = 0xBC, cmd_ref = 0xC8, cmd_extra = 0xD8;
constexpr size_t gil = 0xEC, name = 0xF0, letter_count = 0x100, letters = 0x104, letter_bytes = 0xC, exists = 0x5B4;
constexpr size_t evt_flags = 0x5B8, evt_words = 0x6B8, job = 0x8BC, is_away = 0x8C0, is_guest = 0x8C1;
constexpr size_t has_id = 0x8C2, char_id = 0x8C4, origin_serial = 0x8C8, origin_random = 0x8D0, base_index = 0x8D4;
}  // namespace cd
// Mc::SaveDat offsets
namespace sd {
constexpr size_t random = 0x18, crc = 0x1C, party = 0x30, link = 0xC0, town = 0x10C0, mc_serial = 0x13D0, mc_random = 0x13D8;
constexpr size_t mc_has_serial = 0x13DC, save_time = 0x8AD0;
}  // namespace sd
constexpr int kItems = 64, kLetters = 100;
constexpr int32_t kGilMax = 99999999;   // CCaravanWork::AddGil's clamp (gobjwork.cpp:839-873)

uint64_t fnv64(const uint8_t* p, size_t n);
inline uint64_t fnv64(const Bytes& b) { return fnv64(b.data(), b.size()); }
std::string hex64(uint64_t v);

bool read_file(const std::string& path, Bytes& out);
bool write_file_atomic(const std::string& path, const Bytes& b);   // temp + rename
bool exists(const std::string& path);
void make_dirs(const std::string& dir);

// --- the file "FFCC" inside a raw card image or a .gci -------------------------------------------------
// A raw card (16 MiB) or a .gci (0x40 + the file's blocks): the file's bytes, read through the active
// directory and BAT (raw) or straight (gci). put_ffcc writes them back over the same blocks.
bool is_gci(const Bytes& img);
bool get_ffcc(const Bytes& img, Bytes& file, std::string* why = nullptr);
bool put_ffcc(Bytes& img, const Bytes& file, std::string* why = nullptr);

// --- one save for single player and online ------------------------------------
// Single player reads Aurora's GCI folder (<user>/USA/Card A/01-GCCE-FFCC.gci); an online session plays a raw
// card (R8 ships it, the snapshot holds its state: Aurora patches 0031, 0032, 0068). The one save crosses
// between them here, as bytes:
// A blank formatted 2043-block card (16 MiB): tools/corpus/card.py's build([]) (Dolphin's GCMemcard::Format with
// the host's inputs fixed: format time 0, flash id zeros, bias 0, English), the same bytes on every machine.
Bytes blank_card();
// The card a session plays from a .gci: the blank card with the file imported as card.py's build([gci]) imports
// it (the next free block after the last allocated, the directory and BAT copy that is not active made the new
// one, each counter + 1), except that the entry's copy counter (0x35) is kept: a session's mount is not a copy,
// so a save carried online and back stays byte-equal where the game wrote nothing. gci null: the blank card.
bool card_from_gci(const Bytes* gci, Bytes& img, std::string* why = nullptr);
// The .gci of the card's file GCCE/FFCC: the active directory's entry + the file's blocks in BAT order
// (card.py's extract; Dolphin's Memory Card Manager's export).
bool gci_from_card(const Bytes& img, Bytes& gci, std::string* why = nullptr);

// --- one save ----------------------------------------------------------------------------------------------
// slot n's 0xA000 encoded bytes of the file; decoded = native Mc::SaveDat in the first kDatBytes (the rest
// of the 0xA000 as the codec leaves it)
Bytes slot_bytes(const Bytes& file, int n);
void set_slot(Bytes& file, int n, const Bytes& enc);
bool decode(const Bytes& enc, Bytes& dat);             // false: not a save (empty slot: no "GCCE")
Bytes encode(const Bytes& dat);                        // as stored (call fix_crc first)
uint32_t crc(const Bytes& dat);                        // CalcCrc over the big-endian image
bool crc_ok(const Bytes& dat);
void fix_crc(Bytes& dat, uint32_t random);             // m_random := random, m_crc := crc
bool is_save(const Bytes& dat);                        // the save header names the game ("FFCC" at 4)

template <class T> T get(const Bytes& b, size_t off) {
    T v;
    std::memcpy(&v, b.data() + off, sizeof v);
    return v;
}
template <class T> void put(Bytes& b, size_t off, T v) { std::memcpy(b.data() + off, &v, sizeof v); }
inline size_t member(int m) { return kChars + size_t(m) * kChar; }
inline size_t link_at(int a, int b, int c, int d) { return sd::link + size_t(a) * 512 + size_t(b) * 64 + size_t(c) * 8 + size_t(d); }
bool member_exists(const Bytes& dat, int m);
std::string member_name(const Bytes& dat, int m);
uint64_t save_time(const Bytes& dat);
int newest_save(const Bytes& file);                    // the save with the newest m_saveTime, -1 if none

// --- the game's visit (Odekake, decomp memorycard.cpp:1864-1960), port-side ------------------------------
// The game's own checks before a member goes out (goout.cpp:508-551, 1208-1356; wm_menu.cpp:9986-10039),
// as a refusal ("" = allowed): the visited save saved at least once, the visitor saved since creation, not
// away, not a guest itself, not the same data, a free member slot in the visited save, no guest of the
// same character from the same data there already. Plus the port's sanity checks (a doctored save): CRC,
// item ids, equipment indices pointing at held items, gil within the game's clamp.
std::string check_visit(const Bytes& host_dat, const Bytes& guest_dat, int guest_member, int* free_slot);
// mode 1's copy (Odekake's "out" half) into host_dat's member `slot`: exactly the game's, except the home
// record is not marked away here (a one-session visit never marks it; a long visit marks it with
// mark_away once its first save is confirmed) and m_random is given, not Math.Rand.
// family (the default): the member's own family-bond block (m_linkTable[m][*][m][*]: its
// bonds with its family members, which letter templates test) comes along instead of the game's reset
// (0x32 at [0][0], the rest 0), so family letters can be chosen in the host's village
void visit_out(Bytes& host_dat, int slot, const Bytes& guest_dat, int guest_member, uint32_t random, bool family = false);
constexpr size_t kBondBlock = 64;   // m_linkTable[m][i][m][j], i, j < 8
void bonds_get(const Bytes& dat, int m, uint8_t* out);
void bonds_put(Bytes& dat, int m, const uint8_t* in);
// the game's "home" half for the visited save (Odekake mode 0's src side): the guest record zeroed and
// its family-bond block cleared, then m_random / m_crc
void strip_guest(Bytes& host_dat, int slot, uint32_t random);
// A long visit: the home record marked away the game's way. Odekake mode 1's src side
// (memorycard.cpp:1934: m_isAway = 1, then m_random / m_crc) and McCtrl::ChkParty, which the game's own write
// of that save runs (wm_menu.cpp:11376, 11436-11448: a party slot naming an away member := -1). The home game
// then draws the member with its away marker (wm_menu.cpp:7395-7424) and keeps it out of every party
// (wm_menu.cpp:8265-8282, memorycard.cpp:1047-1058); the flag survives the home game's own load and save
// (memorycard.cpp:1381, 1177). Returns the party slots cleared.
int mark_away(Bytes& dat, int m, uint32_t random);
bool is_away(const Bytes& dat, int m);
// The port's return: what the visiting copy gained since it left (v0 = the record as
// it went out, v1 = the record in the last confirmed save of the visited village) applied to the home
// record `home_member` of home_dat. Returns a report (one line per category). The rules: savefile.cpp.
struct ReturnReport {
    uint32_t artifacts_added = 0;   // bits
    int64_t gil_added = 0;
    int items_added = 0, items_removed = 0, items_dropped = 0;   // dropped: the overflow (no free slot)
    std::vector<int16_t> dropped_ids;
    int letters_added = 0, letters_dropped = 0;                    // dropped: past the 100 cap (oldest)
    int flags_changed = 0, words_changed = 0, food_changed = 0, bonds_changed = 0;
    int equipment_set = 0;
    std::string text() const;
};
// v0, v1: kChar bytes each (native CharaDat); b0, b1: the family-bond blocks as the member left and as the
// visited village's save holds them (kBondBlock each; null: bonds not carried). The home record's away flag is
// cleared, as the game's return does (memorycard.cpp:1950).
ReturnReport visit_return(Bytes& home_dat, int home_member, const uint8_t* v0, const uint8_t* v1,
                          const uint8_t* b0 = nullptr, const uint8_t* b1 = nullptr);
// the sanity checks of check_visit on one member record ("" = fine)
std::string check_member(const Bytes& dat, int m);

}  // namespace ffcc::savefile
