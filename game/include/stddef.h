#ifndef _STDDEF_H_
#define _STDDEF_H_

#ifdef __cplusplus
extern "C" {
#endif

#ifndef offsetof
#if TARGET_PC
#define offsetof(type, member) __builtin_offsetof(type, member)
#else
#define offsetof(type, member) ((size_t) & (((type*)0)->member))
#endif /* TARGET_PC */
#endif

#if TARGET_PC
/* the host's widths (x64: 8 bytes), as the host CRT and Aurora's headers declare them */
typedef __SIZE_TYPE__ size_t;
typedef __PTRDIFF_TYPE__ ptrdiff_t;
#else
/* These break 1.2.5 */
//typedef __typeof__(sizeof(0)) size_t;
//typedef __typeof__((char*)0 - (char*)0) ptrdiff_t;
#ifdef __INTELLISENSE__
typedef unsigned int size_t;
typedef int ptrdiff_t;
#else
typedef unsigned long size_t;
typedef long ptrdiff_t;
#endif
#endif
#ifndef NULL
#define NULL 0L
#endif

#ifdef __cplusplus
}
#endif

#endif
