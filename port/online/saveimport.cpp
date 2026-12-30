// port/online/saveimport.cpp: a save brought into single player from outside (saveimport.h has the design).
// The card's format: tools/corpus/card.py (Dolphin's GCMemcard, read, not copied): 8 KiB blocks; block 0 the
// header, 1-2 the directory and its backup, 3-4 the block allocation table (BAT) and its backup, data from block 5.
#include "saveimport.h"

#include <cstdio>
#include <cstring>

#include "../p6/savefile.h"

namespace ffcc::saveimport {
namespace {

constexpr size_t kBlock = 0x2000;
constexpr size_t kDentry = 0x40;
constexpr int kDirEntries = 127;
constexpr size_t kFst = 5;                                  // header, 2 directories, 2 BATs
constexpr size_t kMbit = 0x20000;                           // one Mbit of card: 16 blocks
constexpr uint16_t kSaveBlocks = uint16_t(savefile::kFileBytes / kBlock);   // the game's file: 22 blocks

uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

// CalculateMemcardChecksums (card.py checksums): the u16 big-endian sum and the sum of complements, 0xFFFF -> 0
bool sums_ok(const uint8_t* p, size_t n, const uint8_t* stored) {
    uint16_t s = 0, inv = 0;
    for (size_t i = 0; i + 1 < n; i += 2) {
        const uint16_t w = be16(p + i);
        s = uint16_t(s + w);
        inv = uint16_t(inv + (w ^ 0xFFFF));
    }
    if (s == 0xFFFF) s = 0;
    if (inv == 0xFFFF) inv = 0;
    return s == be16(stored) && inv == be16(stored + 2);
}

std::string printable(const uint8_t* p, size_t n) {   // a name from the card, for a sentence (stops at its NUL)
    std::string s;
    for (size_t i = 0; i < n && p[i]; ++i) s += p[i] >= 0x20 && p[i] < 0x7F ? char(p[i]) : '?';
    return s;
}

// "" when the entry is the USA game's file (GCCE, maker 01, FFCC), else why it isn't
std::string identity(const uint8_t* e) {
    const std::string game = printable(e, 4), maker = printable(e + 4, 2), name = printable(e + 8, 32);
    if (game == "GCCE" && maker == "01" && name == "FFCC") return "";
    if (game.size() == 4 && game.compare(0, 3, "GCC") == 0 && name == "FFCC") {
        const char r = game[3];
        const std::string which = r == 'J'   ? "the Japanese release of the game"
                                  : r == 'P' ? "the European release of the game"
                                             : "another release of the game";
        return "This save is from " + which + " (game code " + game + "). This port plays the USA release (GCCE) only, "
               "and the game doesn't see another release's save.";
    }
    if (game == "GCCE")
        return "This is one of the game's files but not its save (file \"" + name + "\", maker " + maker + ").";
    return "This is another game's save (game code " + game + ", file \"" + name +
           "\"), not Final Fantasy Crystal Chronicles'.";
}

std::string two(int v) {
    char b[8];
    std::snprintf(b, sizeof b, "%02d", v);
    return b;
}

}  // namespace

std::string check_gci(const Bytes& gci, Save* out) {
    if (gci.size() < kDentry) return "The file is too short to be a save (" + std::to_string(gci.size()) + " bytes).";
    const uint8_t* e = gci.data();
    if (std::string why = identity(e); !why.empty()) return why;
    const uint16_t count = be16(e + 0x38);
    const size_t want = kDentry + size_t(count) * kBlock;
    if (gci.size() != want)
        return "The file is damaged or cut short: " + std::to_string(gci.size()) + " bytes, where its header says " +
               std::to_string(count) + " blocks (" + std::to_string(want) + " bytes).";
    if (count != kSaveBlocks)
        return "The file is damaged: the game's save is " + std::to_string(kSaveBlocks) + " blocks, this one says " +
               std::to_string(count) + ".";
    const Bytes file(gci.begin() + kDentry, gci.end());
    int saves = 0;
    for (int n = 0; n < savefile::kSaves; ++n) {
        savefile::Bytes dat;
        if (!savefile::decode(savefile::slot_bytes(file, n), dat)) continue;   // an empty slot
        if (!savefile::crc_ok(dat))
            return "Save " + std::to_string(n + 1) + " in this file is damaged (its checksum fails): the game would "
                   "erase it.";
        ++saves;
    }
    if (!saves) return "This file holds no saved game.";
    if (out) {
        out->gci = gci;
        out->modified = be32(e + 0x28);
        out->saves = saves;
        if (out->kind.empty()) out->kind = "gci";
    }
    return "";
}

std::string read(const Bytes& data, const std::string& name, Save* out) {
    Save s;
    const size_t n = data.size();
    std::string ext = name.size() >= 4 ? name.substr(name.size() - 4) : "";
    for (char& c : ext) c = char(c >= 'A' && c <= 'Z' ? c + 32 : c);
    if (ext == ".gcs" || ext == ".sav")
        return "This is a " + ext + " save (another save tool's format): export it as .gci from Dolphin's Memory Card "
               "Manager, or import the memory card it is on (.raw).";
    // a .gci: the entry and whole blocks; a raw card: whole blocks (the two sizes never meet: 0x40 apart mod 8 KiB)
    if (n >= kDentry && (n - kDentry) % kBlock == 0) {
        s.kind = "gci";
        std::string why = check_gci(data, &s);
        if (!why.empty()) return why;
        if (out) *out = std::move(s);
        return "";
    }
    if (n < 4 * kMbit || n % kBlock) {
        // the smallest card is 4 Mbit (59 blocks), the game's .gci 176 KiB: a .gci cut short reads as one (its entry
        // names a game); anything else is not a save at all
        if (n >= kDentry && be16(data.data() + 0x38) > 0 && printable(data.data(), 4).size() == 4) {
            if (std::string why = identity(data.data()); !why.empty()) return why;
            return check_gci(data, nullptr);
        }
        return "This is not a GameCube save (.gci) or memory card image (.raw): " + std::to_string(n) + " bytes.";
    }
    // the raw card
    const uint8_t* c = data.data();
    const size_t blocks = n / kBlock;   // >= 64: the 5 system blocks are there
    const uint16_t size_mb = be16(c + 0x22);
    if (!sums_ok(c, 0x1FC, c + 0x1FC)) return "The memory card image is damaged: its header's checksum fails.";
    if (size_t(size_mb) * kMbit != n || size_mb > 128)   // 128 Mbit (2043 blocks): the largest card, its BAT's reach
        return "The memory card image is damaged or cut short: its header says " + std::to_string(size_mb) +
               " Mbit, the file is " + std::to_string(n) + " bytes.";
    const uint8_t* dirs[2] = {c + kBlock, c + 2 * kBlock};
    const uint8_t* bats[2] = {c + 3 * kBlock, c + 4 * kBlock};
    const bool dir_ok[2] = {sums_ok(dirs[0], 0x1FFC, dirs[0] + 0x1FFC), sums_ok(dirs[1], 0x1FFC, dirs[1] + 0x1FFC)};
    const bool bat_ok[2] = {sums_ok(bats[0] + 4, kBlock - 4, bats[0]), sums_ok(bats[1] + 4, kBlock - 4, bats[1])};
    if (!dir_ok[0] && !dir_ok[1]) return "The memory card image is damaged: both copies of its directory fail their checksum.";
    if (!bat_ok[0] && !bat_ok[1]) return "The memory card image is damaged: both copies of its block table fail their checksum.";
    // the active copy: the valid one, of two the higher update counter (card.py parse: the first on a tie)
    auto pick = [](const uint8_t* const* p, const bool* ok, size_t counter_at) {
        if (!ok[1]) return p[0];
        if (!ok[0]) return p[1];
        return int16_t(be16(p[0] + counter_at)) >= int16_t(be16(p[1] + counter_at)) ? p[0] : p[1];
    };
    const uint8_t* dir = pick(dirs, dir_ok, 0x1FFA);
    const uint8_t* bat = pick(bats, bat_ok, 4);
    const uint8_t* mine = nullptr;
    std::string other_release;
    int files = 0;
    for (int i = 0; i < kDirEntries; ++i) {
        const uint8_t* e = dir + i * kDentry;
        if (be32(e) == 0xFFFFFFFFu) continue;
        ++files;
        const std::string why = identity(e);
        if (why.empty()) mine = e;
        else if (other_release.empty() && printable(e + 8, 32) == "FFCC" && printable(e, 3) == "GCC") other_release = why;
    }
    if (!mine) {
        if (!other_release.empty()) return other_release;
        return "This memory card holds no Final Fantasy Crystal Chronicles (USA) save (" + std::to_string(files) +
               (files == 1 ? " other file)." : " other files).");
    }
    // the file's blocks through the BAT (card.py extract): the entry as the directory holds it, then each block
    const uint16_t first = be16(mine + 0x36), count = be16(mine + 0x38);
    Bytes gci(mine, mine + kDentry);
    uint16_t b = first;
    for (uint16_t k = 0; k < count; ++k) {
        if (b < kFst || b >= blocks)
            return "The memory card image is damaged: the save's block chain leaves the card (block " + std::to_string(b) + ").";
        gci.insert(gci.end(), c + size_t(b) * kBlock, c + size_t(b + 1) * kBlock);
        b = be16(bat + 10 + 2 * (b - kFst));
    }
    s.kind = "raw";
    s.other_files = files - 1;
    std::string why = check_gci(gci, &s);
    if (!why.empty()) return why;
    if (out) *out = std::move(s);
    return "";
}

std::string card_dir(const std::string& user_dir) { return user_dir + "/USA/Card A"; }

std::string when(uint32_t modified) {
    // days since 2000-01-01 to a civil date (the proleptic Gregorian calendar; H. Hinnant's civil_from_days)
    const long long days = modified / 86400 + 10957;   // 1970-01-01 .. 2000-01-01
    const unsigned secs = modified % 86400;
    const long long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = unsigned(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    const long long y = (long long)yoe + era * 400 + (m <= 2);
    return std::to_string(y) + "-" + two(int(m)) + "-" + two(int(d)) + " " + two(int(secs / 3600)) + ":" +
           two(int(secs / 60 % 60));
}

std::string describe(const Save& s) {
    return "last saved " + when(s.modified) + ", " + std::to_string(s.saves) + (s.saves == 1 ? " save" : " saves");
}

std::string backup_name(const std::string& stamp) { return std::string(kFileName) + "." + stamp + ".bak"; }

}  // namespace ffcc::saveimport
