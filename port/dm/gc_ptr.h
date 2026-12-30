// The port's data-model helpers.
//
// Every game address lives in the low 4 GB (MEM1 committed at 0x80000000, the image linked at
// /BASE:0x84000000), so a GameCube 32-bit pointer slot can hold a real host pointer. This header is
// the one sanctioned place for pointer<->integer casts and raw offset reads: tools/port/dmlint.py
// ignores it.
//
//   GCPtr<T>        a 4-byte pointer slot for the layout-bound structs (read in place from a file, or
//                   placed at .pdt-given offsets). Behaves like T*; a store checks the pointer fits.
//   GCAddr(p)       pointer -> u32, checked: a pointer at or above 4 GB is counted
//                   (status "gcaddr_aborts") and aborts, or with FFCC_GCADDR=log is logged and
//                   truncated as the GameCube code would.
//   GCPtrFrom<T>(a) u32 -> T*.
//   be16/be32/bef32 big-endian loads (and be*_store), swap16/swap32 in place over element arrays.
//   port_dm_format_swapped(".ext")   declares that a loader byte-swaps that format (the per-format
//                   registry); port_dm_file_opened(path) is the game's file-open hook: every opened
//                   file whose extension is not registered is reported once in "unswapped_formats".
#ifndef FFCC_PORT_DM_GC_PTR_H
#define FFCC_PORT_DM_GC_PTR_H

#ifdef __cplusplus
extern "C" {
#endif
// out of line in port/dm/gc_addr.cpp
void port_dm_gcaddr_fail(const void* p);          // counts; aborts unless FFCC_GCADDR=log
void port_dm_format_swapped(const char* ext);     // ".chr", case-insensitive
int port_dm_format_is_swapped(const char* ext);
void port_dm_file_opened(const char* path);       // the CFile open hook
long long port_dm_gcaddr_failures(void);
#ifdef __cplusplus
}
#endif

typedef unsigned int gc_u32_t;
typedef __UINTPTR_TYPE__ gc_uptr_t;

static inline gc_u32_t GCAddr(const volatile void* p) {
    gc_uptr_t a = (gc_uptr_t)p;
    if (a >> 31 >> 1) {   // >= 4 GB (two shifts: well-defined on 32-bit hosts too)
        port_dm_gcaddr_fail((const void*)p);
    }
    return (gc_u32_t)a;
}

// Is p inside the committed MEM1 block [0x80000000, 0x81800000)? The game's heaps live there; the
// global operator delete uses this to tell game blocks from the host's (memory.cpp patch).
static inline int GCInMem1(const volatile void* p) {
    gc_uptr_t a = (gc_uptr_t)p;
    return a >= 0x80000000u && a < 0x81800000u;
}

// ---- byte order -------------------------------------------------------------------------------
static inline unsigned short gc_bswap16(unsigned short v) { return (unsigned short)((v >> 8) | (v << 8)); }
static inline gc_u32_t gc_bswap32(gc_u32_t v) { return __builtin_bswap32(v); }

