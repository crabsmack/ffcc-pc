// tools/android/native/nod_iso.cpp: a stand-in for nod (Aurora's disc library, Rust) in the Android build, until a nod for
// aarch64-linux-android is on the machine: the nine calls Aurora makes, for a plain GameCube image
// (ISO/GCM) only. Written from nod.h's documentation; none of nod's code. Not for a release: players' compressed images need nod.
#include <nod.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

struct NodHandle {
    struct Disc {
        NodDiscStream s{};
        std::mutex m;
        int refs = 1;
        uint8_t boot[0x440] = {};
        std::vector<uint8_t> fst, dol;
        bool read(uint64_t at, void* out, size_t n) {
            std::lock_guard<std::mutex> g(m);
            return s.read_at(s.user_data, at, out, n) == int64_t(n);
        }
    }* d = nullptr;
    uint64_t base = 0, size = 0, pos = 0;
};

namespace {
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
NodHandle* open_on(NodHandle::Disc* d, uint64_t base, uint64_t size) {
    {
        std::lock_guard<std::mutex> g(d->m);
        ++d->refs;
    }
    auto* h = new NodHandle;
    h->d = d;
    h->base = base;
    h->size = size;
    return h;
}
}  // namespace

extern "C" {
NodResult nod_disc_open_stream(const NodDiscStream* stream, const NodDiscOptions*, NodHandle** out) {
    *out = nullptr;
    auto* d = new NodHandle::Disc;
    d->s = *stream;
    const auto fail = [&](NodResult r) {
        d->s.close(d->s.user_data);
        delete d;
        return r;
    };
    if (!d->read(0, d->boot, sizeof d->boot)) return fail(NOD_RESULT_ERR_IO);
    if (be32(d->boot + 0x1C) != 0xC2339F3Du) return fail(NOD_RESULT_ERR_FORMAT);   // a GameCube disc's magic number
    const uint32_t dol = be32(d->boot + 0x420), fst = be32(d->boot + 0x424), fst_n = be32(d->boot + 0x428);
    if (fst_n < 12 || fst_n > (16u << 20)) return fail(NOD_RESULT_ERR_FORMAT);
    d->fst.resize(fst_n);
    uint8_t h[0x100];
    if (!d->read(fst, d->fst.data(), fst_n) || !d->read(dol, h, sizeof h)) return fail(NOD_RESULT_ERR_IO);
    uint32_t end = sizeof h;   // the DOL's length: the furthest of its 18 sections
    for (int i = 0; i < 18; ++i) end = std::max(end, be32(h + i * 4) + be32(h + 0x90 + i * 4));
    if (end > (32u << 20)) return fail(NOD_RESULT_ERR_FORMAT);
    d->dol.resize(end);
    if (!d->read(dol, d->dol.data(), end)) return fail(NOD_RESULT_ERR_IO);
    auto* o = new NodHandle;
    o->d = d;
    o->size = uint64_t(d->s.stream_len(d->s.user_data));
    *out = o;
    return NOD_RESULT_OK;
}
NodResult nod_disc_open_partition_kind(NodHandle* disc, uint32_t kind, const NodPartitionOptions*, NodHandle** out) {
    if (!disc) return NOD_RESULT_ERR_INVALID_HANDLE;
    if (kind != NOD_PARTITION_KIND_DATA) return NOD_RESULT_ERR_NOT_FOUND;
    *out = open_on(disc->d, 0, disc->size);
    return NOD_RESULT_OK;
}
NodResult nod_disc_header(const NodHandle* disc, NodDiscHeader* out) {
    if (!disc) return NOD_RESULT_ERR_INVALID_HANDLE;
    static_assert(sizeof *out <= 0x440);
    std::memcpy(out, disc->d->boot, sizeof *out);
    return NOD_RESULT_OK;
}
NodResult nod_partition_meta(const NodHandle* p, NodPartitionMeta* out) {
    if (!p) return NOD_RESULT_ERR_INVALID_HANDLE;
    *out = {};
    out->raw_boot = {p->d->boot, sizeof p->d->boot};
    out->raw_dol = {p->d->dol.data(), p->d->dol.size()};
    out->raw_fst = {p->d->fst.data(), p->d->fst.size()};
    return NOD_RESULT_OK;
}
NodResult nod_partition_open_file(NodHandle* p, uint32_t index, NodHandle** out) {
    if (!p) return NOD_RESULT_ERR_INVALID_HANDLE;
    const auto& f = p->d->fst;
    if (index == 0 || index >= be32(f.data() + 8) || size_t(index) * 12 + 12 > f.size() || f[index * 12]) return NOD_RESULT_ERR_NOT_FOUND;
    *out = open_on(p->d, be32(&f[index * 12 + 4]), be32(&f[index * 12 + 8]));
    return NOD_RESULT_OK;
}
void nod_partition_iterate_fst(const NodHandle* p, NodFstCallback cb, void* user) {
    if (!p) return;
    const auto& f = p->d->fst;
    const uint32_t n = be32(f.data() + 8);
    const size_t names = size_t(n) * 12;
    for (uint32_t i = 1; i < n && names <= f.size();) {
        const uint8_t* e = &f[size_t(i) * 12];
        const size_t at = names + (be32(e) & 0xFFFFFF);
        const void* z = at < f.size() ? std::memchr(&f[at], 0, f.size() - at) : nullptr;
        if (!z) return;
        const uint32_t next = cb(i, e[0] ? NOD_NODE_KIND_DIRECTORY : NOD_NODE_KIND_FILE, reinterpret_cast<const char*>(&f[at]), be32(e + 8), user);
        if (next == NOD_FST_STOP || next <= i) return;
        i = next;
    }
}
int64_t nod_read(NodHandle* h, uint8_t* buf, size_t len) {
    if (!h) return -1;
    const size_t n = h->pos >= h->size ? 0 : size_t(std::min<uint64_t>(len, h->size - h->pos));
    if (n && !h->d->read(h->base + h->pos, buf, n)) return -1;
    h->pos += n;
    return int64_t(n);
}
int64_t nod_seek(NodHandle* h, int64_t offset, int32_t whence) {
    if (!h) return -1;
    const int64_t to = offset + (whence == 1 ? int64_t(h->pos) : whence == 2 ? int64_t(h->size) : 0);
    if (to < 0) return -1;
    h->pos = uint64_t(to);
    return to;
}
void nod_free(NodHandle* h) {
    if (!h) return;
    bool last;
    {
        std::lock_guard<std::mutex> g(h->d->m);
        last = --h->d->refs == 0;
    }
    if (last) {
        h->d->s.close(h->d->s.user_data);
        delete h->d;
    }
    delete h;
}
const char* nod_error_message(void) { return "tools/android/native/nod_iso.cpp: plain GameCube images only"; }
}
