// port/p6/loopguard.cpp: the loopback guard (port/p6/loopguard.h has the contract).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include "loopguard.h"

namespace {

std::atomic<unsigned> g_allowed{0}, g_refused{0};
unsigned g_hooks = 0;
char g_first[96] = "";
SRWLOCK g_lock = SRWLOCK_INIT;

using connect_t = int(WSAAPI*)(SOCKET, const sockaddr*, int);
using sendto_t = int(WSAAPI*)(SOCKET, const char*, int, int, const sockaddr*, int);
using wsaconnect_t = int(WSAAPI*)(SOCKET, const sockaddr*, int, LPWSABUF, LPWSABUF, LPQOS, LPQOS);
using wsasendto_t = int(WSAAPI*)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, const sockaddr*, int, LPWSAOVERLAPPED,
                                 LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using getaddrinfo_t = INT(WSAAPI*)(PCSTR, PCSTR, const ADDRINFOA*, PADDRINFOA*);
using getaddrinfow_t = INT(WSAAPI*)(PCWSTR, PCWSTR, const ADDRINFOW*, PADDRINFOW*);
using gethostbyname_t = hostent*(WSAAPI*)(const char*);

connect_t o_connect;
sendto_t o_sendto;
wsaconnect_t o_wsaconnect;
wsasendto_t o_wsasendto;
getaddrinfo_t o_getaddrinfo;
getaddrinfow_t o_getaddrinfow;
gethostbyname_t o_gethostbyname;

void note_refused(const char* what) {
    g_refused.fetch_add(1);
    AcquireSRWLockExclusive(&g_lock);
    if (!g_first[0]) std::snprintf(g_first, sizeof g_first, "%s", what);
    ReleaseSRWLockExclusive(&g_lock);
    std::fprintf(stderr, "[loopguard] refused %s (tests use loopback only)\n", what);
}

bool loopback_addr(const sockaddr* sa, int len, char* desc, size_t cap) {
    if (!sa) return true;
    if (sa->sa_family == AF_INET && len >= int(sizeof(sockaddr_in))) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
        const uint32_t a = ntohl(in->sin_addr.s_addr);
        std::snprintf(desc, cap, "%u.%u.%u.%u:%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255, ntohs(in->sin_port));
        return (a >> 24) == 127;
    }
    if (sa->sa_family == AF_INET6 && len >= int(sizeof(sockaddr_in6))) {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*>(sa);
        const uint8_t* b = in6->sin6_addr.s6_addr;
        static const uint8_t lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
        std::snprintf(desc, cap, "[ipv6 %02x%02x..%02x%02x]:%u", b[0], b[1], b[14], b[15], ntohs(in6->sin6_port));
        return !std::memcmp(b, lo, 16) || (!std::memcmp(b, mapped, 12) && b[12] == 127);
    }
    std::snprintf(desc, cap, "family %d", int(sa->sa_family));
    return false;
}

bool check(const sockaddr* sa, int len) {
    char d[80];
    if (loopback_addr(sa, len, d, sizeof d)) {
        g_allowed.fetch_add(1);
        return true;
    }
    note_refused(d);
    WSASetLastError(WSAEACCES);
    return false;
}

bool loopback_name(const char* n) {
    if (!n) return true;   // a passive (bind) lookup
    if (!_stricmp(n, "localhost") || !std::strcmp(n, "::1")) return true;
    IN_ADDR a{};
    return inet_pton(AF_INET, n, &a) == 1 && (ntohl(a.s_addr) >> 24) == 127;
}

int WSAAPI h_connect(SOCKET s, const sockaddr* sa, int len) {
    return check(sa, len) ? o_connect(s, sa, len) : SOCKET_ERROR;
}
int WSAAPI h_sendto(SOCKET s, const char* b, int n, int f, const sockaddr* to, int tl) {
    if (!to) return o_sendto(s, b, n, f, to, tl);   // a connected socket: checked at connect
    return check(to, tl) ? o_sendto(s, b, n, f, to, tl) : SOCKET_ERROR;
}
int WSAAPI h_wsaconnect(SOCKET s, const sockaddr* sa, int len, LPWSABUF a, LPWSABUF b, LPQOS q, LPQOS g) {
    return check(sa, len) ? o_wsaconnect(s, sa, len, a, b, q, g) : SOCKET_ERROR;
}
int WSAAPI h_wsasendto(SOCKET s, LPWSABUF b, DWORD n, LPDWORD sent, DWORD f, const sockaddr* to, int tl,
                       LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE cr) {
    if (to && !check(to, tl)) return SOCKET_ERROR;
    return o_wsasendto(s, b, n, sent, f, to, tl, ov, cr);
}
INT WSAAPI h_getaddrinfo(PCSTR node, PCSTR svc, const ADDRINFOA* hints, PADDRINFOA* res) {
    if (!loopback_name(node)) {
        char d[80];
        std::snprintf(d, sizeof d, "name %.60s", node);
        note_refused(d);
        return WSAHOST_NOT_FOUND;
    }
    return o_getaddrinfo(node, svc, hints, res);
}
INT WSAAPI h_getaddrinfow(PCWSTR node, PCWSTR svc, const ADDRINFOW* hints, PADDRINFOW* res) {
    char n[128] = "";
    if (node) WideCharToMultiByte(CP_UTF8, 0, node, -1, n, sizeof n, nullptr, nullptr);
    if (node && !loopback_name(n)) {
        char d[80];
        std::snprintf(d, sizeof d, "name %.60s", n);
        note_refused(d);
        return WSAHOST_NOT_FOUND;
    }
    return o_getaddrinfow(node, svc, hints, res);
}
hostent* WSAAPI h_gethostbyname(const char* n) {
    if (!loopback_name(n)) {
        char d[80];
        std::snprintf(d, sizeof d, "name %.60s", n ? n : "(null)");
        note_refused(d);
        WSASetLastError(WSAHOST_NOT_FOUND);
        return nullptr;
    }
    return o_gethostbyname(n);
}

struct Hook {
    const char* name;
    void* fn;
    void** orig;
};

}  // namespace

