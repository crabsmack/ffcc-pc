/* port/compat: MSL's ansi_files.h mapped to the host CRT's <stdio.h> (host CRT for stdio).
 * Aurora's os.h includes the host <cstdio>, whose FILE clashes with MSL's (K2 section 2).
 *
 * MSL's `FILE __files[]` (stdin, stdout, stderr) has no host equivalent: RedSound writes
 * `fflush(__files + 1)` (74 sites, = stdout). In C++ `__files` is a proxy whose `+ i` and `[i]`
 * give the host's stdin/stdout/stderr; nothing else of MSL's file table is supported. */
#pragma once
#include <stdio.h>

#ifdef __cplusplus
struct ffcc_msl_files_proxy {
    FILE* operator+(int i) const { return i == 0 ? stdin : i == 1 ? stdout : stderr; }
    FILE& operator[](int i) const { return *(*this + i); }
};
static constexpr ffcc_msl_files_proxy ffcc_msl_files{};
#define __files ffcc_msl_files
#endif
