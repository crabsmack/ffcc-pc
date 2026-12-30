// port/p6/savefile.cpp: the game's save file outside the game (savefile.h has the design).
#define _CRT_SECURE_NO_WARNINGS
#include "savefile.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "../dm/save_codec.h"
#include "../plat.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace ffcc::savefile {

uint64_t fnv64(const uint8_t* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

std::string hex64(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", (unsigned long long)v);
    return b;
}

bool read_file(const std::string& path, Bytes& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    out.resize(n > 0 ? size_t(n) : 0);
    const bool ok = n >= 0 && std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

bool write_file_atomic(const std::string& path, const Bytes& b) {
    const std::string tmp = path + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(b.data(), 1, b.size(), f) == b.size();
    if (std::fclose(f) != 0 || !ok) {
        std::remove(tmp.c_str());
        return false;
    }
#ifdef _WIN32
    return MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return std::rename(tmp.c_str(), path.c_str()) == 0;
#endif
}

bool exists(const std::string& path) {
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        std::fclose(f);
        return true;
    }
    return false;
}

void make_dirs(const std::string& dir) {
    for (size_t i = 1; i <= dir.size(); ++i) {
        if (i != dir.size() && dir[i] != '/' && dir[i] != '\\') continue;
        const std::string p = dir.substr(0, i);
#ifdef _WIN32
        CreateDirectoryA(p.c_str(), nullptr);
#else
        mkdir(p.c_str(), 0755);
#endif
    }
}

// --- the card ---------------------------------------------------------------------------------------------
namespace {
constexpr size_t kBlock = 0x2000;
constexpr size_t kFst = 5;          // header, 2 directories, 2 BATs
constexpr int kDirEntries = 127;
constexpr size_t kDentry = 0x40;
uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

// the blocks of the file GCCE/FFCC in a raw image, through the active directory and BAT (*entry: its directory entry)
bool chain_of(const Bytes& img, std::vector<uint16_t>& chain, std::string* why, const uint8_t** entry = nullptr) {
    auto fail = [&](const char* w) {
        if (why) *why = w;
        return false;
    };
    if (img.size() < kFst * kBlock || img.size() % kBlock) return fail("not a raw card image");
    const uint8_t* d1 = img.data() + kBlock;
    const uint8_t* d2 = img.data() + 2 * kBlock;
    const uint8_t* dir = int16_t(be16(d1 + 0x1FFA)) >= int16_t(be16(d2 + 0x1FFA)) ? d1 : d2;
    const uint8_t* b1 = img.data() + 3 * kBlock;
    const uint8_t* b2 = img.data() + 4 * kBlock;
    const uint8_t* bat = int16_t(be16(b1 + 4)) >= int16_t(be16(b2 + 4)) ? b1 : b2;
    for (int i = 0; i < kDirEntries; ++i) {
        const uint8_t* e = dir + i * kDentry;
        if (std::memcmp(e, "GCCE", 4) || std::strncmp(reinterpret_cast<const char*>(e + 8), "FFCC", 32)) continue;
        const uint16_t first = be16(e + 0x36), count = be16(e + 0x38);
        chain.clear();
        uint16_t b = first;
        const size_t blocks = img.size() / kBlock;
        while (b >= kFst && b < blocks && chain.size() < count) {
            chain.push_back(b);
            b = be16(bat + 10 + 2 * (b - kFst));
        }
        if (chain.size() != count || count * kBlock < kFileBytes) return fail("the card's FFCC file is damaged (its BAT chain)");
        if (entry) *entry = e;
        return true;
    }
    return fail("the card holds no FFCC file");
}

void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8), p[1] = uint8_t(v); }
// CalculateMemcardChecksums (card.py checksums): the u16 big-endian sum and the sum of complements; 0xFFFF -> 0
void checksums(const uint8_t* p, size_t n, uint8_t* out) {
    uint16_t s = 0, inv = 0;
    for (size_t i = 0; i + 1 < n; i += 2) {
        const uint16_t w = uint16_t(p[i] << 8 | p[i + 1]);
        s = uint16_t(s + w);
        inv = uint16_t(inv + (w ^ 0xFFFF));
    }
    put16(out, s == 0xFFFF ? 0 : s);
    put16(out + 2, inv == 0xFFFF ? 0 : inv);
}
constexpr int kSizeMb = 0x80;                                          // 2043 blocks
constexpr size_t kBlocks = size_t(kSizeMb) * (1024 * 1024) / (kBlock * 8);
// card.py dir_block: no entries but `e` (if any), the counter, the checksums
void dir_block(uint8_t* p, const uint8_t* e, int16_t counter) {
    std::memset(p, 0xFF, kBlock);
    if (e) std::memcpy(p, e, kDentry);
    put16(p + 0x1FFA, uint16_t(counter));
    checksums(p, 0x1FFC, p + 0x1FFC);
}
// card.py bat_block: the counter, free blocks, the last allocated, the map (from `map`, kBlocks - kFst entries)
void bat_block(uint8_t* p, const std::vector<uint16_t>& map, uint16_t free, uint16_t last, int16_t counter) {
    std::memset(p, 0, kBlock);
    put16(p + 4, uint16_t(counter));
    put16(p + 6, free);
    put16(p + 8, last);
    for (size_t i = 0; i < map.size(); ++i) put16(p + 10 + 2 * i, map[i]);
    checksums(p + 4, kBlock - 4, p);
}
}  // namespace