extern "C" int ffcc_loopguard_install(void) {
    static bool done = false;
    if (done) return int(g_hooks);
    done = true;
    HMODULE ws = GetModuleHandleA("ws2_32.dll");
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleA(nullptr));
    if (!ws || !base) return 0;
    const Hook hooks[] = {
        {"connect", reinterpret_cast<void*>(&h_connect), reinterpret_cast<void**>(&o_connect)},
        {"sendto", reinterpret_cast<void*>(&h_sendto), reinterpret_cast<void**>(&o_sendto)},
        {"WSAConnect", reinterpret_cast<void*>(&h_wsaconnect), reinterpret_cast<void**>(&o_wsaconnect)},
        {"WSASendTo", reinterpret_cast<void*>(&h_wsasendto), reinterpret_cast<void**>(&o_wsasendto)},
        {"getaddrinfo", reinterpret_cast<void*>(&h_getaddrinfo), reinterpret_cast<void**>(&o_getaddrinfo)},
        {"GetAddrInfoW", reinterpret_cast<void*>(&h_getaddrinfow), reinterpret_cast<void**>(&o_getaddrinfow)},
        {"gethostbyname", reinterpret_cast<void*>(&h_gethostbyname), reinterpret_cast<void**>(&o_gethostbyname)},
    };
    void* real[sizeof hooks / sizeof hooks[0]];
    for (size_t i = 0; i < sizeof hooks / sizeof hooks[0]; ++i) {
        real[i] = reinterpret_cast<void*>(GetProcAddress(ws, hooks[i].name));
        *hooks[i].orig = real[i];   // the original is the real export, wherever the slot pointed
    }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    // every import slot (any DLL's descriptor: ws2_32 imports may be forwarded) bound to one of the
    // real exports is re-pointed; by address, so ordinal imports are covered too
    for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
        auto* slot = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
        for (; slot->u1.Function; ++slot) {
            for (size_t i = 0; i < sizeof hooks / sizeof hooks[0]; ++i) {
                if (!real[i] || reinterpret_cast<void*>(slot->u1.Function) != real[i]) continue;
                DWORD old = 0;
                if (VirtualProtect(&slot->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                    slot->u1.Function = reinterpret_cast<ULONG_PTR>(hooks[i].fn);
                    VirtualProtect(&slot->u1.Function, sizeof(void*), old, &old);
                    ++g_hooks;
                }
            }
        }
    }
    return int(g_hooks);
}

extern "C" void ffcc_loopguard_stats(unsigned* hooks, unsigned* allowed, unsigned* refused, char* first, unsigned cap) {
    if (hooks) *hooks = g_hooks;
    if (allowed) *allowed = g_allowed.load();
    if (refused) *refused = g_refused.load();
    if (first && cap) {
        AcquireSRWLockExclusive(&g_lock);
        std::snprintf(first, cap, "%s", g_first);
        ReleaseSRWLockExclusive(&g_lock);
    }
}
