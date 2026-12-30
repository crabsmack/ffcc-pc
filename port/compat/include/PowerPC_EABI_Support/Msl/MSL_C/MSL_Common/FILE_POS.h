/* port/compat: MSL's FILE_POS.h mapped to the host CRT's <stdio.h> (host CRT for stdio).
 * Aurora's os.h includes the host <cstdio>, whose FILE clashes with MSL's (K2 section 2). */
#pragma once
#include <stdarg.h> /* MSL's stdio family brings va_start along (system.cpp relies on it) */
#include <stdio.h>
#include "PowerPC_EABI_Support/Msl/MSL_C/MSL_Common/ansi_files.h"
