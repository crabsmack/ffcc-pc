// port/plat.h: what differs between the Windows and the Linux build at a call site.
#pragma once

// the host's path separator, for joins: `user + FFCC_SEP "disc-sha1.txt"`
#ifdef _WIN32
#define FFCC_SEP "\\"
#else
#define FFCC_SEP "/"
#endif
