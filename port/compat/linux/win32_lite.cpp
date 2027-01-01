// port/compat/linux/win32_lite.cpp: the Win32 subset of port/compat/linux/win/windows.h over POSIX
// (Linux build only). See that header for the list and its limits.
#if defined(__linux__)
#include <windows.h>

#include <dirent.h>
#include <errno.h>
#if defined(__ANDROID__)
#include "bionic_backtrace.h"
#else
#include <execinfo.h>
#endif
#include <fcntl.h>
#include <link.h>
#include <limits.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "android_app.h"

extern "C" char __ehdr_start;   // lld/ld: the ELF header, i.e. the image's base
#include "arm64_switch.h"

namespace {
#if defined(__ANDROID__)
// 4 KB on most phones, 16 KB on some since Android 15: what mprotect takes
uintptr_t page_mask() { return uintptr_t(sysconf(_SC_PAGESIZE)) - 1; }
#else
constexpr uintptr_t page_mask() { return 4095; }
#endif
thread_local DWORD t_last_error = 0;

DWORD from_errno(int e) {
    switch (e) {
    case 0: return ERROR_SUCCESS;
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES: case EPERM: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_ALREADY_EXISTS;
    case ENOMEM: return ERROR_NOT_ENOUGH_MEMORY;
    case EBADF: return ERROR_INVALID_HANDLE;
    default: return 0x20000000u | DWORD(e);   // a customer code carrying errno
    }
}
BOOL fail(int e) {
    t_last_error = from_errno(e);
    return FALSE;
}

// 100 ns ticks since 1601-01-01 (FILETIME), from a timespec since the epoch
void to_filetime(const timespec& ts, LPFILETIME t, bool epoch) {
    const uint64_t v = uint64_t(ts.tv_sec) * 10000000ull + uint64_t(ts.tv_nsec) / 100 + (epoch ? 116444736000000000ull : 0);
    t->dwLowDateTime = DWORD(v);
    t->dwHighDateTime = DWORD(v >> 32);
}

int64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000ll + ts.tv_nsec;
}

// --- handles: one small object per kind
enum Kind { kFile = 1, kEvent, kThread, kTimer };
struct Handle {
    Kind kind;
    int fd = -1;
    // event (also a thread's "ended" state)
    pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t c = PTHREAD_COND_INITIALIZER;
    bool manual = false, signaled = false;
    // thread
    pthread_t th{};
    LPTHREAD_START_ROUTINE fn = nullptr;
    LPVOID arg = nullptr;
    // timer: the due time on CLOCK_MONOTONIC, 0 = not set
    int64_t due_ns = 0;
    explicit Handle(Kind k) : kind(k) {}
};
Handle* H(HANDLE h) { return (h && h != INVALID_HANDLE_VALUE) ? static_cast<Handle*>(h) : nullptr; }

void* thread_main(void* p) {
    Handle* h = static_cast<Handle*>(p);
    h->fn(h->arg);
    pthread_mutex_lock(&h->m);
    h->signaled = true;
    pthread_cond_broadcast(&h->c);
    pthread_mutex_unlock(&h->m);
    return nullptr;
}

DWORD wait_event(Handle* h, DWORD ms) {
    pthread_mutex_lock(&h->m);
    if (ms == INFINITE) {
        while (!h->signaled) pthread_cond_wait(&h->c, &h->m);
    } else {
        timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        const int64_t ns = int64_t(until.tv_nsec) + int64_t(ms) * 1000000ll;
        until.tv_sec += ns / 1000000000ll;
        until.tv_nsec = ns % 1000000000ll;
        while (!h->signaled)
            if (pthread_cond_timedwait(&h->c, &h->m, &until) == ETIMEDOUT) break;
    }
    const bool got = h->signaled;
    if (got && !h->manual && h->kind == kEvent) h->signaled = false;
    pthread_mutex_unlock(&h->m);
    return got ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
}

// --- /proc/self/maps, cached (VirtualQuery)
struct Map {
    uintptr_t lo, hi;
    DWORD prot, type;
    uintptr_t alloc;   // the first mapping of the same file (an image's base), else lo
};
std::mutex g_maps_m;
std::vector<Map> g_maps;
// VirtualAlloc's own, for VirtualFree (the maps join neighbours into one). Made on first use and never destroyed: static
// constructors and destructors allocate and free too.
std::map<uintptr_t, size_t>& allocs() {
    static auto* a = new std::map<uintptr_t, size_t>;
    return *a;
}