Bytes blank_card() {
    Bytes c(kBlocks * kBlock, 0);
    uint8_t* h = c.data();   // block 0, the header (card.py header_block(0))
    std::memset(h, 0xFF, kBlock);
    uint64_t r = 0;   // format time 0, flash id zeros
    for (int i = 0; i < 12; ++i) {
        r = ((r * 0x41C64E6Dull + 0x3039ull) & 0xFFFFFFFFFFFFFFFFull) >> 16;
        h[i] = uint8_t(r);
        r = (((r * 0x41C64E6Dull + 0x3039ull) & 0xFFFFFFFFFFFFFFFFull) >> 16) & 0x7FFF;
    }
    std::memset(h + 12, 0, 0x22 - 12);   // format time (8), SRAM bias, language, ? (4 each), device id (2)
    put16(h + 0x22, uint16_t(kSizeMb));  // size in Mbit
    put16(h + 0x24, 0);                  // encoding (ANSI)
    checksums(h, 0x1FC, h + 0x1FC);
    const std::vector<uint16_t> map(kBlocks - kFst, 0);
    for (int d = 1; d <= 2; ++d) dir_block(c.data() + d * kBlock, nullptr, 0);   // the directory and its backup
    for (int b = 3; b <= 4; ++b) bat_block(c.data() + b * kBlock, map, uint16_t(kBlocks - kFst), 4, 0);   // the BATs
    return c;
}

bool card_from_gci(const Bytes* gci, Bytes& img, std::string* why) {
    auto fail = [&](const char* w) {
        if (why) *why = w;
        return false;
    };
    img = blank_card();
    if (!gci) return true;
    if (gci->size() < kDentry) return fail("the .gci is cut short");
    const uint8_t* g = gci->data();
    const uint16_t count = be16(g + 0x38);
    if (count == 0 || gci->size() != kDentry + size_t(count) * kBlock) return fail("the .gci's size disagrees with its entry");
    if (count > kBlocks - kFst) return fail("the .gci is larger than a card");
    // card.py build([gci]) on the blank card: the first free block after the last allocated (4) is 5, the file's
    // blocks follow in order, the copy that is not active (directory 2, BAT 2: index 1) becomes the new state
    uint8_t e[kDentry];
    std::memcpy(e, g, kDentry);
    put16(e + 0x36, uint16_t(kFst));   // the first block; the copy counter (0x35) kept (see savefile.h)
    std::vector<uint16_t> map(kBlocks - kFst, 0);
    for (uint16_t i = 0; i < count; ++i) {
        const size_t blk = kFst + i;
        std::memcpy(img.data() + blk * kBlock, g + kDentry + size_t(i) * kBlock, kBlock);
        map[blk - kFst] = i + 1 == count ? 0xFFFF : uint16_t(blk + 1);
    }
    dir_block(img.data() + 2 * kBlock, e, 1);
    bat_block(img.data() + 4 * kBlock, map, uint16_t(kBlocks - kFst - count), uint16_t(kFst + count - 1), 1);
    return true;
}

