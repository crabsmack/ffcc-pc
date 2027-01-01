/* port/compat/linux/win/windows.h: the Win32 subset the port's own files use, over POSIX, for the
 * Linux build only. tools/linux/inwsl.py puts this directory on the port files' include
 * path (-isystem), so `#include <windows.h>` in a port file finds it there; the Windows build never
 * sees it. Implementations: port/compat/linux/win32_lite.cpp (Linux-only, skipped by the Windows
 * build). What is here is what the port calls, with the Win32 semantics those call sites rely on:
 *   time      QueryPerformanceCounter/Frequency (CLOCK_MONOTONIC, ns), GetTickCount, Sleep,
 *             GetSystemTimePreciseAsFileTime, GetProcessTimes, waitable timers (absolute/relative
 *             due times, WaitForSingleObject sleeps to them: clock_nanosleep), timeBegin/EndPeriod
 *   files     CreateFileA/ReadFile/WriteFile/CloseHandle, GetFileAttributes(Ex)A,
 *             SetFileAttributesA, CreateDirectoryA, CopyFileA, GetFullPathNameA, GetModuleFileNameA,
 *             GetWindowsDirectoryA (fails: no Windows dir), GetEnvironmentVariableA, GetLastError
 *   threads   CreateThread, events, WaitForSingleObject, CRITICAL_SECTION, SRWLOCK, Interlocked*,
 *             GetCurrentThreadId/ProcessId
 *   memory    VirtualAlloc (a fixed address: MAP_FIXED_NOREPLACE), VirtualFree, VirtualProtect,
 *             VirtualQuery (/proc/self/maps, cached), GetModuleHandle(nullptr) = the ELF image base;
 *             MEM_WRITE_WATCH / GetWriteWatch are not available (the write-watch probes: Windows)
 *   fibers    CreateFiberEx, ConvertThreadToFiber(Ex), SwitchToFiber, GetCurrentFiber,
 *             IsThreadAFiber, DeleteFiber, NtCurrentTeb()->StackBase (a SysV context switch of the
 *             callee-saved registers; the fiber's TIB holds its stack's top)
 *   stacks    RtlCaptureStackBackTrace (backtrace(3))
 * Anything else is a compile error by design: a call site with no POSIX meaning gets an #ifdef in
 * its own file (SEH, dbghelp, BCrypt, PE headers). */
#ifndef FFCC_LINUX_WIN32_LITE_H
#define FFCC_LINUX_WIN32_LITE_H
#if !defined(__linux__)
#error "port/compat/linux/win/windows.h is the Linux build's stand-in for <windows.h>"
#endif

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WINAPI
#define CALLBACK
#define APIENTRY
#define WINBASEAPI
#define VOID void
typedef int BOOL;
typedef int INT;
typedef unsigned int UINT;
typedef unsigned short USHORT;
typedef unsigned char BOOLEAN;
typedef unsigned char BYTE;
typedef BYTE* PBYTE;
typedef unsigned short WORD;
typedef uint32_t DWORD;
typedef int32_t LONG;
typedef uint32_t ULONG;
typedef int64_t LONG64;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;
typedef uint64_t ULONG64;
typedef uint64_t DWORD64;
typedef uint64_t ULONG_PTR;
typedef ULONG_PTR DWORD_PTR;
typedef ULONG_PTR SIZE_T;
typedef int64_t LONG_PTR;
typedef void* HANDLE;
typedef void* HMODULE;
typedef void* HINSTANCE;
typedef void* PVOID;
typedef void* LPVOID;
typedef const void* LPCVOID;
typedef char CHAR;
typedef const char* LPCSTR;
typedef char* LPSTR;
typedef const wchar_t* LPCWSTR;
typedef DWORD* LPDWORD;
typedef unsigned short WCHAR;
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#define MAX_PATH 260
#define INFINITE 0xFFFFFFFFu
#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT 258u
#define WAIT_FAILED 0xFFFFFFFFu
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
#define FILE_ATTRIBUTE_READONLY 0x1u
#define FILE_ATTRIBUTE_HIDDEN 0x2u
#define FILE_ATTRIBUTE_DIRECTORY 0x10u
#define FILE_ATTRIBUTE_NORMAL 0x80u
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define FILE_SHARE_READ 0x1u
#define FILE_SHARE_WRITE 0x2u
#define FILE_SHARE_DELETE 0x4u
#define CREATE_NEW 1u
#define CREATE_ALWAYS 2u
#define OPEN_EXISTING 3u
#define OPEN_ALWAYS 4u
#define TRUNCATE_EXISTING 5u
#define FILE_FLAG_SEQUENTIAL_SCAN 0x08000000u
#define FILE_FLAG_WRITE_THROUGH 0x80000000u
#define ERROR_SUCCESS 0u
#define ERROR_FILE_NOT_FOUND 2u
#define ERROR_PATH_NOT_FOUND 3u
#define ERROR_ACCESS_DENIED 5u
#define ERROR_INVALID_HANDLE 6u
#define ERROR_NOT_ENOUGH_MEMORY 8u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_ALREADY_EXISTS 183u
#define ERROR_INVALID_ADDRESS 487u
#define ERROR_NOT_SUPPORTED 50u
#define MEM_COMMIT 0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_DECOMMIT 0x4000u
#define MEM_RELEASE 0x8000u
#define MEM_FREE 0x10000u
#define MEM_PRIVATE 0x20000u
#define MEM_MAPPED 0x40000u
#define MEM_IMAGE 0x1000000u
#define MEM_WRITE_WATCH 0x200000u
#define WRITE_WATCH_FLAG_RESET 0x1u
#define PAGE_NOACCESS 0x1u
#define PAGE_READONLY 0x2u
#define PAGE_READWRITE 0x4u
#define PAGE_EXECUTE 0x10u
#define PAGE_EXECUTE_READ 0x20u
#define PAGE_EXECUTE_READWRITE 0x40u
#define PAGE_GUARD 0x100u
#define FIBER_FLAG_FLOAT_SWITCH 0x1u
#define CREATE_WAITABLE_TIMER_MANUAL_RESET 0x1u
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2u
#define TIMER_ALL_ACCESS 0x1F0003u
#define EVENT_ALL_ACCESS 0x1F0003u
#define SRWLOCK_INIT {0}

