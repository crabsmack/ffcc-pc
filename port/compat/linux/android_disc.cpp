// port/compat/linux/android_disc.cpp: see android_disc.h
#if defined(__ANDROID__)
#include "android_disc.h"

#include <nod.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <thread>

namespace ffcc::droid {
namespace {

int fd_of(void* p) { return int(reinterpret_cast<intptr_t>(p)); }

int64_t read_at(void* p, uint64_t at, void* out, size_t n) {
    size_t got = 0;
    while (got < n) {
        const ssize_t r = pread64(fd_of(p), static_cast<char*>(out) + got, n - got, off64_t(at + got));
        if (r < 0) return -1;
        if (!r) break;
        got += size_t(r);
    }
    return int64_t(got);
}

int64_t length(void* p) {
    struct stat64 st{};
    return fstat64(fd_of(p), &st) ? -1 : int64_t(st.st_size);
}

void done(void* p) { close(fd_of(p)); }

}  // namespace

bool compressed(int fd) {
    static constexpr unsigned char kDisc[4] = {0xC2, 0x33, 0x9F, 0x3D};
    unsigned char m[4];
    return pread64(fd, m, 4, 0x1C) == 4 && !std::equal(m, m + 4, kDisc);
}

NodHandle* open_image(int fd, bool in_order) {
    const int own = dup(fd);
    if (own < 0) return nullptr;
    const NodDiscStream s{reinterpret_cast<void*>(intptr_t(own)), read_at, length, done};
    NodDiscOptions o{};
    o.preloader_threads = in_order ? std::clamp(std::thread::hardware_concurrency(), 2u, 8u) - 1 : 0;
    NodHandle* h = nullptr;
    return nod_disc_open_stream(&s, &o, &h) == NOD_RESULT_OK ? h : nullptr;   // on a failure nod has closed the stream
}

int64_t image_read(NodHandle* h, uint64_t at, void* out, size_t n) {
    if (nod_seek(h, int64_t(at), 0) < 0) return -1;
    size_t got = 0;
    while (got < n) {
        const int64_t r = nod_read(h, static_cast<uint8_t*>(out) + got, n - got);
        if (r < 0) return -1;
        if (!r) break;
        got += size_t(r);
    }
    return int64_t(got);
}

}  // namespace ffcc::droid
#endif
