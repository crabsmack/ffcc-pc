// port/online/discfile.cpp: see discfile.h
#include "discfile.h"

#include "../compat/linux/android_app.h"

#include <stdio.h>
#include <string.h>

namespace ffcc::discfile {

namespace {

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

bool read_at(FILE* f, uint32_t at, uint32_t n, std::vector<uint8_t>* out) {
    out->assign(n, 0);
#ifdef _WIN32
    if (_fseeki64(f, (long long)at, SEEK_SET)) return false;
#else
    if (fseeko(f, (off_t)at, SEEK_SET)) return false;
#endif
    return fread(out->data(), 1, n, f) == n;
}

// a file of the disc's root folders by its path, in its file table
bool find(const std::vector<uint8_t>& fst, const char* path, uint32_t* at, uint32_t* size) {
    if (fst.size() < 12) return false;
    const uint32_t n = be32(&fst[8]);
    if (n > fst.size() / 12) return false;
    const char* names = (const char*)&fst[n * 12];
    const size_t names_len = fst.size() - n * 12;
    uint32_t i = 1, end = n;
    while (i < end) {
        const uint8_t* e = &fst[i * 12];
        const uint32_t name = be32(e) & 0xFFFFFF, last = be32(e + 8);
        const char* slash = strchr(path, '/');
        const size_t len = slash ? size_t(slash - path) : strlen(path);
        const bool here = name < names_len && len < names_len - name && !strncmp(names + name, path, len) && !names[name + len];
        if (here && (e[0] != 0) == (slash != nullptr)) {
            if (!slash) {
                *at = be32(e + 4), *size = last;
                return true;
            }
            path = slash + 1, end = last < end ? last : end, ++i;
        } else {
            i = e[0] && last > i ? last : i + 1;   // over a folder's files
        }
    }
    return false;
}

}  // namespace

bool read(const char* disc, const char* path, std::vector<uint8_t>* out, uint32_t most) {
    FILE* f = !disc || !*disc ? nullptr : ffcc::droid::picked(disc) ? ffcc::droid::open_picked(disc) : fopen(disc, "rb");
    if (!f) return false;
    std::vector<uint8_t> head, fst;
    uint32_t at = 0, size = 0;
    const bool got = read_at(f, 0x424, 8, &head) && be32(&head[4]) >= 12 && be32(&head[4]) < 4u << 20 &&
                     read_at(f, be32(&head[0]), be32(&head[4]), &fst) && find(fst, path, &at, &size) &&
                     size < most && read_at(f, at, size, out);
    fclose(f);
    return got;
}

}  // namespace ffcc::discfile