typedef union _LARGE_INTEGER {
    struct { DWORD LowPart; LONG HighPart; };
    struct { DWORD LowPart; LONG HighPart; } u;
    LONGLONG QuadPart;
} LARGE_INTEGER, *PLARGE_INTEGER;
typedef union _ULARGE_INTEGER {
    struct { DWORD LowPart; DWORD HighPart; };
    struct { DWORD LowPart; DWORD HighPart; } u;
    ULONGLONG QuadPart;
} ULARGE_INTEGER;
typedef struct _FILETIME { DWORD dwLowDateTime; DWORD dwHighDateTime; } FILETIME, *LPFILETIME;
typedef enum _GET_FILEEX_INFO_LEVELS { GetFileExInfoStandard, GetFileExMaxInfoLevel } GET_FILEEX_INFO_LEVELS;
typedef struct _WIN32_FILE_ATTRIBUTE_DATA {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow;
} WIN32_FILE_ATTRIBUTE_DATA;
typedef struct _MEMORY_BASIC_INFORMATION {
    PVOID BaseAddress;
    PVOID AllocationBase;
    DWORD AllocationProtect;
    SIZE_T RegionSize;
    DWORD State;
    DWORD Protect;
    DWORD Type;
} MEMORY_BASIC_INFORMATION;
typedef struct _SECURITY_ATTRIBUTES { DWORD nLength; LPVOID lpSecurityDescriptor; BOOL bInheritHandle; } SECURITY_ATTRIBUTES;
typedef struct _SRWLOCK { void* Ptr; } SRWLOCK, *PSRWLOCK;
typedef struct _CRITICAL_SECTION { void* impl; } CRITICAL_SECTION, *LPCRITICAL_SECTION;
typedef struct _NT_TIB { void* ExceptionList; void* StackBase; void* StackLimit; void* SubSystemTib; void* FiberData;
                         void* ArbitraryUserPointer; struct _NT_TIB* Self; } NT_TIB;
typedef DWORD (*LPTHREAD_START_ROUTINE)(LPVOID);
typedef void (*LPFIBER_START_ROUTINE)(LPVOID);
typedef void (*PTIMERAPCROUTINE)(LPVOID, DWORD, DWORD);
typedef struct _REASON_CONTEXT REASON_CONTEXT, *PREASON_CONTEXT;