static inline unsigned short be16(const void* p) {
    const unsigned char* b = (const unsigned char*)p;
    return (unsigned short)((b[0] << 8) | b[1]);
}
static inline gc_u32_t be32(const void* p) {
    const unsigned char* b = (const unsigned char*)p;
    return ((gc_u32_t)b[0] << 24) | ((gc_u32_t)b[1] << 16) | ((gc_u32_t)b[2] << 8) | (gc_u32_t)b[3];
}
static inline float bef32(const void* p) {
    gc_u32_t u = be32(p);
    float f;
    __builtin_memcpy(&f, &u, 4);
    return f;
}
// A vertex colour word: the game passes GXColor1u32 a u32 loaded from a GXColor's bytes
// {r, g, b, a} (`*(u32*)&color`), which the console's big-endian load makes 0xRRGGBBAA, the order
// GXColor1u32 takes; the same load on x64 is 0xAABBGGRR (the chalice barrier's dark polygon: every
// quad colour of Util::RenderQuad* had its channels reversed). gc_color32 is the console's load.
// FFCC_PLANT=color_le (port/runtime/runtime.cpp) brings the x64 load back: the planted control of
// tools/port/picture_tests.py.
#ifdef __cplusplus
extern "C" {
#endif
extern int port_plant_color_le;
// FFCC_COLOR32_LOG=1 (the census of the class): every gc_color32 call counted per site in the
// run's status ("color32_calls", and "color32_asym" for the words whose x64 load differs from the
// console's, i.e. the calls the old byte order drew wrong; "color32_first_asym_row")
extern int port_color32_log;
void port_color32_note(const char* file, int line, gc_u32_t le, gc_u32_t be);
#ifdef __cplusplus
}
#endif
static inline gc_u32_t gc_color32_at(const void* p, const char* file, int line) {
    if (port_plant_color_le | port_color32_log) {
        gc_u32_t u;
        __builtin_memcpy(&u, p, 4);
        if (port_color32_log)
            port_color32_note(file, line, u, be32(p));
        if (port_plant_color_le)
            return u;
    }
    return be32(p);
}
#define gc_color32(p) gc_color32_at((p), __FILE__, __LINE__)
static inline void be16_store(void* p, unsigned short v) {
    unsigned char* b = (unsigned char*)p;
    b[0] = (unsigned char)(v >> 8);
    b[1] = (unsigned char)v;
}
static inline void be32_store(void* p, gc_u32_t v) {
    unsigned char* b = (unsigned char*)p;
    b[0] = (unsigned char)(v >> 24);
    b[1] = (unsigned char)(v >> 16);
    b[2] = (unsigned char)(v >> 8);
    b[3] = (unsigned char)v;
}
// in place over arrays of 2- or 4-byte elements (s16/u16 or s32/u32/f32); p need not be aligned
static inline void swap16(void* p, unsigned long n) {
    unsigned char* b = (unsigned char*)p;
    for (unsigned long i = 0; i < n; i++, b += 2) {
        unsigned char t = b[0]; b[0] = b[1]; b[1] = t;
    }
}
static inline void swap32(void* p, unsigned long n) {
    unsigned char* b = (unsigned char*)p;
    for (unsigned long i = 0; i < n; i++, b += 4) {
        unsigned char t0 = b[0], t1 = b[1];
        b[0] = b[3]; b[1] = b[2]; b[2] = t1; b[3] = t0;
    }
}

#ifdef __cplusplus
extern "C++" {   // templates, also when a game header includes this inside an extern "C" block
template <class I, bool = __is_integral(I)>
struct gc_if_integral {};
template <class I>
struct gc_if_integral<I, true> { typedef int type; };

template <class T>
static inline T* GCPtrFrom(gc_u32_t a) { return (T*)(gc_uptr_t)a; }

// A GameCube pointer slot: 4 bytes holding a low-4 GB address. Trivially copyable, default-constructible
// without initialization (as the T* member it replaces), so memset/memcpy/union uses keep working.
template <class T>
struct GCPtr {
    gc_u32_t m_addr;

    GCPtr() = default;
    GCPtr(T* p) : m_addr(GCAddr(p)) {}

    T* get() const { return (T*)(gc_uptr_t)m_addr; }
    operator T*() const { return get(); }
    T* operator->() const { return get(); }
    GCPtr& operator=(T* p) { m_addr = GCAddr(p); return *this; }

    // explicit conversions the GameCube code spells as C-style casts: (u8*)slot, (u32)slot
    template <class U>
    explicit operator U*() const { return (U*)get(); }
    template <class I, typename gc_if_integral<I>::type = 0>   // (u32)slot, (int)slot, (unsigned long)slot
    explicit operator I() const { return (I)m_addr; }
    explicit operator bool() const { return m_addr != 0; }

    GCPtr& operator+=(long n) { return *this = get() + n; }
    GCPtr& operator-=(long n) { return *this = get() - n; }
    GCPtr& operator++() { return *this = get() + 1; }
    GCPtr& operator--() { return *this = get() - 1; }
    T* operator++(int) { T* o = get(); *this = o + 1; return o; }
    T* operator--(int) { T* o = get(); *this = o - 1; return o; }
};

// void slots: no arithmetic, no ->
template <>
struct GCPtr<void> {
    gc_u32_t m_addr;

    GCPtr() = default;
    GCPtr(void* p) : m_addr(GCAddr(p)) {}
    GCPtr(const void* p) : m_addr(GCAddr(p)) {}

    void* get() const { return (void*)(gc_uptr_t)m_addr; }
    operator void*() const { return get(); }
    GCPtr& operator=(void* p) { m_addr = GCAddr(p); return *this; }
    template <class U>
    explicit operator U*() const { return (U*)get(); }
    template <class I, typename gc_if_integral<I>::type = 0>   // (u32)slot, (int)slot, (unsigned long)slot
    explicit operator I() const { return (I)m_addr; }
    explicit operator bool() const { return m_addr != 0; }
};

static_assert(sizeof(GCPtr<int>) == 4 && sizeof(GCPtr<void>) == 4, "GCPtr is a 32-bit slot");
static_assert(__is_trivially_copyable(GCPtr<int>), "GCPtr is trivially copyable");
}  // extern "C++"
#endif  // __cplusplus

#endif  // FFCC_PORT_DM_GC_PTR_H