void read_maps() {
    g_maps.clear();
    // io: procfs, read once at start-up: small reads are fine (tools/port/lowio_scan.py)
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[4096];
    char last_path[4096] = "";
    uintptr_t last_base = 0;
    while (std::fgets(line, sizeof line, f)) {
        unsigned long lo, hi, off;
        char perms[8] = "", path[4096] = "";
        if (std::sscanf(line, "%lx-%lx %7s %lx %*s %*s %4095[^\n]", &lo, &hi, perms, &off, path) < 4) continue;
        DWORD prot = perms[0] != 'r' ? PAGE_NOACCESS
                     : perms[2] == 'x' ? (perms[1] == 'w' ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ)
                     : perms[1] == 'w' ? PAGE_READWRITE : PAGE_READONLY;
        const char* p = path;
        while (*p == ' ') ++p;
        const bool file = *p == '/';
        uintptr_t alloc = lo;
        if (file) {
            if (std::strcmp(p, last_path) == 0) alloc = last_base;
            else {
                std::snprintf(last_path, sizeof last_path, "%s", p);
                last_base = lo;
            }
        } else {
            last_path[0] = 0;
        }
        g_maps.push_back({lo, hi, prot, file ? DWORD(MEM_IMAGE) : DWORD(MEM_PRIVATE), alloc});
    }
    std::fclose(f);
}

const Map* find_map(uintptr_t a) {
    for (const Map& m : g_maps)
        if (a >= m.lo && a < m.hi) return &m;
    return nullptr;
}

int prot_of(DWORD protect) {
    switch (protect & 0xFF) {
    case PAGE_NOACCESS: return PROT_NONE;
    case PAGE_READONLY: return PROT_READ;
    case PAGE_READWRITE: return PROT_READ | PROT_WRITE;
    case PAGE_EXECUTE: return PROT_EXEC;
    case PAGE_EXECUTE_READ: return PROT_READ | PROT_EXEC;
    case PAGE_EXECUTE_READWRITE: return PROT_READ | PROT_WRITE | PROT_EXEC;
    default: return PROT_READ | PROT_WRITE;
    }
}

// --- fibers: a SysV x86-64 switch of the callee-saved registers (rbx, rbp, r12-r15, MXCSR, x87 CW)
struct Fiber {
    void* sp = nullptr;        // saved stack pointer while not running
    void* stack = nullptr;     // mmap'd stack (0 for a converted thread)
    size_t stack_size = 0;
    LPFIBER_START_ROUTINE fn = nullptr;
    LPVOID arg = nullptr;
    NT_TIB tib{};
};
thread_local Fiber* t_fiber = nullptr;
}  // namespace

extern "C" void ffcc_lite_switch(void** save_sp, void* load_sp);
extern "C" void ffcc_lite_fiber_entry();
#if defined(__aarch64__)
__asm__(".text\n"
        ".globl ffcc_lite_switch\n"
        ".type ffcc_lite_switch,%function\n"
        ".p2align 4\n"
        "ffcc_lite_switch:\n" FFCC_ARM64_SAVE
        "  mov x9, sp\n  str x9, [x0]\n  mov sp, x1\n" FFCC_ARM64_LOAD
        "  ret\n"
        ".size ffcc_lite_switch, .-ffcc_lite_switch\n"
        // a new fiber's first switch returns here with its Fiber* in x19 (prepared by CreateFiberEx)
        ".globl ffcc_lite_fiber_entry\n"
        ".type ffcc_lite_fiber_entry,%function\n"
        "ffcc_lite_fiber_entry:\n"
        "  mov x0, x19\n  mov x29, xzr\n  mov x30, xzr\n  bl ffcc_lite_fiber_run\n  brk #1\n"
        ".size ffcc_lite_fiber_entry, .-ffcc_lite_fiber_entry\n");
#else
__asm__(".text\n"
        ".globl ffcc_lite_switch\n"
        ".type ffcc_lite_switch,@function\n"
        ".p2align 4\n"
        "ffcc_lite_switch:\n"
        "  pushq %rbp\n  pushq %rbx\n  pushq %r12\n  pushq %r13\n  pushq %r14\n  pushq %r15\n"
        "  subq $8, %rsp\n  stmxcsr (%rsp)\n  fnstcw 4(%rsp)\n"
        "  movq %rsp, (%rdi)\n"
        "  movq %rsi, %rsp\n"
        "  ldmxcsr (%rsp)\n  fldcw 4(%rsp)\n  addq $8, %rsp\n"
        "  popq %r15\n  popq %r14\n  popq %r13\n  popq %r12\n  popq %rbx\n  popq %rbp\n"
        "  retq\n"
        ".size ffcc_lite_switch, .-ffcc_lite_switch\n"
        // a new fiber's first switch returns here with its Fiber* in r12 (prepared by CreateFiberEx)
        ".globl ffcc_lite_fiber_entry\n"
        ".type ffcc_lite_fiber_entry,@function\n"
        "ffcc_lite_fiber_entry:\n"
        "  movq %r12, %rdi\n"
        "  andq $-16, %rsp\n"
        "  callq ffcc_lite_fiber_run\n"
        "  ud2\n"
        ".size ffcc_lite_fiber_entry, .-ffcc_lite_fiber_entry\n");
