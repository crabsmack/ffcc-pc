// The `.pdt` swap at load: GameCube byte order -> host, in place, once, before
// pppInitData/pppInitPdt relocate anything (they then read native offsets), and before the part blobs
// go into the ARAM cache (CAmemCacheSet::SetData), so a page-in (GetData + pppInitPdt) never swaps.
//
// A PDTS chunk (src/partMng.cpp CPartMng::pppLoadPdt), offsets relative to its start:
//   _pppDataHead (0x20)  u32 version; u16 parts, cacheChunks, models, shapes, shapeGroups, pad;
//                        u32 offsets of the cache-chunk table, model names, shape names, shape groups
//   parts x _pppFieldParticleData (0x60, generated schema)
//   cache-chunk table    (cacheChunks + 1) x s32 offsets of the part blobs
//   model / shape names  0x20 chars each (no swap)
//   shape groups         x pppShapeGroupRaw {s16 mesh, s16 count, u32 offset} -> count x u16
// A part blob (one cache chunk; src/pppPart.cpp _pppStartPart, pppInitPdt):
//   6 x u32 header       lifeEnd, mode, offsets of: control programs, program sets, models, shapes
//   lists                s32 n + n x s32 (programs, sets); s16 n + n x s16 (models, shapes)
//   program sets from 0x18, chained by offset, ended by a set whose `next` is 0:
//     _pppProgSetDef     u32 next; u16 spawn, res; u32 flags; u8 draw bits, pad[3]; s32 start, dead,
//                        end, loop; u32 workBase; s16 sort, stages; stages x _pppCtrlTable
//     _pppCtrlTable      u32 prog (slot index); u16 stride, flags; s32 param offset; u32 offsets array
//   per stage: records of `stride` bytes from `param`, each starting with its s32 frame id, read in place
//   by the slot's program: swapped by the slot's generated schema (pdt_schema.cpp); the run ends with an
//   s32 frame id that doesn't increase (-4096 on the title's 6 files); then the stage's s32 work
//   offsets (`m_serializedDataOffsets`), up to the next region.
// Every byte is swapped at most once (a mark map); bytes no rule covers stay as they are and are
// counted by the test (tools/port/pdt_tests.py).
#include "pdt_schema.h"

#include "gc_ptr.h"

#include <string.h>

#include <algorithm>
#include <vector>

extern "C" int pdt_swap_test_skip_records = 0;

namespace {

struct Blob {
    unsigned char* p;
    unsigned size;
    std::vector<unsigned char> mark;
    PdtSwapStats* st;
    int err = 0;

    Blob(void* b, unsigned n, PdtSwapStats* s) : p((unsigned char*)b), size(n), mark(n, 0), st(s) {}

