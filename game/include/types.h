#ifndef _TYPES_H_
#define _TYPES_H_

#define ARRAY_COUNT(arr) (s32)(sizeof(arr) / sizeof(arr[0]))

#if TARGET_PC
#include <dolphin/types.h> /* Aurora's: the decomp's SDK headers are not on the port's path */
#else
#include "dolphin/types.h"
#endif /* TARGET_PC */

#endif
