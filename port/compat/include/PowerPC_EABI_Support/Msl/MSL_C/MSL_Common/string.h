/* port/compat: MSL's string.h mapped to the host CRT's <string.h> (host CRT for memory and
 * string functions). MSL's C declarations conflict with the host's C++ const overloads (memchr,
 * strchr, strrchr, strstr). */
#pragma once
#include <string.h>