    bool in(unsigned off, unsigned n) const { return off <= size && n <= size - off; }
    // swap `count` elements of `w` bytes at `off` if inside and not yet swapped
    bool sw(unsigned off, unsigned w, unsigned count = 1) {
        unsigned n = w * count;
        if (!in(off, n)) {
            st->bad_bounds++;
            err = -1;
            return false;
        }
        for (unsigned i = 0; i < n; i++) {
            if (mark[off + i]) {
                st->bad_bounds++;   // overlapping regions: refuse a second swap
                err = -2;
                return false;
            }
        }
        if (w == 2) {
            swap16(p + off, count);
        } else if (w == 4) {
            swap32(p + off, count);
        } else if (w == 8) {
            for (unsigned i = 0; i < count; i++) {
                unsigned char* q = p + off + i * 8;
                std::reverse(q, q + 8);
            }
        }
        memset(&mark[off], w == 1 ? 1 : 2, n);
        st->bytes_swapped += w == 1 ? 0 : n;
        return true;
    }
    void keep(unsigned off, unsigned n) {   // bytes known to need no swap
        if (in(off, n)) {
            for (unsigned i = 0; i < n; i++) {
                if (!mark[off + i]) mark[off + i] = 1;
            }
        }
    }
    gc_u32_t rd32(unsigned off) const { return in(off, 4) ? be32(p + off) : 0; }
    unsigned short rd16(unsigned off) const { return in(off, 2) ? be16(p + off) : 0; }
};

void count_unmarked(Blob& b) {
    for (unsigned i = 0; i < b.size; i++) {
        if (!b.mark[i] && b.p[i]) b.st->unmarked_nonzero++;
    }
}

void swap_schema(Blob& b,unsigned base, const PdtSchema& s, unsigned limit) {
    for (unsigned r = 0; r < s.nruns; r++) {
        const PdtRun& run = s.runs[r];
        for (unsigned k = 0; k < run.count; k++) {
            unsigned off = run.off + k * run.width;
            if (off + run.width > limit) break;   // the record is shorter than the struct
            b.sw(base + off, run.width);
        }
    }
}

int swap_part(Blob& b) {
    PdtSwapStats* st = b.st;
    if (!b.in(0, 0x18)) return -1;
    std::vector<unsigned> starts, sdos;   // region starts, for the work-offset arrays' ends
    unsigned hdr[6];
    for (int i = 0; i < 6; i++) hdr[i] = b.rd32(i * 4);
    b.sw(0, 4, 6);
    // the two s32 lists and the two s16 lists
    for (int i = 2; i <= 3; i++) {
        unsigned n = b.rd32(hdr[i]);
        if (!b.in(hdr[i], 4 + 4 * n)) return -1;
        b.sw(hdr[i], 4, 1 + n);
        starts.push_back(hdr[i]);
    }
    for (int i = 4; i <= 5; i++) {
        unsigned n = b.rd16(hdr[i]);
        if (!b.in(hdr[i], 2 + 2 * n)) return -1;
        b.sw(hdr[i], 2, 1 + n);
        starts.push_back(hdr[i]);
    }
    // the set chain
    struct Stage { unsigned param, stride, sdo, prog; };
    std::vector<Stage> stages;
    unsigned t = 0x18;
    for (unsigned guard = 0; guard < 4096 && b.rd32(t) != 0; guard++) {
        unsigned next = b.rd32(t);
        if (!b.in(t, 0x28)) return -1;
        int nst = (short)b.rd16(t + 0x26);
        if (nst < 0 || !b.in(t + 0x28, 0x10u * nst)) return -1;
        starts.push_back(t);
        b.sw(t, 4);                 // next
        b.sw(t + 4, 2, 2);          // spawn count, reserved
        b.sw(t + 8, 4);             // flags
        b.keep(t + 0xC, 4);         // draw bits (one byte) + pad
        b.sw(t + 0x10, 4, 5);       // start, dead, end, loop frames; work base offset
        b.sw(t + 0x24, 2, 2);       // sort key, stage count
        for (int i = 0; i < nst; i++) {
            unsigned e = t + 0x28 + 0x10 * i;
            Stage s{b.rd32(e + 8), b.rd16(e + 4), b.rd32(e + 12), b.rd32(e)};
            b.sw(e, 4);
            b.sw(e + 4, 2, 2);
            b.sw(e + 8, 4, 2);
            stages.push_back(s);
            starts.push_back(s.param);
            sdos.push_back(s.sdo);
        }
        st->sets++;
        if (next <= t || !b.in(next, 4)) return -1;
        t = next;
    }
    b.keep(t, 4);   // the chain's last `next` (0)
    starts.push_back(t);
    starts.push_back(b.size);
    std::sort(starts.begin(), starts.end());
    std::sort(sdos.begin(), sdos.end());
    // parameter records, then the work-offset arrays
    for (const Stage& s : stages) {
        st->stages++;
        if (s.prog >= PDT_PROG_SLOTS) {
            st->bad_slot++;
            continue;
        }
        const PdtSlot& slot = pdt_slots[s.prog];
        const PdtSchema* sch = slot.kind == 2 ? &pdt_schemas[slot.schema] : nullptr;
        st->stride_vs_schema[s.prog] = s.stride;
        if (sch && sch->size != s.stride) st->schema_mismatch++;
        if (!sch && s.stride > 4) st->unknown_records++;
        if (s.stride < 4) {
            st->bad_bounds++;
            continue;
        }
        unsigned r = s.param;
        for (unsigned n = 0; n < 100000; n++) {
            if (!b.in(r, s.stride + 4)) {
                st->bad_bounds++;
                break;
            }
            int cur = (int)b.rd32(r), nxt = (int)b.rd32(r + s.stride);
            if (pdt_swap_test_skip_records) {
                // the test's control: the records stay big-endian
            } else if (sch) {
                swap_schema(b, r, *sch, s.stride);
            } else {
                b.sw(r, 4);   // the frame id
            }
            for (unsigned i = 0; i < s.stride; i++) {
                if (!b.mark[r + i] && b.p[r + i]) st->record_bytes_kept++;
            }
            b.keep(r, s.stride);
            st->records++;
            r += s.stride;
            if (nxt <= cur) {
                if (!pdt_swap_test_skip_records) b.sw(r, 4);   // the run's closing frame id
                b.keep(r, 4);
                break;
            }
        }
        // the array runs to the next region: a parameter run, set or list starting at or after it
        // (at = an empty array: the stage's program reads no work offsets), or the next array
        auto it = std::lower_bound(starts.begin(), starts.end(), s.sdo);
        unsigned end = it == starts.end() ? b.size : *it;
        auto jt = std::upper_bound(sdos.begin(), sdos.end(), s.sdo);
        if (jt != sdos.end() && *jt < end) end = *jt;
        if (end > s.sdo) b.sw(s.sdo, 4, (end - s.sdo) / 4);
    }
    st->parts++;
    count_unmarked(b);
    return b.err;
}

}  // namespace

