// port/compat/gx_array.cpp: the SDK's 3-argument GXSetArray on Aurora's sized one (ffcc_compat.h).
//
// The size is conservative, not true: 65,536 indices (the largest a u16 index reaches) times the
// stride, clipped to the end of MEM1 when the array is in MEM1, else to the end of the host memory
// region holding it (VirtualQuery: the exe's data, a host heap), so Aurora never reads past mapped
// memory. Every call site is counted in the status JSON under `gx_array_unsized` ("file:line"):
// the list N3 replaces with true sizes from the data model.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <dolphin/gx.h>

#include <cstdint>
#include <cstdio>

#include "../status.h"

extern "C" void ffcc_gx_set_array_unsized(GXAttr attr, const void* base, u8 stride, const char* file, int line) {
    constexpr uintptr_t kMem1Lo = 0x80000000u, kMem1Hi = 0x81800000u;
    const auto p = reinterpret_cast<uintptr_t>(base);
    uint64_t size = 65536ull * (stride ? stride : 1);
    uintptr_t end = 0;
    if (p >= kMem1Lo && p < kMem1Hi) {
        end = kMem1Hi;
    } else if (p) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(base, &mbi, sizeof mbi) == sizeof mbi && mbi.State == MEM_COMMIT)
            end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    }
    if (!p || end <= p) size = 0;
    else if (size > end - p) size = end - p;
    char site[300];
    const char* f = file ? file : "?";
    for (const char* s = f; *s; ++s)            // the path below src/ (or the whole path)
        if ((s[0] == 's' && s[1] == 'r' && s[2] == 'c' && (s[3] == '/' || s[3] == '\\'))) f = s;
    std::snprintf(site, sizeof site, "%s:%d", f, line);
    for (char* c = site; *c; ++c)
        if (*c == '\\') *c = '/';
    ffcc::status::count("gx_array_unsized", site);
    (GXSetArray)(attr, base, static_cast<u32>(size), stride, false);
}
