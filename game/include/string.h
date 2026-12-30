#ifndef _STRING_H_
#define _STRING_H_

#if TARGET_PC
/* the host CRT's string functions; the decomp's declarations would shadow it */
#include_next <string.h>
#else /* TARGET_PC */
#if TARGET_PC
typedef __SIZE_TYPE__ size_t;
#else
typedef unsigned long size_t;
#endif

#ifdef __cplusplus
extern "C" {
#endif


void* memcpy(void* dst, const void* src, size_t n);
void* memset(void* dst, int val, size_t n);

char* strrchr(const char* str, int c);
char* strchr(const char* str, int c);
int strncmp(const char* str1, const char* str2, size_t n);
int strcmp(const char* str1, const char* str2);
int memcmp(const void* ptr1, const void* ptr2, size_t n);
char* strcat(char* dst, const char* src);
char* strncat(char* dst, const char* src, size_t n);
char* strncpy(char* dst, const char* src, size_t n);
char* strcpy(char* dst, const char* src);
size_t strlen(const char* str);
char* strtok(char* str, const char* delim);
char* strupr(char* str);
char* strlwr(char* str);

#ifdef __cplusplus
}
#endif

#endif /* TARGET_PC */
#endif