bool gci_from_card(const Bytes& img, Bytes& gci, std::string* why) {
    std::vector<uint16_t> chain;
    const uint8_t* e = nullptr;
    if (!chain_of(img, chain, why, &e)) return false;
    gci.assign(e, e + kDentry);
    for (uint16_t b : chain) gci.insert(gci.end(), img.begin() + b * kBlock, img.begin() + (b + 1) * kBlock);
    return true;
}

bool is_gci(const Bytes& img) { return img.size() >= kGciHeader + kFileBytes && !std::memcmp(img.data(), "GCCE", 4); }

bool get_ffcc(const Bytes& img, Bytes& file, std::string* why) {
    if (is_gci(img)) {
        file.assign(img.begin() + kGciHeader, img.begin() + kGciHeader + kFileBytes);
        return true;
    }
    std::vector<uint16_t> chain;
    if (!chain_of(img, chain, why)) return false;
    file.clear();
    file.reserve(chain.size() * kBlock);
    for (uint16_t b : chain) file.insert(file.end(), img.begin() + b * kBlock, img.begin() + (b + 1) * kBlock);
    file.resize(kFileBytes);
    return true;
}

bool put_ffcc(Bytes& img, const Bytes& file, std::string* why) {
    if (file.size() != kFileBytes) {
        if (why) *why = "not an FFCC file";
        return false;
    }
    if (is_gci(img)) {
        std::memcpy(img.data() + kGciHeader, file.data(), kFileBytes);
        return true;
    }
    std::vector<uint16_t> chain;
    if (!chain_of(img, chain, why)) return false;
    for (size_t i = 0; i * kBlock < kFileBytes; ++i)
        std::memcpy(img.data() + chain[i] * kBlock, file.data() + i * kBlock, std::min(kBlock, kFileBytes - i * kBlock));
    return true;
}

// --- one save -----------------------------------------------------------------------------------------------
Bytes slot_bytes(const Bytes& file, int n) {
    const size_t at = 0x4000 + size_t(n) * kSlotBytes;
    return Bytes(file.begin() + at, file.begin() + at + kSlotBytes);
}
void set_slot(Bytes& file, int n, const Bytes& enc) {
    std::memcpy(file.data() + 0x4000 + size_t(n) * kSlotBytes, enc.data(), kSlotBytes);
}

bool is_save(const Bytes& dat) { return dat.size() >= kDatBytes && !std::memcmp(dat.data() + 4, "FFCC", 4); }

bool decode(const Bytes& enc, Bytes& dat) {
    dat = enc;
    if (dat.size() != kSlotBytes || std::memcmp(dat.data() + 4, "FFCC", 4)) return false;
    port_save_decode(dat.data(), dat.size());
    return true;
}

Bytes encode(const Bytes& dat) {
    Bytes b = dat;
    port_save_encode(b.data(), b.size());
    return b;
}

uint32_t crc(const Bytes& dat) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i << 24;
            for (int k = 0; k < 8; ++k) c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : c << 1;
            table[i] = c;
        }
        init = true;
    }
    const uint8_t* be = port_save_be_image(dat.data());   // CalcCrc's bytes: 0..0x1B, 0x20..0x8BCF
    uint32_t c = 0xFFFFFFFFu;
    auto run = [&](size_t a, size_t b) {
        for (size_t i = a; i < b; ++i) c = (c << 8) ^ table[((c >> 24) ^ be[i]) & 0xFF];
    };
    run(0, 0x1C);
    run(0x20, kDatBytes);
    return ~c;
}
bool crc_ok(const Bytes& dat) { return crc(dat) == get<uint32_t>(dat, sd::crc); }
void fix_crc(Bytes& dat, uint32_t random) {
    put<uint32_t>(dat, sd::random, random);
    put<uint32_t>(dat, sd::crc, crc(dat));
}

bool member_exists(const Bytes& dat, int m) { return get<int32_t>(dat, member(m) + cd::exists) != 0; }
std::string member_name(const Bytes& dat, int m) {
    const char* p = reinterpret_cast<const char*>(dat.data() + member(m) + cd::name);
    return std::string(p, strnlen(p, 16));
}
uint64_t save_time(const Bytes& dat) { return get<uint64_t>(dat, sd::save_time); }

