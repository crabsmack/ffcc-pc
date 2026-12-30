// port/compat/linux/loopguard.cpp: the loopback guard on Linux (port/p6/loopguard.h has the contract;
// port/p6/loopguard.cpp is Windows': it re-points the exe's ws2_32 import slots). Replaces it in the
// Linux build (tools/linux/inwsl.py LINUX_REPLACED).
//
// Linux has no import table to re-point; the exe defines the socket calls itself instead. Every
// static library linked into it (recomp-net, rbengine, SDL3, Dawn) binds `connect`, `sendto`,
// `sendmsg`, `getaddrinfo` and `gethostbyname` at link time to these definitions (hidden: the
// C library's own internal calls, e.g. getaddrinfo's DNS socket, are not affected), and each passes
// through to the C library's (dlsym RTLD_NEXT) unless the guard is installed. Installed, a
// destination outside 127.0.0.0/8 and ::1 (IPv4-mapped too) is refused (EACCES, nothing sent) and
// counted; a name other than localhost or a loopback literal is not resolved (EAI_NONAME).
// `hooks` reports the 5 calls covered once installed (0 before).
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <strings.h>
#include <sys/socket.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include "../../p6/loopguard.h"

namespace {

std::atomic<bool> g_on{false};
std::atomic<unsigned> g_allowed{0}, g_refused{0};
unsigned g_hooks = 0;
char g_first[96] = "";
pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

template <class F>
F real(const char* name) {
    return reinterpret_cast<F>(dlsym(RTLD_NEXT, name));
}

void note_refused(const char* what) {
    g_refused.fetch_add(1);
    pthread_mutex_lock(&g_lock);
    if (!g_first[0]) std::snprintf(g_first, sizeof g_first, "%s", what);
    pthread_mutex_unlock(&g_lock);
    std::fprintf(stderr, "[loopguard] refused %s (tests use loopback only)\n", what);
}

bool loopback_addr(const sockaddr* sa, socklen_t len, char* desc, size_t cap) {
    if (!sa) return true;
    if (sa->sa_family == AF_UNIX) {   // a local socket (X11, D-Bus, PulseAudio): never leaves the machine
        std::snprintf(desc, cap, "unix");
        return true;
    }
    if (sa->sa_family == AF_INET && len >= socklen_t(sizeof(sockaddr_in))) {
        const auto* in = reinterpret_cast<const sockaddr_in*>(sa);
        const uint32_t a = ntohl(in->sin_addr.s_addr);
        std::snprintf(desc, cap, "%u.%u.%u.%u:%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255, ntohs(in->sin_port));
        return (a >> 24) == 127;
    }
    if (sa->sa_family == AF_INET6 && len >= socklen_t(sizeof(sockaddr_in6))) {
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

bool check(const sockaddr* sa, socklen_t len) {
    if (!g_on.load(std::memory_order_relaxed)) return true;
    char d[80];
    if (loopback_addr(sa, len, d, sizeof d)) {
        g_allowed.fetch_add(1);
        return true;
    }
    note_refused(d);
    errno = EACCES;
    return false;
}

bool loopback_name(const char* n) {
    if (!n) return true;   // a passive (bind) lookup
    if (!strcasecmp(n, "localhost") || !std::strcmp(n, "::1")) return true;
    in_addr a{};
    return inet_pton(AF_INET, n, &a) == 1 && (ntohl(a.s_addr) >> 24) == 127;
}

}  // namespace

extern "C" {

int connect(int s, const sockaddr* sa, socklen_t len) {
    static auto o = real<int (*)(int, const sockaddr*, socklen_t)>("connect");
    return check(sa, len) ? o(s, sa, len) : -1;
}

ssize_t sendto(int s, const void* b, size_t n, int f, const sockaddr* to, socklen_t tl) {
    static auto o = real<ssize_t (*)(int, const void*, size_t, int, const sockaddr*, socklen_t)>("sendto");
    if (!to) return o(s, b, n, f, to, tl);   // a connected socket: checked at connect
    return check(to, tl) ? o(s, b, n, f, to, tl) : -1;
}

ssize_t sendmsg(int s, const msghdr* m, int f) {
    static auto o = real<ssize_t (*)(int, const msghdr*, int)>("sendmsg");
    if (m && m->msg_name && !check(static_cast<const sockaddr*>(m->msg_name), m->msg_namelen)) return -1;
    return o(s, m, f);
}

int getaddrinfo(const char* node, const char* svc, const addrinfo* hints, addrinfo** res) {
    static auto o = real<int (*)(const char*, const char*, const addrinfo*, addrinfo**)>("getaddrinfo");
    if (g_on.load(std::memory_order_relaxed) && !loopback_name(node)) {
        char d[80];
        std::snprintf(d, sizeof d, "name %.60s", node);
        note_refused(d);
        return EAI_NONAME;
    }
    return o(node, svc, hints, res);
}

hostent* gethostbyname(const char* n) {
    static auto o = real<hostent* (*)(const char*)>("gethostbyname");
    if (g_on.load(std::memory_order_relaxed) && !loopback_name(n)) {
        char d[80];
        std::snprintf(d, sizeof d, "name %.60s", n ? n : "(null)");
        note_refused(d);
        h_errno = HOST_NOT_FOUND;
        return nullptr;
    }
    return o(n);
}

int ffcc_loopguard_install(void) {
    if (!g_on.exchange(true)) g_hooks = 5;   // connect, sendto, sendmsg, getaddrinfo, gethostbyname
    return int(g_hooks);
}

void ffcc_loopguard_stats(unsigned* hooks, unsigned* allowed, unsigned* refused, char* first, unsigned cap) {
    if (hooks) *hooks = g_hooks;
    if (allowed) *allowed = g_allowed.load();
    if (refused) *refused = g_refused.load();
    if (first && cap) {
        pthread_mutex_lock(&g_lock);
        std::snprintf(first, cap, "%s", g_first);
        pthread_mutex_unlock(&g_lock);
    }
}

}  // extern "C"
