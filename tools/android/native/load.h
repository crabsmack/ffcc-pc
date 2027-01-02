// tools/android/native/load.h: libffcc.so loaded at FFCC_BASE, for the command-line program (loader.cpp) and the app
// (app_main.cpp).
//
// Android runs position independent code only and puts a library wherever it likes. The game needs its image at FFCC_BASE
// (0x84000000, tools/port/build.py's BASE): it keeps addresses of its own data in 32-bit slots, and peers of an online game
// compare memory that holds them. The system's linker takes a reserved range to load into (android_dlopen_ext, since
// Android 5), so the range is reserved first and the library goes exactly there. MEM1 (0x80000000, 24 MB) is taken by the
// library itself as it loads (port/main.cpp early_mem1).
#pragma once
#include <android/dlext.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

// The bytes the library needs, from its program headers.
static size_t span_of(const char* path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    Elf64_Ehdr eh{};
    size_t hi = 0;
    if (pread(fd, &eh, sizeof eh, 0) == ssize_t(sizeof eh) && !std::memcmp(eh.e_ident, ELFMAG, SELFMAG)) {
        for (int i = 0; i < eh.e_phnum; ++i) {
            Elf64_Phdr ph{};
            if (pread(fd, &ph, sizeof ph, off_t(eh.e_phoff + i * sizeof ph)) != ssize_t(sizeof ph)) break;
            if (ph.p_type == PT_LOAD && ph.p_vaddr + ph.p_memsz > hi) hi = ph.p_vaddr + ph.p_memsz;
        }
    }
    close(fd);
    return (hi + 0xFFFF) & ~size_t(0xFFFF);
}

// What holds [at, at + size) in this process: the first mapping in it.
static std::string holder_of(uintptr_t at, size_t size) {
    std::string found;
    if (FILE* f = std::fopen("/proc/self/maps", "r")) {
        char line[512];
        while (found.empty() && std::fgets(line, sizeof line, f)) {
            unsigned long long a = 0, b = 0;
            if (std::sscanf(line, "%llx-%llx", &a, &b) == 2 && a < at + size && b > at) found.assign(line, std::strcspn(line, "\n"));
        }
        std::fclose(f);
    }
    return found;
}

// Java's own memory can stand there (issue 4, an AYN Thor with Android 13): ART reserves the space for its large objects, as big
// as dalvik.vm.heapsize (512 MB there, 0x7665d000 to 0x9665d000), in every app before any of its code runs. It hands that space
// out from its low end, the smallest hole that fits first (runtime/gc/space/large_object_space.cc, FreeListSpace::Alloc; the same
// from Android 10 to 16), and never touches what it hasn't handed out. So the game's two ranges are cut out of it, if it starts
// at least kJava below them (this app's Java holds a few MB) and no page of them is in memory (one swapped out already, this
// soon after the start, would be missed).
constexpr uintptr_t kMem1 = 0x80000000u, kMem1Size = 0x1800000, kJava = 64u << 20;

static std::string g_cut, g_uncut;   // what was done; or, Java's space being there, why it was left

static void cut_from_java(size_t image_size) {
    struct Range {
        uintptr_t a, b;
    } const need[] = {{kMem1, kMem1 + kMem1Size}, {FFCC_BASE, FFCC_BASE + image_size}};
    Range cut[8];
    int n = 0;
    uintptr_t start = 0;
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        unsigned long long a = 0, b = 0;
        if (std::sscanf(line, "%llx-%llx", &a, &b) != 2) continue;
        for (const Range& r : need) {
            if (a >= r.b || b <= r.a) continue;
            if (!std::strstr(line, "large object space]")) g_uncut = "not Java's alone";
            else if (a + kJava > kMem1) g_uncut = "too near Java's own";
            else if (n == 8) g_uncut = "in too many pieces";
            else cut[n++] = {a > r.a ? uintptr_t(a) : r.a, b < r.b ? uintptr_t(b) : r.b};
            start = uintptr_t(a);
        }
    }
    std::fclose(f);
    if (!n || !g_uncut.empty()) return;
    // mincore, not /proc/self/pagemap: only a debuggable app may open that one
    const size_t page = size_t(sysconf(_SC_PAGESIZE));
    for (int i = 0; i < n; ++i)
        for (uintptr_t at = cut[i].a; at < cut[i].b;) {
            unsigned char in[1024];
            size_t k = (cut[i].b - at + page - 1) / page;
            if (k > sizeof in) k = sizeof in;
            if (mincore(reinterpret_cast<void*>(at), k * page, in)) {
                g_uncut = std::string("can't tell what is used: ") + std::strerror(errno);
                return;
            }
            for (size_t j = 0; j < k; ++j)
                if (in[j] & 1) {
                    std::snprintf(line, sizeof line, "in use at 0x%llx", (unsigned long long)(at + j * page));
                    g_uncut = line;
                    return;
                }
            at += k * page;
        }
    for (int i = 0; i < n; ++i) munmap(reinterpret_cast<void*>(cut[i].a), cut[i].b - cut[i].a);
    std::snprintf(line, sizeof line, "0x80000000 was in Java's large object space, %llu MB in: cut out", (unsigned long long)(kMem1 - start) >> 20);
    g_cut = line;
}

// nullptr: `why` says what stood in the way.
static void* load_at_base(const char* path, std::string& why) {
    char t[512];
    const size_t size = span_of(path);
    if (!size) {
        why = std::string(path) + ": not readable";
        return nullptr;
    }
    cut_from_java(size);
    // MEM1's place first: the library ends the process when it can't have it
    void* const mem1 = reinterpret_cast<void*>(uintptr_t(0x80000000u));
    void* probe = mmap(mem1, 0x1800000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    const int err = errno;
    if (probe != MAP_FAILED) munmap(probe, 0x1800000);
    if (probe != mem1) {
        why = std::string("the memory at 0x80000000 is taken (") + std::strerror(err) + "): " + holder_of(0x80000000u, 0x1800000) + (g_uncut.empty() ? "" : "; " + g_uncut);
        return nullptr;
    }
    void* const want = reinterpret_cast<void*>(uintptr_t(FFCC_BASE));
    void* at = mmap(want, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (at != want) {
        std::snprintf(t, sizeof t, "the memory at 0x%llx + 0x%zx is taken (%s): ", (unsigned long long)FFCC_BASE, size, std::strerror(errno));
        why = t + holder_of(FFCC_BASE, size) + (g_uncut.empty() ? "" : "; " + g_uncut);
        return nullptr;
    }
    android_dlextinfo x{};
    x.flags = ANDROID_DLEXT_RESERVED_ADDRESS;
    x.reserved_addr = at;
    x.reserved_size = size;
    void* h = android_dlopen_ext(path, RTLD_NOW, &x);
    if (!h) {
        const char* e = dlerror();
        why = e ? e : "android_dlopen_ext failed";
    }
    return h;
}