#endif

extern "C" __attribute__((used)) void ffcc_lite_fiber_run(Fiber* f) {
    t_fiber = f;
    f->fn(f->arg);
    std::fprintf(stderr, "[port] FATAL: a fiber's start routine returned\n");
    std::abort();
}

extern "C" {

BOOL QueryPerformanceCounter(LARGE_INTEGER* c) {
    c->QuadPart = mono_ns();
    return TRUE;
}
BOOL QueryPerformanceFrequency(LARGE_INTEGER* f) {
    f->QuadPart = 1000000000ll;
    return TRUE;
}
DWORD GetTickCount(void) { return DWORD(mono_ns() / 1000000); }
ULONGLONG GetTickCount64(void) { return ULONGLONG(mono_ns() / 1000000); }
void Sleep(DWORD ms) {
    timespec ts{time_t(ms / 1000), long(ms % 1000) * 1000000l};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}
void GetSystemTimePreciseAsFileTime(LPFILETIME t) {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    to_filetime(ts, t, true);
}
void GetSystemTimeAsFileTime(LPFILETIME t) { GetSystemTimePreciseAsFileTime(t); }
BOOL GetProcessTimes(HANDLE, LPFILETIME creation, LPFILETIME exit_, LPFILETIME kernel, LPFILETIME user) {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    const timespec z{0, 0}, k{ru.ru_stime.tv_sec, ru.ru_stime.tv_usec * 1000}, u{ru.ru_utime.tv_sec, ru.ru_utime.tv_usec * 1000};
    if (creation) to_filetime(z, creation, false);
    if (exit_) to_filetime(z, exit_, false);
    if (kernel) to_filetime(k, kernel, false);
    if (user) to_filetime(u, user, false);
    return TRUE;
}
HANDLE CreateWaitableTimerExW(SECURITY_ATTRIBUTES*, LPCWSTR, DWORD, DWORD) { return new Handle(kTimer); }
BOOL SetWaitableTimerEx(HANDLE t, const LARGE_INTEGER* due, LONG, PTIMERAPCROUTINE, LPVOID, PREASON_CONTEXT, ULONG) {
    Handle* h = H(t);
    if (!h || h->kind != kTimer) return fail(EBADF);
    // negative: relative, in 100 ns units; positive: absolute FILETIME (UTC)
    if (due->QuadPart < 0) {
        h->due_ns = mono_ns() + (-due->QuadPart) * 100;
    } else {
        FILETIME now;
        GetSystemTimePreciseAsFileTime(&now);
        const int64_t n = int64_t((uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime);
        h->due_ns = mono_ns() + (due->QuadPart - n) * 100;
    }
    return TRUE;
}
BOOL SetWaitableTimer(HANDLE t, const LARGE_INTEGER* due, LONG period, PTIMERAPCROUTINE apc, LPVOID arg, BOOL) {
    return SetWaitableTimerEx(t, due, period, apc, arg, nullptr, 0);
}
unsigned timeBeginPeriod(unsigned) { return 0; }
unsigned timeEndPeriod(unsigned) { return 0; }

HANDLE CreateFileA(LPCSTR path, DWORD access, DWORD, SECURITY_ATTRIBUTES*, DWORD disposition, DWORD, HANDLE) {
    int fl = (access & GENERIC_WRITE) ? ((access & GENERIC_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    switch (disposition) {
    case CREATE_NEW: fl |= O_CREAT | O_EXCL; break;
    case CREATE_ALWAYS: fl |= O_CREAT | O_TRUNC; break;
    case OPEN_ALWAYS: fl |= O_CREAT; break;
    case TRUNCATE_EXISTING: fl |= O_TRUNC; break;
    default: break;
    }
    const int fd = open(path, fl | O_CLOEXEC, 0644);
    if (fd < 0) {
        fail(errno);
        return INVALID_HANDLE_VALUE;
    }
    Handle* h = new Handle(kFile);
    h->fd = fd;
    return h;
}
BOOL ReadFile(HANDLE hh, LPVOID buf, DWORD n, LPDWORD got, void*) {
    Handle* h = H(hh);
    if (!h || h->kind != kFile) return fail(EBADF);
    size_t done = 0;
    while (done < n) {
        const ssize_t r = read(h->fd, static_cast<char*>(buf) + done, n - done);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) {
            if (got) *got = DWORD(done);
            return fail(errno);
        }
        if (r == 0) break;
        done += size_t(r);
    }
    if (got) *got = DWORD(done);
    return TRUE;
}
BOOL WriteFile(HANDLE hh, LPCVOID buf, DWORD n, LPDWORD put, void*) {
    Handle* h = H(hh);
    if (!h || h->kind != kFile) return fail(EBADF);
    size_t done = 0;
    while (done < n) {
        const ssize_t r = write(h->fd, static_cast<const char*>(buf) + done, n - done);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) {
            if (put) *put = DWORD(done);
            return fail(errno);
        }
        done += size_t(r);
    }
    if (put) *put = DWORD(done);
    return TRUE;
}
BOOL FlushFileBuffers(HANDLE hh) {
    Handle* h = H(hh);
    return h && h->kind == kFile && fsync(h->fd) == 0;
}
BOOL CloseHandle(HANDLE hh) {
    Handle* h = H(hh);
    if (!h) return fail(EBADF);
    if (h->kind == kFile) close(h->fd);
    if (h->kind == kThread) pthread_detach(h->th);
    delete h;
    return TRUE;
}
DWORD GetFileAttributesA(LPCSTR path) {
    struct stat st;
    if (stat(path, &st) != 0) {
        fail(errno);
        return INVALID_FILE_ATTRIBUTES;
    }
    DWORD a = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    if (!(st.st_mode & S_IWUSR)) a |= FILE_ATTRIBUTE_READONLY;
    return a;
}
BOOL GetFileAttributesExA(LPCSTR path, GET_FILEEX_INFO_LEVELS, LPVOID out) {
    struct stat st;
    if (stat(path, &st) != 0) return fail(errno);
    auto* d = static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(out);
    std::memset(d, 0, sizeof *d);
    d->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    d->nFileSizeHigh = DWORD(uint64_t(st.st_size) >> 32);
    d->nFileSizeLow = DWORD(uint64_t(st.st_size));
    to_filetime(st.st_mtim, &d->ftLastWriteTime, true);
    to_filetime(st.st_ctim, &d->ftCreationTime, true);
    to_filetime(st.st_atim, &d->ftLastAccessTime, true);
    return TRUE;
}
BOOL SetFileAttributesA(LPCSTR path, DWORD attrs) {
    struct stat st;
    if (stat(path, &st) != 0) return fail(errno);
    const mode_t m = (attrs & FILE_ATTRIBUTE_READONLY) ? (st.st_mode & ~mode_t(0222)) : (st.st_mode | S_IWUSR);
    return chmod(path, m) == 0 ? TRUE : fail(errno);
}
BOOL CreateDirectoryA(LPCSTR path, SECURITY_ATTRIBUTES*) { return mkdir(path, 0755) == 0 ? TRUE : fail(errno); }
BOOL CopyFileA(LPCSTR from, LPCSTR to, BOOL fail_if_exists) {
    const int in = open(from, O_RDONLY | O_CLOEXEC);
    if (in < 0) return fail(errno);
    const int out = open(to, O_WRONLY | O_CREAT | O_CLOEXEC | (fail_if_exists ? O_EXCL : O_TRUNC), 0644);
    if (out < 0) {
        const int e = errno;
        close(in);
        return fail(e);
    }
    char buf[1 << 16];
    ssize_t r;
    bool ok = true;
    while ((r = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, size_t(r)) != r) {
            ok = false;
            break;
        }
    if (r < 0) ok = false;
    const int e = errno;
    close(in);
    close(out);
    return ok ? TRUE : fail(e);
}
BOOL DeleteFileA(LPCSTR path) { return unlink(path) == 0 ? TRUE : fail(errno); }
BOOL MoveFileExA(LPCSTR from, LPCSTR to, DWORD) { return rename(from, to) == 0 ? TRUE : fail(errno); }
DWORD GetFullPathNameA(LPCSTR path, DWORD n, LPSTR out, LPSTR* file_part) {
    char buf[PATH_MAX * 2];
    if (path[0] == '/') {
        std::snprintf(buf, sizeof buf, "%s", path);
    } else {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof cwd)) return fail(errno), 0;
        std::snprintf(buf, sizeof buf, "%s/%s", cwd, path);
    }
    const size_t len = std::strlen(buf);
    if (len + 1 > n) return DWORD(len + 1);
    std::memcpy(out, buf, len + 1);
    if (file_part) {
        char* s = std::strrchr(out, '/');
        *file_part = s ? s + 1 : out;
    }
    return DWORD(len);
}
DWORD GetModuleFileNameA(HMODULE, LPSTR out, DWORD n) {
#ifdef __ANDROID__
    return DWORD(std::snprintf(out, n, "%s", ffcc::droid::library()));
#endif
    const ssize_t r = readlink("/proc/self/exe", out, n ? n - 1 : 0);
    if (r < 0) return fail(errno), 0;
    out[r] = 0;
    return DWORD(r);
}
HMODULE GetModuleHandleA(LPCSTR name) { return name ? nullptr : static_cast<HMODULE>(&__ehdr_start); }
HMODULE GetModuleHandleW(LPCWSTR name) { return name ? nullptr : static_cast<HMODULE>(&__ehdr_start); }
unsigned GetWindowsDirectoryA(LPSTR out, unsigned n) {
    if (n) out[0] = 0;
    return 0;
}
DWORD GetEnvironmentVariableA(LPCSTR name, LPSTR out, DWORD n) {
    const char* v = std::getenv(name);
    if (!v) {
        t_last_error = 203;   // ERROR_ENVVAR_NOT_FOUND
        return 0;
    }
    const size_t len = std::strlen(v);
    if (len + 1 > n) return DWORD(len + 1);
    std::memcpy(out, v, len + 1);
    return DWORD(len);
}
DWORD GetLastError(void) { return t_last_error; }
void SetLastError(DWORD e) { t_last_error = e; }
HANDLE GetCurrentProcess(void) { return reinterpret_cast<HANDLE>(intptr_t(-1)); }
HANDLE GetCurrentThread(void) { return reinterpret_cast<HANDLE>(intptr_t(-2)); }
DWORD GetCurrentThreadId(void) { return DWORD(syscall(SYS_gettid)); }
DWORD GetCurrentProcessId(void) { return DWORD(getpid()); }

