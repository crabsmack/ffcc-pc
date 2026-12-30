// port/p6/loopguard.h: the loopback guard (an unattended
// test never connects past this machine).
//
// The process's own imports of ws2_32 (connect, sendto, getaddrinfo, and their WSA / wide forms
// when imported) are re-pointed at checks: a destination outside 127.0.0.0/8 and ::1 (IPv4-mapped
// too) is refused (WSAEACCES, nothing sent) and counted; a name other than localhost or a loopback
// literal is not resolved (WSAHOST_NOT_FOUND). Statically linked libraries (recomp-net) call ws2_32
// through the exe's import table, so every socket the session or the lobby client opens is covered;
// DLLs keep their own imports (Aurora, SDL and Dawn open no sockets). C linkage: the lobby launcher
// (tools/p6/lobby/ffcc_lobby.c) links the same file.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Installs the hooks once; returns how many import slots were re-pointed (0: ws2_32 not imported).
int ffcc_loopguard_install(void);
// Destinations allowed (loopback) and refused so far; `first` gets the first refused one ("" if none).
void ffcc_loopguard_stats(unsigned* hooks, unsigned* allowed, unsigned* refused, char* first, unsigned cap);

#ifdef __cplusplus
}
#endif