int newest_save(const Bytes& file) {
    int best = -1;
    uint64_t t = 0;
    for (int n = 0; n < kSaves; ++n) {
        Bytes d;
        if (!decode(slot_bytes(file, n), d)) continue;
        if (best < 0 || save_time(d) > t) best = n, t = save_time(d);
    }
    return best;
}

// --- the visit ----------------------------------------------------------------------------------------------
namespace {
bool item_empty(int16_t id) { return id <= 0; }   // SortBeforeReturnWorldMap's test (gobjwork.cpp:2419-2501)
bool item_temp(int16_t id) { return id >= 0x100 && id <= 0x124; }   // dungeon-only: deleted before the map
}  // namespace

std::string check_member(const Bytes& dat, int m) {
    const size_t c = member(m);
    char b[160];
    for (int i = 0; i < kItems; ++i) {
        const int16_t id = get<int16_t>(dat, c + cd::items + 2 * i);
        if (id < -1 || id > 0x7FF) {
            std::snprintf(b, sizeof b, "item slot %d holds id %d (outside the game's item table)", i, id);
            return b;
        }
    }
    for (int e = 0; e < 4; ++e) {
        const int16_t s = get<int16_t>(dat, c + cd::equip + 2 * e);
        if (s == -1) continue;
        if (s < 0 || s >= kItems || item_empty(get<int16_t>(dat, c + cd::items + 2 * s))) {
            std::snprintf(b, sizeof b, "equipment %d points at slot %d, which holds no item", e, s);
            return b;
        }
    }
    const int32_t gil = get<int32_t>(dat, c + cd::gil);
    if (gil < 0 || gil > kGilMax) {
        std::snprintf(b, sizeof b, "gil %d outside 0..%d", gil, kGilMax);
        return b;
    }
    const int32_t lc = get<int32_t>(dat, c + cd::letter_count);
    if (lc < 0 || lc > kLetters) {
        std::snprintf(b, sizeof b, "letter count %d outside 0..%d", lc, kLetters);
        return b;
    }
    return "";
}

std::string check_visit(const Bytes& host, const Bytes& guest, int gm, int* free_slot) {
    if (!is_save(host) || !crc_ok(host)) return "the host's village save fails the game's CRC";
    if (!is_save(guest) || !crc_ok(guest)) return "the visitor's save fails the game's CRC";
    if (!host[sd::mc_has_serial]) return "the host's village has never been saved (the game's rule: save once first)";
    if (gm < 0 || gm >= kMembers || !member_exists(guest, gm)) return "the visitor's save has no such member";
    const size_t g = member(gm);
    if (!guest[g + cd::has_id]) return "that member was never saved since it was made (the game's rule)";
    if (guest[g + cd::is_away]) return "that member is away visiting another village on the console";
    if (guest[g + cd::is_guest]) return "that member is itself a guest in the visitor's save";
    if (get<uint64_t>(host, sd::mc_serial) == get<uint64_t>(guest, sd::mc_serial) &&
        get<uint32_t>(host, sd::mc_random) == get<uint32_t>(guest, sd::mc_random))
        return "the visitor's save is a copy of the host's (the same data: the game refuses it)";
    const uint32_t id = get<uint32_t>(guest, g + cd::char_id);
    int slot = -1;
    for (int m = 0; m < kMembers; ++m) {
        const size_t h = member(m);
        if (!member_exists(host, m)) {
            if (slot < 0) slot = m;
            continue;
        }
        if (host[h + cd::is_guest] && get<uint32_t>(host, h + cd::char_id) == id &&
            get<uint64_t>(host, h + cd::origin_serial) == get<uint64_t>(guest, sd::mc_serial) &&
            get<uint32_t>(host, h + cd::origin_random) == get<uint32_t>(guest, sd::mc_random))
            return "the host's village already holds this member as a guest";
    }
    if (slot < 0) return "the host's village has 8 members: no room for a guest (the game's limit)";
    if (std::string w = check_member(guest, gm); !w.empty()) return "the visitor's member: " + w;
    if (free_slot) *free_slot = slot;
    return "";
}

void bonds_get(const Bytes& dat, int m, uint8_t* out) {
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j < 8; ++j) out[i * 8 + j] = dat[link_at(m, i, m, j)];
}
void bonds_put(Bytes& dat, int m, const uint8_t* in) {
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j < 8; ++j) dat[link_at(m, i, m, j)] = in[i * 8 + j];
}