HANDLE CreateThread(SECURITY_ATTRIBUTES*, SIZE_T stack, LPTHREAD_START_ROUTINE fn, LPVOID arg, DWORD, LPDWORD id) {
    Handle* h = new Handle(kThread);
    h->manual = true;
    h->fn = fn;
    h->arg = arg;
    pthread_attr_t at;
    pthread_attr_init(&at);
    if (stack) pthread_attr_setstacksize(&at, stack < 65536 ? 65536 : stack);
    const int e = pthread_create(&h->th, &at, thread_main, h);
    pthread_attr_destroy(&at);
    if (e) {
        delete h;
        fail(e);
        return nullptr;
    }
    if (id) *id = 0;
    return h;
}
HANDLE CreateEventA(SECURITY_ATTRIBUTES*, BOOL manual_reset, BOOL initial, LPCSTR) {
    Handle* h = new Handle(kEvent);
    h->manual = manual_reset;
    h->signaled = initial;
    return h;
}
BOOL SetEvent(HANDLE hh) {
    Handle* h = H(hh);
    if (!h) return fail(EBADF);
    pthread_mutex_lock(&h->m);
    h->signaled = true;
    pthread_cond_broadcast(&h->c);
    pthread_mutex_unlock(&h->m);
    return TRUE;
}
BOOL ResetEvent(HANDLE hh) {
    Handle* h = H(hh);
    if (!h) return fail(EBADF);
    pthread_mutex_lock(&h->m);
    h->signaled = false;
    pthread_mutex_unlock(&h->m);
    return TRUE;
}
DWORD WaitForSingleObject(HANDLE hh, DWORD ms) {
    Handle* h = H(hh);
    if (!h) return fail(EBADF), WAIT_FAILED;
    if (h->kind == kTimer) {   // sleeps to the due time (absolute on CLOCK_MONOTONIC)
        if (!h->due_ns) return WAIT_OBJECT_0;
        const int64_t until = h->due_ns, now = mono_ns();
        if (ms != INFINITE && until - now > int64_t(ms) * 1000000ll) {
            Sleep(ms);
            return WAIT_TIMEOUT;
        }
        timespec ts{time_t(until / 1000000000ll), long(until % 1000000000ll)};
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
        h->due_ns = 0;
        return WAIT_OBJECT_0;
    }
    return wait_event(h, ms);
}
void InitializeCriticalSection(LPCRITICAL_SECTION cs) {
    auto* m = new pthread_mutex_t;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
    cs->impl = m;
}
void EnterCriticalSection(LPCRITICAL_SECTION cs) { pthread_mutex_lock(static_cast<pthread_mutex_t*>(cs->impl)); }
void LeaveCriticalSection(LPCRITICAL_SECTION cs) { pthread_mutex_unlock(static_cast<pthread_mutex_t*>(cs->impl)); }
BOOL TryEnterCriticalSection(LPCRITICAL_SECTION cs) { return pthread_mutex_trylock(static_cast<pthread_mutex_t*>(cs->impl)) == 0; }
void DeleteCriticalSection(LPCRITICAL_SECTION cs) {
    auto* m = static_cast<pthread_mutex_t*>(cs->impl);
    if (m) {
        pthread_mutex_destroy(m);
        delete m;
    }
    cs->impl = nullptr;
}
// SRWLOCK: a word lock (0 free, 1 held), statically initializable like SRWLOCK_INIT; exclusive only
// (the shared calls take it exclusively: correct, never concurrent readers)
void InitializeSRWLock(PSRWLOCK l) { l->Ptr = nullptr; }
BOOL TryAcquireSRWLockExclusive(PSRWLOCK l) {
    void* expect = nullptr;
    return __atomic_compare_exchange_n(&l->Ptr, &expect, reinterpret_cast<void*>(1), false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
void AcquireSRWLockExclusive(PSRWLOCK l) {
    for (unsigned spins = 0; !TryAcquireSRWLockExclusive(l); ++spins)
        if (spins > 64) sched_yield();
}
void ReleaseSRWLockExclusive(PSRWLOCK l) { __atomic_store_n(&l->Ptr, nullptr, __ATOMIC_RELEASE); }
void AcquireSRWLockShared(PSRWLOCK l) { AcquireSRWLockExclusive(l); }
void ReleaseSRWLockShared(PSRWLOCK l) { ReleaseSRWLockExclusive(l); }

LPVOID VirtualAlloc(LPVOID at, SIZE_T size, DWORD type, DWORD protect) {
    if (!(type & (MEM_RESERVE | MEM_COMMIT))) return fail(EINVAL), nullptr;
    if (at && !(type & MEM_RESERVE)) {   // commit inside an existing reservation: make it accessible
        return mprotect(at, size, prot_of(protect)) == 0 ? at : (fail(errno), nullptr);
    }
    const int prot = (type & MEM_COMMIT) ? prot_of(protect) : PROT_NONE;
    const int fl = MAP_PRIVATE | MAP_ANONYMOUS | (at ? MAP_FIXED_NOREPLACE : 0) | ((type & MEM_COMMIT) ? 0 : MAP_NORESERVE);
    void* p = mmap(at, size, prot, fl, -1, 0);
    if (p == MAP_FAILED) return fail(errno), nullptr;
    if (at && p != at) {   // an old kernel ignoring MAP_FIXED_NOREPLACE
        munmap(p, size);
        return fail(EEXIST), nullptr;
    }
    {
        std::lock_guard<std::mutex> g(g_maps_m);
        g_maps.clear();
        allocs()[reinterpret_cast<uintptr_t>(p)] = size;
    }
    return p;
}
BOOL VirtualFree(LPVOID p, SIZE_T size, DWORD type) {
    if (type & MEM_DECOMMIT) return madvise(p, size, MADV_DONTNEED) == 0 && mprotect(p, size, PROT_NONE) == 0;
    // MEM_RELEASE: the whole allocation, by the size it was made with. /proc/self/maps can't tell it: the kernel
    // joins anonymous mappings side by side, and freeing up to the joined end takes other people's memory along.
    std::lock_guard<std::mutex> g(g_maps_m);
    const auto it = allocs().find(reinterpret_cast<uintptr_t>(p));
    if (it == allocs().end()) return fail(EINVAL);
    size = it->second;
    allocs().erase(it);   // before the unmapping: the address may be handed out again at once
    const bool ok = munmap(p, size) == 0;
    g_maps.clear();
    return ok ? TRUE : fail(errno);
}
BOOL VirtualProtect(LPVOID p, SIZE_T size, DWORD protect, DWORD* old) {
    if (old) {
        std::lock_guard<std::mutex> g(g_maps_m);
        const Map* m = find_map(reinterpret_cast<uintptr_t>(p));
        if (!m) {
            read_maps();
            m = find_map(reinterpret_cast<uintptr_t>(p));
        }
        *old = m ? m->prot : PAGE_READWRITE;
    }
    const uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~page_mask();
    const bool ok = mprotect(reinterpret_cast<void*>(a), size + (reinterpret_cast<uintptr_t>(p) - a), prot_of(protect)) == 0;
    std::lock_guard<std::mutex> g(g_maps_m);
    g_maps.clear();
    return ok ? TRUE : fail(errno);
}
SIZE_T VirtualQuery(LPCVOID p, MEMORY_BASIC_INFORMATION* out, SIZE_T n) {
    if (n < sizeof *out) return 0;
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    std::lock_guard<std::mutex> g(g_maps_m);
    const Map* m = find_map(a);
    if (!m) {   // the cache may be stale: re-read once
        read_maps();
        m = find_map(a);
    }
    std::memset(out, 0, sizeof *out);
    const uintptr_t page = a & ~page_mask();
    if (!m) {   // a free region up to the next mapping
        uintptr_t next = ~uintptr_t(0);
        for (const Map& x : g_maps)
            if (x.lo > a && x.lo < next) next = x.lo;
        out->BaseAddress = reinterpret_cast<PVOID>(page);
        out->RegionSize = next - page;
        out->State = MEM_FREE;
        out->Protect = PAGE_NOACCESS;
        return sizeof *out;
    }
    out->BaseAddress = reinterpret_cast<PVOID>(page);
    out->AllocationBase = reinterpret_cast<PVOID>(m->alloc);
    out->AllocationProtect = m->prot;
    out->RegionSize = m->hi - page;
    out->State = m->prot == PAGE_NOACCESS ? MEM_RESERVE : MEM_COMMIT;
    out->Protect = m->prot;
    out->Type = m->type;
    return sizeof *out;
}
unsigned GetWriteWatch(DWORD, PVOID, SIZE_T, PVOID*, ULONG_PTR* count, ULONG*) {
    if (count) *count = 0;
    t_last_error = ERROR_NOT_SUPPORTED;
    return 1;   // failure (Win32 returns 0 on success)
}
unsigned ResetWriteWatch(LPVOID, SIZE_T) {
    t_last_error = ERROR_NOT_SUPPORTED;
    return 1;
}

LPVOID CreateFiberEx(SIZE_T, SIZE_T reserve, DWORD, LPFIBER_START_ROUTINE fn, LPVOID arg) {
    const size_t guard = page_mask() + 1;
    const size_t size = (((reserve ? reserve : (1u << 20)) + page_mask()) & ~page_mask()) + guard;
    void* st = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (st == MAP_FAILED) return fail(errno), nullptr;
    mprotect(st, guard, PROT_NONE);   // a guard page under the stack
    Fiber* f = new Fiber;
    f->stack = st;
    f->stack_size = size;
    f->fn = fn;
    f->arg = arg;
    auto* top = reinterpret_cast<uint64_t*>((reinterpret_cast<uintptr_t>(st) + size) & ~uintptr_t(15));
    f->tib.StackBase = top;
    f->tib.StackLimit = static_cast<char*>(st) + guard;
    f->tib.FiberData = arg;
    f->tib.Self = &f->tib;
#if defined(__ANDROID__)
    top -= 16;   // what a call into Java may read above its caller (android_java.cpp)
#endif
#if defined(__aarch64__)
    // the frame ffcc_lite_switch loads (arm64_switch.h): x19 (= f), ..., x30 (the entry), d8-d15, FPCR
    uint64_t* sp = top - FFCC_ARM64_FRAME / 8;
    std::memset(sp, 0, FFCC_ARM64_FRAME);
    sp[0] = reinterpret_cast<uint64_t>(f);
    sp[11] = reinterpret_cast<uint64_t>(&ffcc_lite_fiber_entry);
    __asm__ volatile("mrs %0, fpcr" : "=r"(sp[20]));
#else
    // the frame ffcc_lite_switch pops: MXCSR/x87 CW, r15, r14, r13, r12 (= f), rbx, rbp, return address
    uint64_t* sp = top - 9;
    uint32_t csr[2];
    __asm__ volatile("stmxcsr %0\n fnstcw %1" : "=m"(csr[0]), "=m"(csr[1]));
    sp[0] = uint64_t(csr[0]) | (uint64_t(csr[1] & 0xFFFF) << 32);
    sp[1] = 0;                                    // r15
    sp[2] = 0;                                    // r14
    sp[3] = 0;                                    // r13
    sp[4] = reinterpret_cast<uint64_t>(f);        // r12
    sp[5] = 0;                                    // rbx
    sp[6] = 0;                                    // rbp
    sp[7] = reinterpret_cast<uint64_t>(&ffcc_lite_fiber_entry);
    sp[8] = 0;
#endif
    f->sp = sp;
    return f;
}
LPVOID CreateFiber(SIZE_T stack, LPFIBER_START_ROUTINE fn, LPVOID arg) { return CreateFiberEx(0, stack, 0, fn, arg); }
LPVOID ConvertThreadToFiberEx(LPVOID arg, DWORD) {
    if (t_fiber) return t_fiber;
    Fiber* f = new Fiber;
    f->arg = arg;
    pthread_attr_t at;
    void* lo = nullptr;
    size_t sz = 0;
    if (pthread_getattr_np(pthread_self(), &at) == 0) {
        pthread_attr_getstack(&at, &lo, &sz);
        pthread_attr_destroy(&at);
    }
    f->tib.StackLimit = lo;
    f->tib.StackBase = static_cast<char*>(lo) + sz;
    f->tib.FiberData = arg;
    f->tib.Self = &f->tib;
    t_fiber = f;
    return f;
}
LPVOID ConvertThreadToFiber(LPVOID arg) { return ConvertThreadToFiberEx(arg, 0); }
void SwitchToFiber(LPVOID to) {
    Fiber* from = t_fiber;
    Fiber* f = static_cast<Fiber*>(to);
    if (!from) from = static_cast<Fiber*>(ConvertThreadToFiber(nullptr));
    if (from == f) return;
    t_fiber = f;
    ffcc_lite_switch(&from->sp, f->sp);
    t_fiber = from;
}
void DeleteFiber(LPVOID p) {
    Fiber* f = static_cast<Fiber*>(p);
    if (!f) return;
    if (f->stack) munmap(f->stack, f->stack_size);
    if (t_fiber == f) t_fiber = nullptr;
    delete f;
}
LPVOID GetCurrentFiber(void) { return t_fiber; }
BOOL IsThreadAFiber(void) { return t_fiber != nullptr; }
NT_TIB* ffcc_lite_current_tib(void) {
    if (!t_fiber) ConvertThreadToFiber(nullptr);
    return &t_fiber->tib;
}

WORD RtlCaptureStackBackTrace(DWORD skip, DWORD n, PVOID* out, DWORD* hash) {
    void* buf[256];
    int got = backtrace(buf, 256);
    DWORD k = 0;
    for (int i = int(skip) + 1; i < got && k < n; ++i) out[k++] = buf[i];
    if (hash) *hash = 0;
    return WORD(k);
}

namespace {
struct Seg {
    uintptr_t lo, hi;
    bool w;
};
int image_segs(Seg* out, int max) {
    struct Ctx {
        Seg* out;
        int max, n;
    } c{out, max, 0};
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* p) -> int {
        auto* c = static_cast<Ctx*>(p);
#if defined(__ANDROID__)
        bool ours = false;   // libffcc.so is one library among many: the one that holds the ELF header's symbol
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const ElfW(Phdr)& ph = info->dlpi_phdr[i];
            const uintptr_t at = info->dlpi_addr + ph.p_vaddr;
            ours |= ph.p_type == PT_LOAD && uintptr_t(&__ehdr_start) >= at && uintptr_t(&__ehdr_start) < at + ph.p_memsz;
        }
        if (!ours) return 0;
#else
        if (info->dlpi_name && info->dlpi_name[0]) return 0;   // the exe is the one without a name
#endif
        for (int i = 0; i < info->dlpi_phnum && c->n < c->max; ++i) {
            const ElfW(Phdr)& ph = info->dlpi_phdr[i];
            if (ph.p_type != PT_LOAD) continue;
            const uintptr_t lo = (info->dlpi_addr + ph.p_vaddr) & ~page_mask();
            const uintptr_t hi = (info->dlpi_addr + ph.p_vaddr + ph.p_memsz + page_mask()) & ~page_mask();
            c->out[c->n++] = {lo, hi, (ph.p_flags & PF_W) != 0};
        }
        return 1;
    }, &c);
    return c.n;
}
}  // namespace
size_t ffcc_lite_image_size(void) {
    Seg s[16];
    const int n = image_segs(s, 16);
    uintptr_t hi = 0;
    for (int i = 0; i < n; ++i) hi = s[i].hi > hi ? s[i].hi : hi;
    return hi ? size_t(hi - uintptr_t(&__ehdr_start)) : 0;
}
int ffcc_lite_image_writable(unsigned char** base, size_t* size, int max) {
    Seg s[16];
    const int n = image_segs(s, 16);
    int k = 0;
    for (int i = 0; i < n && k < max; ++i)
        if (s[i].w) {
            base[k] = reinterpret_cast<unsigned char*>(s[i].lo);
            size[k++] = s[i].hi - s[i].lo;
        }
    return k;
}