extern "C" int pdt_swap_part(void* blob, unsigned size, PdtSwapStats* stats) {
    PdtSwapStats dummy;
    if (!stats) {
        memset(&dummy, 0, sizeof(dummy));
        stats = &dummy;
    }
    Blob b(blob, size, stats);
    return swap_part(b);
}

extern "C" int pdt_swap_pdts(void* pdts, unsigned size, PdtSwapStats* stats) {
    PdtSwapStats dummy;
    if (!stats) {
        memset(&dummy, 0, sizeof(dummy));
        stats = &dummy;
    }
    Blob b(pdts, size, stats);
    if (!b.in(0, 0x20)) return -1;
    unsigned parts = b.rd16(4), ncc = b.rd16(6), nshapegroups = b.rd16(0xC);
    unsigned ccOff = b.rd32(0x10), sgOff = b.rd32(0x1C);
    unsigned modelsOff = b.rd32(0x14), nmodels = b.rd16(8), shapesOff = b.rd32(0x18), nshapes = b.rd16(0xA);
    b.sw(0, 4);
    b.sw(4, 2, 6);
    b.sw(0x10, 4, 4);
    for (unsigned i = 0; i < parts; i++) swap_schema(b, 0x20 + i * 0x60, pdt_fixed_pppFieldParticleData, 0x60);
    b.keep(0x20, 0x60u * parts);   // their u8/char fields (node names, flags) need no swap
    if (!b.in(ccOff, 4 * (ncc + 1))) return -1;
    std::vector<unsigned> offs(ncc + 1);
    for (unsigned i = 0; i <= ncc; i++) offs[i] = b.rd32(ccOff + 4 * i);
    b.sw(ccOff, 4, ncc + 1);
    for (unsigned i = 0; i < nshapegroups; i++) {
        unsigned g = sgOff + 8 * i;
        unsigned n = b.rd16(g + 2), vi = b.rd32(g + 4);
        b.sw(g, 2, 2);
        b.sw(g + 4, 4);
        if (n) b.sw(vi, 2, n);
    }
    b.keep(modelsOff, 0x20u * nmodels);   // model names
    b.keep(shapesOff, 0x20u * nshapes);   // shape names
    int rc = b.err;
    for (unsigned k = 0; k < ncc; k++) {
        if (offs[k + 1] < offs[k] || !b.in(offs[k], offs[k + 1] - offs[k])) return -1;
        Blob part(b.p + offs[k], offs[k + 1] - offs[k], stats);
        int r = swap_part(part);
        if (r && !rc) rc = r;
        memset(&b.mark[offs[k]], 1, offs[k + 1] - offs[k]);
    }
    count_unmarked(b);
    return rc;
}

// `.pan` / SSET ANIM (src/pppShape.cpp): pppShapeAnimData {pad[6], s16 frames, pad[8], frames x
// {s16 shape offset, s16 duration, u8 flags, pad[3]}}; each frame's tagOAN3_SHAPE {pad[2], s16 count,
// pad[4], count x {u8 blend, u8, u8 texture, u8, u32 display-list offset}}. Shapes shared by frames are
// swapped once. The display lists themselves are GX data (GameCube order, Aurora's).
extern "C" int pdt_swap_shape_anim(void* anim, unsigned size) {
    PdtSwapStats st;
    memset(&st, 0, sizeof(st));
    Blob b(anim, size, &st);
    if (!b.in(0, 0x10)) return -1;
    unsigned nframes = b.rd16(6);
    b.sw(6, 2);
    std::vector<unsigned> shapes;
    for (unsigned i = 0; i < nframes; i++) {
        unsigned f = 0x10 + 8 * i;
        shapes.push_back(b.rd16(f));
        b.sw(f, 2, 2);
    }
    std::sort(shapes.begin(), shapes.end());
    shapes.erase(std::unique(shapes.begin(), shapes.end()), shapes.end());
    for (unsigned s : shapes) {
        unsigned n = b.rd16(s + 2);
        b.sw(s + 2, 2);
        for (unsigned i = 0; i < n; i++) b.sw(s + 8 + 8 * i + 4, 4);
    }
    return b.err;
}