void visit_out(Bytes& host, int slot, const Bytes& guest, int gm, uint32_t random, bool family) {
    const size_t d = member(slot), s = member(gm);
    std::memset(host.data() + d, 0, kChar);
    auto cp = [&](size_t off, size_t n) { std::memcpy(host.data() + d + off, guest.data() + s + off, n); };
    cp(0x00, 2 * 8);     // m_id, params, max HP, HP, strength, magic, defense
    cp(0x10, 2);         // m_unknown010
    cp(0x12, 0x12);      // the food likes and m_unknown022
    cp(0x24, 4);         // m_unknown024, m_unknown026
    cp(0x2A, 2 * 5);     // m_unknown02A, progress, tribe, gender, look
    cp(cd::equip, 8);
    cp(cd::artifacts, 12);
    cp(0xE8, 4);         // the GBA caravan id
    cp(cd::name, 16);
    cp(cd::exists, 4);
    cp(cd::evt_flags, 256);
    cp(cd::evt_words, 512);
    cp(0x8B8, 4);        // m_unknown8B8
    cp(cd::job, 4);
    cp(cd::has_id, 1);
    cp(cd::char_id, 4);
    put<uint64_t>(host, d + cd::origin_serial, get<uint64_t>(guest, sd::mc_serial));
    put<uint32_t>(host, d + cd::origin_random, get<uint32_t>(guest, sd::mc_random));
    if (family) {
        uint8_t b[kBondBlock];
        bonds_get(guest, gm, b);
        bonds_put(host, slot, b);
    } else {
        for (int i = 0; i < 8; ++i)
            for (int j = 0; j < 8; ++j) host[link_at(slot, i, slot, j)] = (i == 0 && j == 0) ? 0x32 : 0;
    }
    std::memset(host.data() + d + cd::cmd_ref, 0xFF, 16);
    std::memset(host.data() + d + cd::cmd_extra, 0, 16);
    std::memset(host.data() + d + cd::items, 0xFF, 2 * kItems);
    uint16_t count = 0;
    for (int e = 0; e < 4; ++e) {
        const int16_t is = get<int16_t>(host, d + cd::equip + 2 * e);
        if (is >= 0 && is < kItems) {
            put<int16_t>(host, d + cd::items + 2 * is, get<int16_t>(guest, s + cd::items + 2 * is));
            ++count;
        }
    }
    put<uint16_t>(host, d + cd::item_count, count);
    host[d + cd::is_guest] = 1;
    put<int16_t>(host, d + cd::evt_words + 2 * 5, 3);
    fix_crc(host, random);
}

void strip_guest(Bytes& host, int slot, uint32_t random) {
    for (int i = 0; i < 8; ++i)
        for (int j = 0; j < 8; ++j) host[link_at(slot, i, slot, j)] = 0;
    std::memset(host.data() + member(slot), 0, kChar);
    fix_crc(host, random);
}

bool is_away(const Bytes& dat, int m) { return dat[member(m) + cd::is_away] != 0; }

int mark_away(Bytes& dat, int m, uint32_t random) {
    dat[member(m) + cd::is_away] = 1;
    int cleared = 0;
    for (int i = 0; i < 4; ++i) {   // McCtrl::ChkParty
        const int32_t p = get<int32_t>(dat, sd::party + 4 * size_t(i));
        if (p == m) put<int32_t>(dat, sd::party + 4 * size_t(i), -1), ++cleared;
    }
    fix_crc(dat, random);
    return cleared;
}

std::string ReturnReport::text() const {
    char b[400];
    std::snprintf(b, sizeof b,
                  "artifacts +%u, gil %+lld, items +%d -%d (%d not carried: no free slot), letters +%d (%d oldest dropped "
                  "at 100), equipment %d, event flags %d, event words %d, food likes %d, family bonds %d",
                  artifacts_added, (long long)gil_added, items_added, items_removed, items_dropped, letters_added,
                  letters_dropped, equipment_set, flags_changed, words_changed, food_changed, bonds_changed);
    return b;
}