/* time */
BOOL QueryPerformanceCounter(LARGE_INTEGER* c);
BOOL QueryPerformanceFrequency(LARGE_INTEGER* f);
DWORD GetTickCount(void);
ULONGLONG GetTickCount64(void);
void Sleep(DWORD ms);
void GetSystemTimePreciseAsFileTime(LPFILETIME t);
void GetSystemTimeAsFileTime(LPFILETIME t);
BOOL GetProcessTimes(HANDLE p, LPFILETIME creation, LPFILETIME exit_, LPFILETIME kernel, LPFILETIME user);
HANDLE CreateWaitableTimerExW(SECURITY_ATTRIBUTES* sa, LPCWSTR name, DWORD flags, DWORD access);
BOOL SetWaitableTimerEx(HANDLE t, const LARGE_INTEGER* due, LONG period, PTIMERAPCROUTINE apc, LPVOID arg,
                        PREASON_CONTEXT wake, ULONG delay);
BOOL SetWaitableTimer(HANDLE t, const LARGE_INTEGER* due, LONG period, PTIMERAPCROUTINE apc, LPVOID arg, BOOL resume);
unsigned timeBeginPeriod(unsigned ms);
unsigned timeEndPeriod(unsigned ms);

/* files and the process */
HANDLE CreateFileA(LPCSTR path, DWORD access, DWORD share, SECURITY_ATTRIBUTES* sa, DWORD disposition, DWORD flags,
                   HANDLE tmpl);
BOOL ReadFile(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, void* overlapped);
BOOL WriteFile(HANDLE h, LPCVOID buf, DWORD n, LPDWORD put, void* overlapped);
BOOL FlushFileBuffers(HANDLE h);
BOOL CloseHandle(HANDLE h);
DWORD GetFileAttributesA(LPCSTR path);
BOOL GetFileAttributesExA(LPCSTR path, GET_FILEEX_INFO_LEVELS level, LPVOID out);
BOOL SetFileAttributesA(LPCSTR path, DWORD attrs);
BOOL CreateDirectoryA(LPCSTR path, SECURITY_ATTRIBUTES* sa);
BOOL CopyFileA(LPCSTR from, LPCSTR to, BOOL fail_if_exists);
BOOL DeleteFileA(LPCSTR path);
BOOL MoveFileExA(LPCSTR from, LPCSTR to, DWORD flags);
#define MOVEFILE_REPLACE_EXISTING 0x1u
DWORD GetFullPathNameA(LPCSTR path, DWORD n, LPSTR out, LPSTR* file_part);
DWORD GetModuleFileNameA(HMODULE m, LPSTR out, DWORD n);
HMODULE GetModuleHandleA(LPCSTR name);
HMODULE GetModuleHandleW(LPCWSTR name);
unsigned GetWindowsDirectoryA(LPSTR out, unsigned n);
DWORD GetEnvironmentVariableA(LPCSTR name, LPSTR out, DWORD n);
DWORD GetLastError(void);
void SetLastError(DWORD e);
HANDLE GetCurrentProcess(void);
HANDLE GetCurrentThread(void);
DWORD GetCurrentThreadId(void);
DWORD GetCurrentProcessId(void);

