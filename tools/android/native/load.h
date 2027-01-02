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

// nullptr: `why` says what stood in the way.
static void* load_at_base(const char* path, std::string& why) {
    char t[512];
    const size_t size = span_of(path);
    if (!size) {
        why = std::string(path) + ": not readable";
        return nullptr;
    }
    // MEM1's place first: the library ends the process when it can't have it
    void* const mem1 = reinterpret_cast<void*>(uintptr_t(0x80000000u));
    void* probe = mmap(mem1, 0x1800000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    const int err = errno;
    if (probe != MAP_FAILED) munmap(probe, 0x1800000);
    if (probe != mem1) {
        why = std::string("the memory at 0x80000000 is taken (") + std::strerror(err) + "): " + holder_of(0x80000000u, 0x1800000);
        return nullptr;
    }
    void* const want = reinterpret_cast<void*>(uintptr_t(FFCC_BASE));
    void* at = mmap(want, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (at != want) {
        std::snprintf(t, sizeof t, "the memory at 0x%llx + 0x%zx is taken (%s): ", (unsigned long long)FFCC_BASE, size, std::strerror(errno));
        why = t + holder_of(FFCC_BASE, size);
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