namespace {
PVECTORED_EXCEPTION_HANDLER g_veh[8];
std::atomic<int> g_nveh{0};
}  // namespace
PVOID AddVectoredExceptionHandler(ULONG, PVECTORED_EXCEPTION_HANDLER h) {
    const int i = g_nveh.load();
    if (i >= 8) return nullptr;
    g_veh[i] = h;
    g_nveh.store(i + 1);
    return reinterpret_cast<PVOID>(h);
}
ULONG RemoveVectoredExceptionHandler(PVOID h) {
    for (int i = 0; i < g_nveh.load(); ++i)
        if (reinterpret_cast<PVOID>(g_veh[i]) == h) g_veh[i] = nullptr;
    return 1;
}
LONG ffcc_lite_dispatch_access_violation(uintptr_t pc, int access, uintptr_t addr) {
    EXCEPTION_RECORD rec{};
    rec.ExceptionCode = EXCEPTION_ACCESS_VIOLATION;
    rec.ExceptionAddress = reinterpret_cast<PVOID>(pc);
    rec.NumberParameters = 2;
    rec.ExceptionInformation[0] = ULONG_PTR(access);
    rec.ExceptionInformation[1] = addr;
    EXCEPTION_POINTERS ep{&rec, nullptr};
    for (int i = 0; i < g_nveh.load(); ++i)
        if (g_veh[i] && g_veh[i](&ep) == EXCEPTION_CONTINUE_EXECUTION) return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}

// The Microsoft CRT's in-place ASCII case mappings the game calls (mes.cpp; game/include/string.h
// declares them); glibc has none
char* strupr(char* s) {
    for (char* p = s; *p; ++p)
        if (*p >= 'a' && *p <= 'z') *p = char(*p - 'a' + 'A');
    return s;
}
char* strlwr(char* s) {
    for (char* p = s; *p; ++p)
        if (*p >= 'A' && *p <= 'Z') *p = char(*p - 'A' + 'a');
    return s;
}

}  // extern "C"
#endif