/* threads and sync */
HANDLE CreateThread(SECURITY_ATTRIBUTES* sa, SIZE_T stack, LPTHREAD_START_ROUTINE fn, LPVOID arg, DWORD flags, LPDWORD id);
HANDLE CreateEventA(SECURITY_ATTRIBUTES* sa, BOOL manual_reset, BOOL initial, LPCSTR name);
BOOL SetEvent(HANDLE e);
BOOL ResetEvent(HANDLE e);
DWORD WaitForSingleObject(HANDLE h, DWORD ms);
void InitializeCriticalSection(LPCRITICAL_SECTION cs);
void EnterCriticalSection(LPCRITICAL_SECTION cs);
void LeaveCriticalSection(LPCRITICAL_SECTION cs);
BOOL TryEnterCriticalSection(LPCRITICAL_SECTION cs);
void DeleteCriticalSection(LPCRITICAL_SECTION cs);
void InitializeSRWLock(PSRWLOCK l);
void AcquireSRWLockExclusive(PSRWLOCK l);
void ReleaseSRWLockExclusive(PSRWLOCK l);
BOOL TryAcquireSRWLockExclusive(PSRWLOCK l);
void AcquireSRWLockShared(PSRWLOCK l);
void ReleaseSRWLockShared(PSRWLOCK l);
static inline LONG InterlockedIncrement(LONG volatile* p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedDecrement(LONG volatile* p) { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
static inline LONG64 InterlockedIncrement64(LONG64 volatile* p) { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedExchange(LONG volatile* p, LONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
static inline LONG InterlockedCompareExchange(LONG volatile* p, LONG v, LONG cmp) {
    __atomic_compare_exchange_n(p, &cmp, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return cmp;
}
static inline LONG InterlockedExchangeAdd(LONG volatile* p, LONG v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }

/* memory */
LPVOID VirtualAlloc(LPVOID at, SIZE_T size, DWORD type, DWORD protect);
BOOL VirtualFree(LPVOID p, SIZE_T size, DWORD type);
BOOL VirtualProtect(LPVOID p, SIZE_T size, DWORD protect, DWORD* old);
SIZE_T VirtualQuery(LPCVOID p, MEMORY_BASIC_INFORMATION* out, SIZE_T n);
unsigned GetWriteWatch(DWORD flags, PVOID base, SIZE_T size, PVOID* addrs, ULONG_PTR* count, ULONG* granularity);
unsigned ResetWriteWatch(LPVOID base, SIZE_T size);

/* fibers */
LPVOID CreateFiberEx(SIZE_T commit, SIZE_T reserve, DWORD flags, LPFIBER_START_ROUTINE fn, LPVOID arg);
LPVOID CreateFiber(SIZE_T stack, LPFIBER_START_ROUTINE fn, LPVOID arg);
LPVOID ConvertThreadToFiber(LPVOID arg);
LPVOID ConvertThreadToFiberEx(LPVOID arg, DWORD flags);
void SwitchToFiber(LPVOID fiber);
void DeleteFiber(LPVOID fiber);
LPVOID GetCurrentFiber(void);
BOOL IsThreadAFiber(void);
NT_TIB* ffcc_lite_current_tib(void);
#define NtCurrentTeb() ((void*)ffcc_lite_current_tib())

/* the ELF image in place of a PE's headers (call sites that walk IMAGE_SECTION_HEADERs take these
 * under __linux__): the exe's extent from its base, and its writable PT_LOAD segments, page-rounded */
size_t ffcc_lite_image_size(void);
int ffcc_lite_image_writable(unsigned char** base, size_t* size, int max);
#if defined(__aarch64__)
static inline void YieldProcessor(void) { __asm__ volatile("yield"); }
#else
static inline void YieldProcessor(void) { __builtin_ia32_pause(); }
#endif

/* stacks */
WORD RtlCaptureStackBackTrace(DWORD skip, DWORD n, PVOID* out, DWORD* hash);

/* vectored handlers for access violations only (the ARAM write faults): port/compat/linux/debug.cpp's
 * SIGSEGV handler offers each fault to them first (ffcc_lite_dispatch_access_violation); a handler
 * sees ExceptionInformation[0] = 0 read / 1 write / 8 execute and [1] = the address, and its
 * EXCEPTION_CONTINUE_EXECUTION resumes the faulting instruction. No CONTEXT. */
#define EXCEPTION_ACCESS_VIOLATION 0xC0000005u
#define EXCEPTION_CONTINUE_EXECUTION (-1)
#define EXCEPTION_CONTINUE_SEARCH 0
typedef struct _EXCEPTION_RECORD {
    DWORD ExceptionCode;
    DWORD ExceptionFlags;
    struct _EXCEPTION_RECORD* ExceptionRecord;
    PVOID ExceptionAddress;
    DWORD NumberParameters;
    ULONG_PTR ExceptionInformation[15];
} EXCEPTION_RECORD;
typedef struct _EXCEPTION_POINTERS { EXCEPTION_RECORD* ExceptionRecord; void* ContextRecord; } EXCEPTION_POINTERS;
typedef LONG (*PVECTORED_EXCEPTION_HANDLER)(EXCEPTION_POINTERS*);
PVOID AddVectoredExceptionHandler(ULONG first, PVECTORED_EXCEPTION_HANDLER h);
ULONG RemoveVectoredExceptionHandler(PVOID h);
LONG ffcc_lite_dispatch_access_violation(uintptr_t pc, int access, uintptr_t addr);

#ifdef __cplusplus
}
#endif
#endif
