/* port/compat/linux/prelude.h: force-included first into every game, MSL and SDK unit of the Linux
 * build (tools/linux/inwsl.py). Never part of the Windows build.
 *
 * The game's include path puts MSL's own headers (game/include) before the system's, which Windows'
 * UCRT tolerates and glibc does not (measured 2026-12-01):
 *   1. game/include/stdarg.h shadows the compiler's, so glibc's stdio.h never gets __gnuc_va_list
 *      (4,539 errors: every game unit);
 *   2. game/include/stddef.h shadows the compiler's, so <cstddef> has no max_align_t.
 * And the Microsoft CRT functions the game calls that glibc lacks (strupr/strlwr: mes.cpp) are
 * declared here, defined in port/compat/linux/win32_lite.cpp. (Port files take port/'s dirs by -iquote: port/debug/debug.h would shadow libstdc++'s
 * <debug/debug.h> on -I.) */
#ifndef FFCC_LINUX_PRELUDE_H
#define FFCC_LINUX_PRELUDE_H
#if defined(__linux__)
typedef __builtin_va_list __gnuc_va_list;
#ifdef __cplusplus
typedef struct {
    long long __max_align_ll __attribute__((__aligned__(__alignof__(long long))));
    long double __max_align_ld __attribute__((__aligned__(__alignof__(long double))));
} max_align_t;
#define __CLANG_MAX_ALIGN_T_DEFINED
#endif
#ifdef __cplusplus
extern "C" {
#endif
char* strupr(char* s);   /* the MS CRT's, defined in port/compat/linux/win32_lite.cpp */
char* strlwr(char* s);
#ifdef __cplusplus
}
#endif
#endif
#endif
