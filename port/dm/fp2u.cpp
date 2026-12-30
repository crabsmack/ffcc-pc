// port/dm/fp2u.cpp: GC_F2U's conversion (port/dm/fp2u.h).
#include "fp2u.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../status.h"

namespace {

int g_plant = -1;   // FFCC_PLANT=fp2u_wrap: x64's conversion (the control)

bool plant() {
    if (g_plant < 0) {
        const char* p = std::getenv("FFCC_PLANT");
        g_plant = p && std::strcmp(p, "fp2u_wrap") == 0;
    }
    return g_plant != 0;
}

// clang's fptoui to i32 on x64: a 64-bit signed truncation (cvttsd2si), its low half; out of the signed
// 64-bit range (and NaN) the instruction gives 0x8000000000000000, low half 0
unsigned int x64_wrap(double d) {
    if (!(d > -9223372036854775808.0 && d < 9223372036854775808.0)) return 0;
    return static_cast<unsigned int>(static_cast<std::int64_t>(d));
}

}  // namespace

extern "C" unsigned int port_fp2u(double d, const char* file, int line) {
    if (plant()) return x64_wrap(d);
    unsigned int r;
    if (d < 0.0) {
        r = 0;
    } else if (d >= 4294967296.0) {
        r = 0xFFFFFFFFu;
    } else if (d != d) {
        r = 0;   // NaN: the runtime's compares all fail, fctiwz gives 0x80000000, minus 0x80000000
    } else {
        // in range: truncation (the runtime's fctiwz, the upper half through d - 2^31)
        r = d < 2147483648.0 ? static_cast<unsigned int>(static_cast<int>(d))
                             : static_cast<unsigned int>(static_cast<int>(d - 2147483648.0)) + 0x80000000u;
    }
    // the census: a site where the console's clamp gave another value than x64's conversion would have
    // (d <= -1 or d >= 2^32; (-1, 0) and NaN give 0 on both)
    if (r != x64_wrap(d)) {
        const char* base = file;
        for (const char* p = file; p && *p; ++p)
            if (*p == '/' || *p == '\\') base = p + 1;
        const std::string key = std::string(base ? base : "?") + ":" + std::to_string(line);
        ffcc::status::count("fp2u_clamped", key.c_str());
    }
    return r;
}