// The return. The home record H (in home_dat) never left; v0 is what went out
// (visit_out's copy: H's equipment and equipped items, no gil, no letters) and v1 what the visited
// village's last confirmed save holds. What the visit changed (v1 against v0) is applied to H:
// - artifacts: H |= v1 (the game's own return, memorycard.cpp:1940; max HP follows on load, :1389);
// - gil: H += v1 - v0 (v0 = 0), clamped to the game's 0..99,999,999;
// - items: an equipped item that left v1's slot (sold, replaced) leaves H's slot (when H still holds it
//   there); every item v1 gained (not a dungeon-only one) is put in H at the same slot when free, else the
//   first free slot, equipped ones first; with no free slot it is not carried (the overflow rule);
// - equipment: v1's four, mapped to where the items sit in H;
// - the command list: H's, a reference to a slot that was emptied cleared (as SortBeforeReturnWorldMap does);
// - letters: v1's (received during the visit, newest first) before H's, the oldest beyond 100 dropped:
//   CCaravanWork::AddLetter's own rule (gobjwork.cpp:359-387);
// - the member's event flags and words and food likes: each one v1 changed from v0 is set in H (a
//   three-way merge: what changed at home meanwhile stays), but word 5, the visit state, which gets the
//   game's 0x0C as on its return (memorycard.cpp:1953);
// - the family bonds (b0/b1, when they went along: visit_out's `family`): each byte the visit changed;
// - not carried: HP and the stats (recomputed by the game on load from the artifacts and equipment,
//   gobjwork.cpp:1758-1835).
ReturnReport visit_return(Bytes& home, int hm, const uint8_t* v0, const uint8_t* v1, const uint8_t* b0, const uint8_t* b1) {
    ReturnReport r;
    if (b0 && b1) {
        uint8_t h[kBondBlock];
        bonds_get(home, hm, h);
        for (size_t i = 0; i < kBondBlock; ++i)
            if (b0[i] != b1[i]) h[i] = b1[i], ++r.bonds_changed;
        bonds_put(home, hm, h);
    }
    const size_t h = member(hm);
    auto H = [&](size_t off) { return home.data() + h + off; };
    auto i16 = [](const uint8_t* rec, size_t off) {
        int16_t v;
        std::memcpy(&v, rec + off, 2);
        return v;
    };
    auto i32 = [](const uint8_t* rec, size_t off) {
        int32_t v;
        std::memcpy(&v, rec + off, 4);
        return v;
    };
    // artifacts
    for (int w = 0; w < 3; ++w) {
        uint32_t a, b;
        std::memcpy(&a, H(cd::artifacts + 4 * w), 4);
        std::memcpy(&b, v1 + cd::artifacts + 4 * w, 4);
        r.artifacts_added += uint32_t(__builtin_popcount(b & ~a));
        a |= b;
        std::memcpy(H(cd::artifacts + 4 * w), &a, 4);
    }
    // gil
    {
        const int64_t delta = int64_t(i32(v1, cd::gil)) - i32(v0, cd::gil);
        int64_t g = int64_t(i32(home.data() + h, cd::gil)) + delta;
        g = std::max<int64_t>(0, std::min<int64_t>(kGilMax, g));
        r.gil_added = g - i32(home.data() + h, cd::gil);
        put<int32_t>(home, h + cd::gil, int32_t(g));
    }
    // items
    int map[kItems];   // v1's slot -> H's slot (-1: not in H)
    std::fill(map, map + kItems, -1);
    auto hitem = [&](int s) { return get<int16_t>(home, h + cd::items + 2 * s); };
    auto set_hitem = [&](int s, int16_t id) { put<int16_t>(home, h + cd::items + 2 * s, id); };
    bool emptied[kItems] = {};
    for (int s = 0; s < kItems; ++s) {
        const int16_t a = i16(v0, cd::items + 2 * s), b = i16(v1, cd::items + 2 * s);
        if (item_empty(a)) continue;
        if (a == b) {
            if (hitem(s) == a) map[s] = s;
            continue;
        }
        if (hitem(s) == a) {   // left the visiting copy: leaves home too
            set_hitem(s, -1);
            emptied[s] = true;
            ++r.items_removed;
        }
    }
    std::vector<int> gained;
    bool equipped1[kItems] = {};
    for (int e = 0; e < 4; ++e) {
        const int16_t s = i16(v1, cd::equip + 2 * e);
        if (s >= 0 && s < kItems) equipped1[s] = true;
    }
    for (int pass = 0; pass < 2; ++pass)   // equipped first
        for (int s = 0; s < kItems; ++s) {
            const int16_t a = i16(v0, cd::items + 2 * s), b = i16(v1, cd::items + 2 * s);
            if (item_empty(b) || item_temp(b) || a == b || equipped1[s] != (pass == 0)) continue;
            gained.push_back(s);
        }
    for (int s : gained) {
        const int16_t id = i16(v1, cd::items + 2 * s);
        int at = item_empty(hitem(s)) ? s : -1;
        for (int k = 0; at < 0 && k < kItems; ++k)
            if (item_empty(hitem(k))) at = k;
        if (at < 0) {
            ++r.items_dropped;
            r.dropped_ids.push_back(id);
            continue;
        }
        set_hitem(at, id);
        emptied[at] = false;
        map[s] = at;
        ++r.items_added;
    }
    for (int e = 0; e < 4; ++e) {
        const int16_t s = i16(v1, cd::equip + 2 * e);
        const int16_t to = (s >= 0 && s < kItems) ? int16_t(map[s]) : int16_t(-1);
        if (get<int16_t>(home, h + cd::equip + 2 * e) != to) ++r.equipment_set;
        put<int16_t>(home, h + cd::equip + 2 * e, to);
    }
    for (int k = 2; k < 8; ++k) {   // H's command list: references to emptied slots cleared
        const int16_t ref = get<int16_t>(home, h + cd::cmd_ref + 2 * k);
        if (ref >= 0 && ref < kItems && item_empty(hitem(ref))) {
            put<int16_t>(home, h + cd::cmd_ref + 2 * k, -1);
            put<int16_t>(home, h + cd::cmd_extra + 2 * k, 0);
        }
    }
    uint16_t count = 0;
    for (int s = 0; s < kItems; ++s) count += item_empty(hitem(s)) ? 0 : 1;
    put<uint16_t>(home, h + cd::item_count, count);
    // letters
    {
        const int n1 = std::max(0, std::min(kLetters, i32(v1, cd::letter_count) - std::max(0, i32(v0, cd::letter_count))));
        const int nh = std::max(0, std::min(kLetters, i32(home.data() + h, cd::letter_count)));
        if (n1 > 0) {
            Bytes merged(size_t(kLetters) * cd::letter_bytes, 0);
            std::memcpy(merged.data(), v1 + cd::letters, size_t(n1) * cd::letter_bytes);
            const int keep = std::min(nh, kLetters - n1);
            std::memcpy(merged.data() + size_t(n1) * cd::letter_bytes, H(cd::letters), size_t(keep) * cd::letter_bytes);
            std::memcpy(H(cd::letters), merged.data(), merged.size());
            put<int32_t>(home, h + cd::letter_count, n1 + keep);
            r.letters_added = n1;
            r.letters_dropped = nh - keep;
        }
    }
    // event flags, words, food likes: what the visit changed
    for (size_t i = 0; i < 256; ++i) {
        const uint8_t a = v0[cd::evt_flags + i], b = v1[cd::evt_flags + i];
        if (a == b) continue;
        uint8_t& x = *H(cd::evt_flags + i);
        const uint8_t changed = uint8_t(a ^ b);
        r.flags_changed += __builtin_popcount(changed);
        x = uint8_t((x & ~changed) | (b & changed));
    }
    for (int i = 0; i < 256; ++i) {
        if (i == 5) continue;
        const int16_t a = i16(v0, cd::evt_words + 2 * i), b = i16(v1, cd::evt_words + 2 * i);
        if (a == b) continue;
        put<int16_t>(home, h + cd::evt_words + 2 * i, b);
        ++r.words_changed;
    }
    put<int16_t>(home, h + cd::evt_words + 2 * 5, 0x0C);
    home[h + cd::is_away] = 0;   // the game's return (memorycard.cpp:1950); set only by a long visit (mark_away)
    for (size_t i = 0; i < 0x12; i += 2) {
        const int16_t a = i16(v0, cd::food_block + i), b = i16(v1, cd::food_block + i);
        if (a == b) continue;
        put<int16_t>(home, h + cd::food_block + i, b);
        ++r.food_changed;
    }
    return r;
}

}  // namespace ffcc::savefile
