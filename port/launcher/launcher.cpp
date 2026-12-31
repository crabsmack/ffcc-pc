// port/launcher/launcher.cpp: ffcc-pc.exe, the release package's front door (a minimal launcher, the game's
// output to a log file, the FMA3 check).
//
// The package ships every file that holds a run of the disc's bytes hollowed: ffcc.exe, its DLLs, the pipeline seed. refill.txt says where
// each run's bytes are on the disc (an offset in the ISO) and what each file's SHA-256 must be
// afterwards; it holds no disc bytes. This program:
//   1. checks the CPU (FMA3 + the OS's AVX state: the game is built with -mfma);
//   2. picks the user dir: FFCC_USER_DIR, else <package>\user when the package's folder is
//      writable, else %LOCALAPPDATA%\ffcc-pc. Everything the game writes goes there (saves, config,
//      caches, texture packs, mods, logs, crash reports); uninstall = delete both folders; launcher.log
//      names the logs folder (and the fallback, when taken), and FFCC_USER_DIR_KIND (package | fallback |
//      env) tells the launcher's window which;
//   3. finds the disc: --disc PATH, FFCC_DISC, FFCC_ISO, the user dir's settings.ini `disc=`, else the
//      disc window (X-Men 2's flow: "Your game", Browse..., checked as chosen, CONTINUE
//      refills with a progress bar; also when the known disc is refused, and from the launcher's Change...);
//      checks it as ffcc.exe does (size, then SHA-1 against the pin, the hash cached in
//      <user>\disc-sha1.txt by full path + size + mtime, the same key ffcc.exe reads) and refuses
//      anything but the pinned USA dump (exit 3); an accepted disc is remembered in settings.ini;
//   4. refills the package once from the disc (each file written beside itself, its SHA-256 checked,
//      then moved over the hollowed one; refill.done records the table's hash);
//   4b. on a double-click (no game flags; or --launcher; never --headless or
//      --no-launcher) shows the launcher's window, `bin\ffcc.exe --launcher` (port/online/launcher_ui.h:
//      Play, Online with join codes), and takes the game flags from the plan it writes (closed: exit 0);
//   5. starts bin\ffcc.exe with FFCC_DISC and FFCC_USER_DIR set, its stdout/stderr in
//      <user>\logs\ffcc-<time>.log (ffcc.exe is a windows-subsystem program in the package), its
//      crash report in <user>\logs\crash-<time>.json, the working directory the user dir; and
//      returns its exit code.
// Flags: --headless (no dialogs: messages to stderr and the log only; the game gets FFCC_HEADLESS=1
// unless set), --disc PATH, --check-disc (stop after step 3), --refill-only (stop after step 4); any
// other flag goes to ffcc.exe (the online flags `--netplay lan|hub --seat N --seats M --bind
// HOST:PORT --peer HOST:PORT ...`, port/p6/netcli.h). With --netplay the session's "[netplay]" lines
// (waiting for the others, connected, why it stopped) show in the terminal it was started from, else
// in a console of its own; the game's whole output still goes to its log (read through a pipe here).
// Exit codes: the game's, else 3 refused disc, 21 no disc, 22 refill failed, 23 CPU lacks FMA3,
// 24 the game didn't start, 25 no writable user dir or package, 26 an update is being installed, or couldn't be.
// The launcher's "Update to 1.7" (plan "update"): swap.h moves the files the window downloaded and checked, and this program
// gives way to the new version's; <package>\ffcc-update holds them meanwhile.
//
// No C runtime: this runs before the refill, so it can't import the (refillable) MSVC runtime DLLs,
// and a static CRT would carry tables (ctype maps) that equal the disc's. Win32 only; built by
// tools/port/package.py (clang, -nostdlib, /entry:entry), never by build.py.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <commdlg.h>

#ifndef FFCC_PIN_DISC_SHA1
#error "FFCC_PIN_DISC_SHA1 and FFCC_PIN_DISC_SIZE come from config/pins.toml (tools/port/package.py)"
#endif

extern "C" {
int _fltused = 0;
#pragma function(memset)
void* memset(void* d, int c, size_t n) {
    void* r = d;
    asm volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
    return r;
}
#pragma function(memcpy)
void* memcpy(void* d, const void* s, size_t n) {
    void* r = d;
    asm volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return r;
}
}

namespace {

enum Exit { kOk = 0, kRefused = 3, kNoDisc = 21, kRefill = 22, kCpu = 23, kStart = 24, kWrite = 25, kUpdating = 26 };

// --- small strings (fixed buffers; paths are ANSI, as ffcc.exe's) --------------------------------
constexpr int kPath = 1024;
struct Str {
    char s[kPath * 2];
    int n = 0;
    Str() { s[0] = 0; }
    Str& add(const char* t) {
        while (*t && n < (int)sizeof s - 1) s[n++] = *t++;
        s[n] = 0;
        return *this;
    }
    Str& add(const Str& t) { return add(t.s); }
    Str& add_rel(const char* rel) {   // a package path ("bin/ffcc.exe")
        for (; *rel; ++rel) {
            const char c[2] = {*rel == '/' ? '\\' : *rel, 0};
            add(c);
        }
        return *this;
    }
    Str& num(unsigned long long v) {
        char b[24];
        int i = 0;
        do b[i++] = char('0' + v % 10); while (v /= 10);
        while (i) {
            char c[2] = {b[--i], 0};
            add(c);
        }
        return *this;
    }
    Str& num2(unsigned v) {   // two digits
        char c[3] = {char('0' + v / 10 % 10), char('0' + v % 10), 0};
        return add(c);
    }
};

int slen(const char* s) {
    int n = 0;
    while (s[n]) ++n;
    return n;
}
bool seq(const char* a, const char* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}
bool starts(const char* s, const char* p) {
    while (*p)
        if (*s++ != *p++) return false;
    return true;
}

bool g_headless = false;
HANDLE g_log = nullptr;   // zero-initialised: an INVALID_HANDLE_VALUE initialiser put 8 0xff bytes in .data's zeros (a disc near-run)
// online (--netplay among the game's flags): a console for the session's "[netplay]" lines (the
// terminal it was started from, else a new one; headless: stderr only); the game's output read here
bool g_net = false;
HANDLE g_con = nullptr;
char g_net_last[512];   // the last "[netplay]" line: a stopped session's reason

void write_handle(HANDLE h, const char* s) {
    if (h == INVALID_HANDLE_VALUE || !h) return;
    DWORD w;
    WriteFile(h, s, (DWORD)slen(s), &w, nullptr);
}

void note(const char* s) {
    write_handle(g_log, s);
    write_handle(g_log, "\r\n");
    HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    write_handle(e, "[ffcc-pc] ");
    write_handle(e, s);
    write_handle(e, "\n");
    if (g_con && g_con != e) {
        write_handle(g_con, "[ffcc-pc] ");
        write_handle(g_con, s);
        write_handle(g_con, "\r\n");
    }
}

[[noreturn]] void leave(int code) {
    if (g_log) CloseHandle(g_log);
    ExitProcess(code);
}

void message(const char* msg) {   // (no box in a test of the launcher's: it would wait on the user's screen)
    if (!g_headless && !GetEnvironmentVariableA("FFCC_LAUNCHER_TEST", nullptr, 0))
        MessageBoxA(nullptr, msg, "Final Fantasy Crystal Chronicles (ffcc-pc)", MB_OK | MB_ICONERROR);
}

[[noreturn]] void fail_plain(int code, const char* msg) {
    Str m;
    m.add(msg);
    note(m.add(" (exit ").num(code).add(")").s);
    message(msg);
    leave(code);
}

void swap_give_up();   // swap.h: a new version that can't go on gives way to the old one
[[noreturn]] void fail(int code, const char* msg) {
    Str m;
    m.add(msg);
    note(m.add(" (exit ").num(code).add(")").s);
    message(msg);
    swap_give_up();
    leave(code);
}

// The player chose to stop (the disc window's QUIT): logged, no message box.
[[noreturn]] void quit_quietly(int code, const char* msg) {
    Str m;
    m.add(msg);
    note(m.add(" (exit ").num(code).add(")").s);
    if (g_log) CloseHandle(g_log);
    ExitProcess(code);
}

bool env(const char* name, Str& out) {
    DWORD n = GetEnvironmentVariableA(name, out.s, sizeof out.s);
    if (!n || n >= sizeof out.s) return false;
    out.n = (int)n;
    return true;
}

bool is_dir(const char* p) {
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool writable_dir(const char* dir) {
    CreateDirectoryA(dir, nullptr);
    if (!is_dir(dir)) return false;
    Str t;
    t.add(dir).add("\\.ffcc-pc-write-test");
    HANDLE h = CreateFileA(t.s, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

void* alloc(size_t n) { return HeapAlloc(GetProcessHeap(), 0, n ? n : 1); }
void release(void* p) {
    if (p) HeapFree(GetProcessHeap(), 0, p);
}

// A whole file into memory (+1 NUL); nullptr when it can't be read.
char* slurp(const char* path, unsigned long long& size) {
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart > (1ll << 31)) {
        CloseHandle(h);
        return nullptr;
    }
    char* b = (char*)alloc((size_t)sz.QuadPart + 1);
    DWORD got = 0;
    bool ok = b && ReadFile(h, b, (DWORD)sz.QuadPart, &got, nullptr) && got == (DWORD)sz.QuadPart;
    CloseHandle(h);
    if (!ok) {
        release(b);
        return nullptr;
    }
    b[sz.QuadPart] = 0;
    size = (unsigned long long)sz.QuadPart;
    return b;
}

bool spit(const char* path, const void* data, size_t n) {
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(h, data, (DWORD)n, &w, nullptr) && w == (DWORD)n;
    CloseHandle(h);
    return ok;
}

// --- hashes (BCrypt, as ffcc.exe's SHA-1) ------------------------------------------------------
struct Hasher {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    ULONG len = 0;
    bool ok = false;
    explicit Hasher(LPCWSTR id) {
        ULONG got = 0;
        ok = BCryptOpenAlgorithmProvider(&alg, id, nullptr, 0) == 0 &&
             BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, (PUCHAR)&len, sizeof len, &got, 0) == 0 &&
             BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0;
    }
    void data(const void* p, size_t n) { ok = ok && BCryptHashData(h, (PUCHAR)p, (ULONG)n, 0) == 0; }
    bool hex(char* out) {   // 2 * len + 1
        unsigned char d[64];
        ok = ok && len <= sizeof d && BCryptFinishHash(h, d, len, 0) == 0;
        static const char* x = "0123456789abcdef";
        for (ULONG i = 0; ok && i < len; ++i) out[2 * i] = x[d[i] >> 4], out[2 * i + 1] = x[d[i] & 15];
        out[ok ? 2 * len : 0] = 0;
        return ok;
    }
    ~Hasher() {
        if (h) BCryptDestroyHash(h);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
};

bool sha256_mem(const void* p, size_t n, char* out) {
    Hasher h(BCRYPT_SHA256_ALGORITHM);
    h.data(p, n);
    return h.hex(out);
}

bool sha1_file(const char* path, char* out) {
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    Hasher h(BCRYPT_SHA1_ALGORITHM);
    const DWORD chunk = 8u << 20;
    void* buf = VirtualAlloc(nullptr, chunk, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    DWORD got = 0;
    bool ok = buf != nullptr;
    while (ok && ReadFile(f, buf, chunk, &got, nullptr) && got) h.data(buf, got);
    ok = ok && h.hex(out);
    if (buf) VirtualFree(buf, 0, MEM_RELEASE);
    CloseHandle(f);
    return ok;
}

// --- the CPU ---------------------------------------------------------------------------
bool cpu_fma3() {
    unsigned a = 1, b, c = 0, d;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    const bool osxsave = c & (1u << 27), avx = c & (1u << 28), fma = c & (1u << 12);
    if (!(osxsave && avx && fma)) return false;
    unsigned lo, hi;
    asm volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return (lo & 6) == 6;   // the OS saves the XMM and YMM state
}

// --- the disc (as port/main.cpp check_disc) ----------------------------------------------------
// "" when it is the pin; else why not (into `why`).
bool check_disc(const char* path, const Str& user, Str& why) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fa) || (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        why.add("cannot read ").add(path);
        return false;
    }
    const unsigned long long size = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    const unsigned long long mtime =
        ((unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
    if (size != (unsigned long long)FFCC_PIN_DISC_SIZE) {
        why.add("size ").num(size).add(" is not the pinned disc's ").num((unsigned long long)FFCC_PIN_DISC_SIZE);
        return false;
    }
    static char full[kPath * 2];
    GetFullPathNameA(path, sizeof full, full, nullptr);
    Str key;
    key.add(full).add("|").num(size).add("|").num(mtime);
    Str cache;
    cache.add(user).add("\\disc-sha1.txt");
    char hex[41] = {};
    unsigned long long cn = 0;
    if (char* c = slurp(cache.s, cn)) {
        int sp = -1;
        for (int i = 0; c[i]; ++i)
            if (c[i] == ' ') sp = i;
        if (sp == key.n && sp >= 0 && slen(c + sp + 1) >= 40) {
            c[sp] = 0;
            if (seq(c, key.s)) memcpy(hex, c + sp + 1, 40);
        }
        release(c);
    }
    if (!hex[0]) {
        note("hashing the disc (SHA-1, once; cached in the user dir)");
        if (!sha1_file(path, hex)) {
            why.add("read or hash failed: ").add(path);
            return false;
        }
        Str line;
        line.add(key).add(" ").add(hex);
        spit(cache.s, line.s, line.n);
    }
    if (!seq(hex, FFCC_PIN_DISC_SHA1)) {
        why.add("SHA-1 ").add(hex).add(" is not the pinned USA disc's " FFCC_PIN_DISC_SHA1);
        return false;
    }
    return true;
}

bool pick_disc(Str& out) {
    static char file[kPath * 2];
    file[0] = 0;
    OPENFILENAMEA o{};
    o.lStructSize = sizeof o;
    o.lpstrFilter = "GameCube disc image (*.iso, *.gcm)\0*.iso;*.gcm\0All files\0*.*\0";
    o.lpstrFile = file;
    o.nMaxFile = sizeof file;
    o.lpstrTitle = "Choose your Final Fantasy Crystal Chronicles (USA) disc image";
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameA(&o)) return false;
    out = Str();
    out.add(file);
    return true;
}

// settings.ini: `disc=PATH` (the setting the front door keeps; the launcher's window keeps its options there
// too: their lines stay as they are when the disc is written)
bool settings_disc(const Str& user, Str& out) {
    Str p;
    p.add(user).add("\\settings.ini");
    unsigned long long n = 0;
    char* t = slurp(p.s, n);
    if (!t) return false;
    bool got = false;
    for (char* line = t; *line;) {
        char* end = line;
        while (*end && *end != '\n' && *end != '\r') ++end;
        const char c = *end;
        *end = 0;
        if (starts(line, "disc=") && line[5]) {
            out = Str();
            out.add(line + 5);
            got = true;
        }
        line = c ? end + 1 : end;
    }
    release(t);
    return got;
}

void save_settings(const Str& user, const Str& disc) {
    Str p, head;
    p.add(user).add("\\settings.ini");
    head.add("; ffcc-pc settings (the launcher's; delete to choose the disc again)\r\ndisc=").add(disc).add("\r\n");
    unsigned long long n = 0;
    char* old = slurp(p.s, n);   // the other lines (the window's options), kept
    char* body = (char*)alloc((size_t)head.n + (size_t)n + 2);
    if (!body) {
        release(old);
        return;
    }
    size_t k = 0;
    memcpy(body, head.s, (size_t)head.n);
    k += (size_t)head.n;
    for (char* line = old; line && *line;) {
        char* end = line;
        while (*end && *end != '\n') ++end;
        const size_t len = (size_t)(end - line);
        const bool ours = starts(line, "disc=") || starts(line, "; ffcc-pc settings");
        if (!ours && len && !(len == 1 && *line == '\r')) {
            memcpy(body + k, line, len);
            k += len;
            body[k++] = '\n';
        }
        line = *end ? end + 1 : end;
    }
    spit(p.s, body, k);
    release(body);
    release(old);
}

// --- the refill (refill.txt) --------------------------------------------------------------------
// ffcc-pc refill 1
// disc_size N / disc_sha1 HEX
// file SIZE SHA256 HOLLOW_SHA256 NRUNS REL     then NRUNS lines: run OFF LEN DISC_OFF
// The current line, NUL-terminated (its \r\n or \n cut); p moves to the next line.
char* take_line(char*& p) {
    char* s = p;
    while (*p && *p != '\r' && *p != '\n') ++p;
    if (*p == '\r') *p++ = 0;
    if (*p == '\n') *p++ = 0;
    return s;
}
// The next space-separated token of a line (NUL-terminated); "" at its end.
char* tok(char*& q) {
    while (*q == ' ' || *q == '\t') ++q;
    char* s = q;
    while (*q && *q != ' ' && *q != '\t') ++q;
    if (*q) *q++ = 0;
    return s;
}
// The rest of a line after its leading blanks (a path may hold spaces).
char* rest(char*& q) {
    while (*q == ' ' || *q == '\t') ++q;
    return q;
}
bool u64(const char* s, unsigned long long& v) {
    v = 0;
    if (!*s) return false;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') return false;
        v = v * 10 + unsigned(*s - '0');
    }
    return true;
}

bool read_at(HANDLE iso, unsigned long long off, void* dst, DWORD n) {
    OVERLAPPED o{};
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return ReadFile(iso, dst, n, &got, &o) && got == n;
}

// --- an update's swap (swap.h) -------------------------------------------------------------------------
constexpr const char *kSep = "\\", *kFrontDoor = "ffcc-pc.exe";
constexpr const char* kKept = "ffcc-pc (before the update).exe";   // a running program can be renamed, not replaced
HANDLE g_swap_lock = nullptr;

enum TreeHow { kLook, kFolders, kAll };
int g_patience;   // tenths of a second left for files something holds (swap.h fills it)

bool gone() { return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND; }
bool fs_exists(const char* p) { return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES || !gone(); }
long long fs_size(const char* p) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExA(p, GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return -1;
    return (long long)(((unsigned long long)a.nFileSizeHigh << 32) | a.nFileSizeLow);
}
void nap() { Sleep(100); }
bool held(int& i) {   // the last call failed since a virus scanner or a backup has the file: again in a moment
    const DWORD e = GetLastError();
    if ((e != ERROR_SHARING_VIOLATION && e != ERROR_LOCK_VIOLATION && e != ERROR_ACCESS_DENIED) || g_patience <= 0 || ++i > 20) return false;
    --g_patience;
    nap();
    return true;
}
bool fs_move(const char* from, const char* to) {
    int i = 0;
    do if (MoveFileExA(from, to, MOVEFILE_WRITE_THROUGH)) return true;
    while (held(i));
    return false;
}
void fs_dirs(const char* p) {
    Str d;
    d.add(p);
    for (int i = 3; i < d.n; ++i)
        if (d.s[i] == '\\') {
            d.s[i] = 0;
            CreateDirectoryA(d.s, nullptr);
            d.s[i] = '\\';
        }
}
bool fs_drop_dir(const char* p) { return RemoveDirectoryA(p); }
bool fs_delete(const char* p) {
    SetFileAttributesA(p, FILE_ATTRIBUTE_NORMAL);
    int i = 0;
    do if (DeleteFileA(p) ? !fs_exists(p) : gone()) return true;   // (another program's handle can keep a deleted one's name)
    while (held(i));
    return false;
}
bool fs_put(const char* p, const char* text) {
    Str t;
    t.add(p).add(".new");
    HANDLE h = CreateFileA(t.s, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    const bool ok = WriteFile(h, text, (DWORD)slen(text), &w, nullptr) && w == (DWORD)slen(text) && FlushFileBuffers(h);
    CloseHandle(h);
    int i = 0;
    do if (ok && MoveFileExA(t.s, p, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    while (ok && held(i));
    return false;
}
bool fs_tree(const char* dir, TreeHow how) {
    Str pat;
    pat.add(dir).add("\\*");
    WIN32_FIND_DATAA f;
    HANDLE h = FindFirstFileA(pat.s, &f);
    bool found = h == INVALID_HANDLE_VALUE && !gone();
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (seq(f.cFileName, ".") || seq(f.cFileName, "..")) continue;
            Str p;
            p.add(dir).add("\\").add(f.cFileName);
            const bool folder = f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY, link = f.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT;
            if (folder && !link) found = fs_tree(p.s, how) || found;
            else if (how != kAll) found = true;
            else if (folder) RemoveDirectoryA(p.s);
            else fs_delete(p.s);
        } while (FindNextFileA(h, &f));
        found = found || GetLastError() != ERROR_NO_MORE_FILES;
        FindClose(h);
    }
    if (how != kLook) RemoveDirectoryA(dir);
    return found;
}
void env_set(const char* k, const char* v) { SetEnvironmentVariableA(k, v); }
void env_drop(const char* k) { SetEnvironmentVariableA(k, nullptr); }
Str swap_path(const char* part, const char* rel);
bool swap_lock() {
    if (g_swap_lock) return true;
    HANDLE h = CreateFileA(swap_path("lock", nullptr).s, GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) g_swap_lock = h;
    return g_swap_lock != nullptr;
}
void swap_unlock(bool drop) {
    if (g_swap_lock) CloseHandle(g_swap_lock);
    g_swap_lock = nullptr;
    if (drop) DeleteFileA(swap_path("lock", nullptr).s);   // (not when another program has it by now)
}

#include "swap.h"

bool swap_front_in() {
    const Str at = swap_home(kFrontDoor);
    if (!swap_move(at, swap_home(kKept))) return false;
    return swap_move(swap_path("new", kFrontDoor), at);
}
bool swap_front_back() {
    const Str at = swap_home(kFrontDoor), kept = swap_home(kKept), in = swap_path("new", kFrontDoor);
    if (!fs_exists(kept.s)) return true;   // never moved
    if (fs_exists(at.s)) {
        if (!swap_front_is_new() || !fs_delete(in.s) || !swap_move(at, in)) return false;
    }
    return swap_move(kept, at);
}

bool swap_spawn(const char* args, PROCESS_INFORMATION& pi) {   // this folder's front door
    static char cmd[32768 + kPath * 2];
    const Str exe = swap_home(kFrontDoor);
    int k = 0;
    const auto put = [&](const char* t) {
        while (*t && k < (int)sizeof cmd - 1) cmd[k++] = *t++;
        cmd[k] = 0;
    };
    put("\""), put(exe.s), put("\""), put(args);
    STARTUPINFOA si{};
    si.cb = sizeof si;
    return CreateProcessA(exe.s, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
}
[[noreturn]] void swap_restart() {
    const char* a = GetCommandLineA();   // past the program's own name
    bool in = false;
    for (; *a && (in || (*a != ' ' && *a != '\t')); ++a) in ^= *a == '"';
    if (g_log) CloseHandle(g_log);
    g_log = nullptr;
    PROCESS_INFORMATION pi{};
    if (!swap_spawn(a, pi)) fail_plain(kStart, "The game didn't start: open ffcc-pc.exe again.");
    ExitProcess(0);
}

void open_log(const Str& path, bool again) {
    g_log = CreateFileA(path.s, again ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, nullptr, again ? OPEN_ALWAYS : CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_log == INVALID_HANDLE_VALUE) g_log = nullptr;
}
void swap_new_version() {
    Str kind, log;
    if (env("FFCC_USER_DIR_KIND", kind) && !seq(kind.s, "env") && env("FFCC_USER_DIR", log)) log.add("\\logs\\launcher.log"), env_drop("FFCC_USER_DIR");
    else if (env("FFCC_USER_DIR", log)) log.add("\\logs\\launcher.log");
    env_set("FFCC_UPDATE_CHILD", "1");
    if (g_log) CloseHandle(g_log);   // the new version writes the same one
    g_log = nullptr;
    PROCESS_INFORMATION pi{};
    if (swap_spawn(" --launcher", pi)) {
        const Str up = swap_path("up");
        for (bool ended = false; !ended;) {
            ended = WaitForSingleObject(pi.hProcess, 100) == WAIT_OBJECT_0;
            if (fs_exists(up.s)) ExitProcess(kOk);   // (the lock goes with it: the new version tidies up)
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    env_drop("FFCC_UPDATE_CHILD");
    open_log(log, true);
}

// The disc window's progress bar (null: none): files done, files in the table
void (*g_refill_progress)(int done, int total) = nullptr;

// 0 when the package is refilled (now or before); else fail()s.
void refill(const Str& pkg, const char* disc) {
    Str table, done;
    table.add(pkg).add("\\refill.txt");
    done.add(pkg).add("\\refill.done");
    unsigned long long tn = 0;
    char* t = slurp(table.s, tn);
    if (!t) fail(kRefill, "refill.txt is missing from the package: unzip the package again");
    char tsha[65];
    sha256_mem(t, (size_t)tn, tsha);
    unsigned long long dn = 0;
    if (char* d = slurp(done.s, dn)) {
        const bool same = dn >= 64 && (d[64] = 0, seq(d, tsha));
        release(d);
        if (same) {
            release(t);
            note("the package is refilled");
            return;
        }
    }
    HANDLE iso = CreateFileA(disc, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (iso == INVALID_HANDLE_VALUE) fail(kRefill, "the disc can't be opened for the refill");
    int total = starts(t, "file ") ? 1 : 0;   // the table's files, for the window's progress bar
    for (const char* c = t; *c; ++c)
        if (*c == '\n' && starts(c + 1, "file ")) ++total;
    char* p = t;
    if (!seq(take_line(p), "ffcc-pc refill 1")) fail(kRefill, "refill.txt: not a refill table (unzip the package again)");
    int files = 0, refilled = 0;
    if (g_refill_progress) g_refill_progress(0, total);
    while (*p) {
        char* q = take_line(p);
        char* kw = tok(q);
        if (seq(kw, "file")) {
            unsigned long long size = 0, nruns = 0;
            const bool ok = u64(tok(q), size);
            char* full = tok(q);
            char* hollow = tok(q);
            const bool ok2 = u64(tok(q), nruns);
            char* rel = rest(q);
            if (!*rel || !ok || !ok2 || slen(full) != 64 || slen(hollow) != 64) fail(kRefill, "refill.txt: a bad file line");
            Str path, tmp;
            path.add(pkg).add("\\").add_rel(rel);
            tmp.add(path).add(".refill");
            ++files;
            unsigned long long n = 0;
            char* b = slurp(path.s, n);
            if (!b || n != size) {
                Str m;
                fail(kRefill, m.add("missing or damaged: ").add(rel).add(" (unzip the package again)").s);
            }
            char have[65];
            sha256_mem(b, (size_t)n, have);
            const bool already = seq(have, full);
            if (!already && !seq(have, hollow)) {
                Str m;
                fail(kRefill, m.add("changed since packaging: ").add(rel).add(" (unzip the package again)").s);
            }
            for (unsigned long long i = 0; i < nruns; ++i) {
                char* rl = take_line(p);
                char* k = tok(rl);
                unsigned long long off = 0, len = 0, doff = 0;
                const bool r = seq(k, "run") && u64(tok(rl), off) && u64(tok(rl), len) && u64(tok(rl), doff);
                if (!r || off + len > size || doff + len > (unsigned long long)FFCC_PIN_DISC_SIZE)
                    fail(kRefill, "refill.txt: a bad run line");
                if (!already && !read_at(iso, doff, b + off, (DWORD)len)) fail(kRefill, "the disc could not be read");
            }
            if (!already) {
                sha256_mem(b, (size_t)n, have);
                if (!seq(have, full)) {
                    Str m;
                    fail(kRefill, m.add("refilled ").add(rel).add(" does not hash to the build's SHA-256 (a different disc?)").s);
                }
                if (!spit(tmp.s, b, (size_t)n) || !MoveFileExA(tmp.s, path.s, MOVEFILE_REPLACE_EXISTING)) {
                    DeleteFileA(tmp.s);
                    Str m;
                    fail(kWrite, m.add("can't write ").add(path).add(": move the folder somewhere you can write to").s);
                }
                ++refilled;
            }
            release(b);
            if (g_refill_progress) g_refill_progress(files, total);
        }   // disc_size, disc_sha1 (checked before: the disc is the pin), blank lines: skipped
    }
    CloseHandle(iso);
    release(t);
    if (!spit(done.s, tsha, 64)) fail(kWrite, "can't write refill.done in the package");
    Str m;
    note(m.add("refilled ").num((unsigned)refilled).add(" of ").num((unsigned)files).add(" files from the disc").s);
}

// --- the disc window ------------------------------------------------------------------------------
// The disc is asked for inside the launcher, as
// X-Men 2's does, not by a file picker that opens
// before anything else is on the screen. The launcher's own window (bin\ffcc.exe) can't open first: it and its DLLs hold the disc's bytes until the
// refill. So this window opens first instead, at the launcher's size and laid out as its Play page (port/online/skin.cpp), in
// plain shapes: the pictures are the game's own and come from the disc this window asks for.
// "Your game", the path and Browse..., a line that says whether it is the disc (checked as it is typed or
// chosen), and Continue, off until it is; Continue completes the game's files from the disc (a progress bar),
// then the launcher's window opens. Shown when no disc is known (or the known one is refused: its reason
// shown under it) and from the launcher's Change... (Quit reads Cancel there). Never with --headless.
// FFCC_DISC_WINDOW_TEST="PATH|continue" or "PATH|quit" (tests): the window stays hidden, the path is typed,
// and once its check ends the button is pressed (continue only when the disc was accepted);
// FFCC_DISC_WINDOW_SHOT=FILE.bmp draws it into FILE first (ui_shot).
enum UiState { kUiEmpty, kUiChecking, kUiOk, kUiBad, kUiRefilling, kUiDone };
enum { kIdEdit = 101, kIdBrowse, kIdQuit, kIdGo };
constexpr UINT kMsgChecked = WM_APP + 1, kMsgProgress = WM_APP + 2, kMsgRefilled = WM_APP + 3;
constexpr COLORREF kBg = RGB(74, 98, 86), kWood = RGB(104, 88, 40), kWoodEdge = RGB(56, 46, 18), kSheet = RGB(205, 176, 131),
                   kField = RGB(232, 212, 172), kTitle = RGB(122, 50, 16), kOkC = RGB(53, 86, 31), kBadC = RGB(160, 28, 16),
                   kDimC = RGB(85, 61, 28), kText = RGB(51, 35, 15), kLine = RGB(123, 92, 44);
constexpr int kWide = 860, kHigh = 690, kLeft = 48, kRight = 46, kTop = 100, kRow = kTop + 142, kValue = kLeft + 170;   // the launcher's places

struct DiscUi {   // a plain zeroed global (no C runtime: no constructors run)
    HWND wnd, edit, browse, quit, go;
    HFONT font, big;
    HBRUSH field;
    HBITMAP back;             // the window without its texts and controls
    int dpi;
    volatile LONG state;
    volatile LONG gen;        // the path's edits: a check of an older one is thrown away
    volatile LONG busy;       // a check thread runs
    LONG checked_gen;
    char path[kPath * 2];     // the path being checked (the thread's copy)
    char why[kPath * 2];      // the status line
    volatile LONG done, total;
    bool accepted, refill_now, from_launcher;
    char test_path[kPath * 2];
    char test_press[16];
    bool test;
    const Str* pkg;
    const Str* user;
};
DiscUi g_ui;

int S(int v) { return v * g_ui.dpi / 96; }

void ui_set_why(const char* s) {
    int i = 0;
    while (s[i] && i < (int)sizeof g_ui.why - 1) g_ui.why[i] = s[i], ++i;
    g_ui.why[i] = 0;
}

// check_disc's reasons in the launcher's words (as X-Men 2's ROM line)
void ui_why_from(const char* path, const Str& why) {
    Str w;
    if (starts(why.s, "cannot read")) w.add("That file can't be opened.");
    else if (starts(why.s, "read or hash")) w.add("That file couldn't be read to the end (a disc or drive error?).");
    else
        w.add("That file isn't Final Fantasy Crystal Chronicles (USA). Only the unmodified USA disc image (.iso or .gcm) "
              "is accepted: a zipped or compressed one (.zip, .7z, .rvz, .nkit) has to be turned back into a plain .iso "
              "first.");
    ui_set_why(w.s);
    Str n;
    note(n.add("disc window: refused ").add(path).add(": ").add(why).s);
}

DWORD WINAPI ui_check_thread(void*) {
    for (;;) {
        const LONG gen = g_ui.gen;
        char path[kPath * 2];
        GetWindowTextA(g_ui.edit, path, sizeof path);
        Str why;
        bool ok = false;
        if (path[0]) ok = check_disc(path, *g_ui.user, why);
        if (gen != g_ui.gen) continue;   // edited meanwhile: check the new text
        memcpy(g_ui.path, path, sizeof path);
        if (!path[0]) {
            g_ui.state = kUiEmpty;
            ui_set_why("Choose your own copy of the USA disc (.iso or .gcm).");
        } else if (ok) {
            g_ui.state = kUiOk;
            ui_set_why("Verified: Final Fantasy Crystal Chronicles, USA disc");
            Str n;
            note(n.add("disc window: verified ").add(path).s);
        } else {
            g_ui.state = kUiBad;
            ui_why_from(path, why);
        }
        g_ui.checked_gen = gen;
        InterlockedExchange(&g_ui.busy, 0);
        if (gen == g_ui.gen || InterlockedCompareExchange(&g_ui.busy, 1, 0) != 0) break;   // a newer edit: once more
    }
    PostMessageA(g_ui.wnd, kMsgChecked, 0, 0);
    return 0;
}

void ui_check() {   // the path changed: check it (one thread at a time; it re-reads the newest text)
    InterlockedIncrement(&g_ui.gen);
    g_ui.state = kUiChecking;
    ui_set_why("Checking the disc (its hash, once: it is remembered)...");
    EnableWindow(g_ui.go, FALSE);
    InvalidateRect(g_ui.wnd, nullptr, FALSE);
    if (InterlockedCompareExchange(&g_ui.busy, 1, 0) == 0) {
        HANDLE h = CreateThread(nullptr, 0, ui_check_thread, nullptr, 0, nullptr);
        if (h) CloseHandle(h);
        else g_ui.busy = 0;
    }
}

void ui_progress(int done, int total) {
    g_ui.done = done;
    g_ui.total = total;
    PostMessageA(g_ui.wnd, kMsgProgress, 0, 0);
}

DWORD WINAPI ui_refill_thread(void*) {
    g_refill_progress = ui_progress;
    refill(*g_ui.pkg, g_ui.path);   // a failure ends the process with its message box (fail)
    g_refill_progress = nullptr;
    PostMessageA(g_ui.wnd, kMsgRefilled, 0, 0);
    return 0;
}

void ui_continue() {
    if (g_ui.state != kUiOk || g_ui.checked_gen != g_ui.gen) return;
    g_ui.accepted = true;
    if (!g_ui.refill_now) {
        DestroyWindow(g_ui.wnd);
        return;
    }
    g_ui.state = kUiRefilling;
    ui_set_why("Completing the game's files from your disc (once)...");
    EnableWindow(g_ui.edit, FALSE), EnableWindow(g_ui.browse, FALSE), EnableWindow(g_ui.go, FALSE), EnableWindow(g_ui.quit, FALSE);
    InvalidateRect(g_ui.wnd, nullptr, FALSE);
    HANDLE h = CreateThread(nullptr, 0, ui_refill_thread, nullptr, 0, nullptr);
    if (h) CloseHandle(h);
    else fail(kRefill, "can't start the refill");
}

void ui_text(HDC dc, const char* s, int x, int y, COLORREF c) {
    SetTextColor(dc, c);
    TextOutA(dc, x, y, s, slen(s));
}

// Shapes are drawn three times as large and averaged down: GDI's own edges are jagged.
constexpr int kUp = 3;

HBITMAP ui_bitmap(int w, int h, DWORD** px) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    return CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, (void**)px, nullptr, 0);
}

void ui_box(HDC dc, int x0, int y0, int x1, int y1, int round, COLORREF fill, COLORREF edge, int wide) {   // at the large size
    HBRUSH b = CreateSolidBrush(fill);
    HPEN p = wide ? CreatePen(PS_INSIDEFRAME, wide, edge) : CreatePen(PS_SOLID, 1, fill);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    RoundRect(dc, x0, y0, x1, y1, 2 * round, 2 * round);
    SelectObject(dc, ob), SelectObject(dc, op);
    DeleteObject(b), DeleteObject(p);
}

int ui_noise(int x, int y, int cell, int o) {   // 0..255, smooth
    const auto at = [o](int i, int j) {
        unsigned n = (unsigned)i * 374761393u + (unsigned)j * 668265263u + (unsigned)o * 2246822519u;
        n = (n ^ n >> 13) * 1274126177u;
        return (int)((n ^ n >> 16) & 255);
    };
    const int i = x / cell, j = y / cell;
    int u = x % cell * 256 / cell, v = y % cell * 256 / cell;
    u = u * u * (768 - 2 * u) >> 16, v = v * v * (768 - 2 * v) >> 16;
    const int a = at(i, j) * (256 - u) + at(i + 1, j) * u, b = at(i, j + 1) * (256 - u) + at(i + 1, j + 1) * u;
    return (int)(((long long)a * (256 - v) + (long long)b * v) >> 16);
}

const char* const kTabs[6] = {"Play", "Online", "Options", "GBA screens", "Controls", "Achievements"};

// the launcher's tabs: each as wide as its name wants, the rest shared out
void ui_tab(HDC dc, int i, int w, int* x0, int* x1) {
    SelectObject(dc, g_ui.font);
    int wide[6], all = 5 * S(5);
    for (int k = 0; k < 6; ++k) {
        SIZE sz{};
        GetTextExtentPoint32A(dc, kTabs[k], slen(kTabs[k]), &sz);
        all += wide[k] = sz.cx + S(40);
    }
    const int more = (w - S(24) - all) / 6;
    int x = S(12);
    for (int k = 0; k < i; ++k) x += wide[k] + more + S(5);
    *x0 = x, *x1 = x + wide[i] + more;
}

void ui_back(HDC wdc, int w, int h) {
    DWORD *big_px = nullptr, *px = nullptr;
    HBITMAP big = ui_bitmap(w * kUp, h * kUp, &big_px);
    g_ui.back = ui_bitmap(w, h, &px);
    if (!big || !g_ui.back) return;
    HDC m = CreateCompatibleDC(wdc), to = CreateCompatibleDC(wdc);
    HGDIOBJ om = SelectObject(m, big), ot = SelectObject(to, g_ui.back);
    const RECT all{0, 0, w * kUp, h * kUp};
    HBRUSH bg = CreateSolidBrush(kBg);
    FillRect(m, &all, bg);
    DeleteObject(bg);
    const auto P = [](int v) { return S(v) * kUp; };
    const int fx = P(10), fy = P(58), fr = w * kUp - P(10), fb = h * kUp - P(10);
    ui_box(m, fx, fy + P(4), fr, fb + P(4), P(10), RGB(54, 71, 62), 0, 0);
    ui_box(m, fx, fy, fr, fb, P(10), kWood, kWoodEdge, P(2));
    ui_box(m, fx + P(14), fy + P(14), fr - P(14), fb - P(14), P(4), kSheet, 0, 0);
    for (int i = 0; i < 6; ++i) {
        int x0, x1;
        ui_tab(to, i, w, &x0, &x1);
        ui_box(m, x0 * kUp, P(14), x1 * kUp, P(52), P(12), i ? RGB(84, 74, 34) : RGB(214, 172, 62), RGB(44, 36, 12), P(2));
    }
    // the path's field (the edit sits inside it)
    ui_box(m, P(kValue), P(kRow), w * kUp - P(kRight + 130), P(kRow + 28), P(4), kField, kLine, P(1));
    SetStretchBltMode(to, HALFTONE);
    SetBrushOrgEx(to, 0, 0, nullptr);
    StretchBlt(to, 0, 0, w, h, m, 0, 0, w * kUp, h * kUp, SRCCOPY);
    GdiFlush();
    // the sheet's uneven colour, darker toward the frame
    const int l = S(24), t = S(72), r = w - S(24), b = h - S(24), dark = S(12);
    for (int y = t; y < b; ++y)
        for (int x = l; x < r; ++x) {
            DWORD& c = px[y * w + x];
            const int dr = (int)(c >> 16 & 255) - 205, dg = (int)(c >> 8 & 255) - 176, db = (int)(c & 255) - 131;
            if (dr > 2 || dr < -2 || dg > 2 || dg < -2 || db > 2 || db < -2) continue;
            int k = 225 + (ui_noise(x, y, S(170), 0) * 5 + ui_noise(x, y, S(52), 1) * 3 + ui_noise(x, y, S(7), 2) * 2) * 51 / 2550;
            const int dx = x - l < r - 1 - x ? x - l : r - 1 - x, dy = y - t < b - 1 - y ? y - t : b - 1 - y, d = dx < dy ? dx : dy;
            if (d < dark) k = k * (170 + 86 * d / dark) / 256;
            c = (DWORD)(212 * k / 256 > 255 ? 255 : 212 * k / 256) << 16 | (DWORD)(183 * k / 256) << 8 | (DWORD)(138 * k / 256);
        }
    SelectObject(m, om), SelectObject(to, ot);
    DeleteDC(m), DeleteDC(to);
    DeleteObject(big);
}

void ui_paint(HDC dc, const RECT& rc) {
    if (!g_ui.back) ui_back(dc, rc.right, rc.bottom);
    HDC m = CreateCompatibleDC(dc);
    HGDIOBJ old = SelectObject(m, g_ui.back);
    BitBlt(dc, 0, 0, rc.right, rc.bottom, m, 0, 0, SRCCOPY);
    SelectObject(m, old);
    DeleteDC(m);
    SetBkMode(dc, TRANSPARENT);
    const int right = rc.right - S(kRight);
    for (int i = 0; i < 6; ++i) {   // the other pages open with the launcher
        RECT t{0, S(14), 0, S(52)};
        int x0, x1;
        ui_tab(dc, i, rc.right, &x0, &x1);
        t.left = x0, t.right = x1;
        SetTextColor(dc, i ? RGB(178, 166, 120) : RGB(44, 32, 8));
        DrawTextA(dc, kTabs[i], -1, &t, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    SelectObject(dc, g_ui.big);
    ui_text(dc, "Final Fantasy", S(kLeft), S(kTop + 26), kTitle);
    ui_text(dc, "Crystal Chronicles", S(kLeft), S(kTop + 62), kTitle);
    SelectObject(dc, g_ui.font);
    ui_text(dc, "Your game", S(kLeft), S(kRow + 2), kText);
    // the status line
    const COLORREF sc = g_ui.state == kUiOk || g_ui.state == kUiDone ? kOkC : g_ui.state == kUiBad ? kBadC : kDimC;
    SetTextColor(dc, sc);
    RECT st{S(kValue), S(kRow + 40), right, S(kRow + 140)};
    DrawTextA(dc, g_ui.why, -1, &st, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
    if (g_ui.state == kUiRefilling || g_ui.state == kUiDone) {   // the refill's progress
        RECT bar{S(kValue), S(kRow + 74), right, S(kRow + 88)};
        FillRect(dc, &bar, g_ui.field);
        if (g_ui.total > 0) {
            RECT fill = bar;
            fill.right = bar.left + (int)((long long)(bar.right - bar.left) * g_ui.done / g_ui.total);
            HBRUSH b = CreateSolidBrush(RGB(156, 196, 60));
            FillRect(dc, &fill, b);
            DeleteObject(b);
        }
        HBRUSH e = CreateSolidBrush(kLine);
        FrameRect(dc, &bar, e);
        DeleteObject(e);
        Str p;
        p.num((unsigned)g_ui.done).add(" of ").num((unsigned)g_ui.total).add(" files");
        ui_text(dc, p.s, S(kValue), S(kRow + 96), kDimC);
    }
}

void ui_draw_button(const DRAWITEMSTRUCT* d) {
    const bool off = d->itemState & ODS_DISABLED, down = d->itemState & ODS_SELECTED, go = d->hwndItem == g_ui.go;
    const int w = d->rcItem.right, h = d->rcItem.bottom, W = w * kUp, H = h * kUp;
    POINT at{0, 0};
    MapWindowPoints(d->hwndItem, g_ui.wnd, &at, 1);
    HDC back = CreateCompatibleDC(d->hDC), m = CreateCompatibleDC(d->hDC);
    HBITMAP big = ui_bitmap(W, H, nullptr);
    HGDIOBJ ob = SelectObject(back, g_ui.back), om = SelectObject(m, big);
    SetStretchBltMode(m, COLORONCOLOR);
    StretchBlt(m, 0, 0, W, H, back, at.x, at.y, w, h, SRCCOPY);
    const int low = S(3) * kUp, round = H * 28 / 100;
    if (off) {
        ui_box(m, 0, 0, W, H - low, round, RGB(188, 178, 116), RGB(138, 124, 72), S(1) * kUp);
    } else {
        ui_box(m, 0, low, W, H, round, go ? RGB(76, 106, 24) : RGB(138, 100, 36), 0, 0);
        ui_box(m, 0, down ? low / 2 : 0, W, H - (down ? low / 2 : low), round, go ? RGB(156, 196, 60) : RGB(236, 203, 128),
               d->itemState & ODS_FOCUS ? kText : go ? RGB(79, 111, 24) : RGB(123, 86, 25), S(d->itemState & ODS_FOCUS ? 2 : 1) * kUp);
    }
    SetStretchBltMode(d->hDC, HALFTONE);
    POINT o{};
    SetBrushOrgEx(d->hDC, 0, 0, &o);
    StretchBlt(d->hDC, 0, 0, w, h, m, 0, 0, W, H, SRCCOPY);
    SelectObject(back, ob), SelectObject(m, om);
    DeleteObject(big);
    DeleteDC(back), DeleteDC(m);
    char t[64];
    GetWindowTextA(d->hwndItem, t, sizeof t);
    SetBkMode(d->hDC, TRANSPARENT);
    SetTextColor(d->hDC, off ? RGB(120, 100, 60) : go ? RGB(32, 48, 10) : RGB(59, 34, 5));
    SelectObject(d->hDC, g_ui.font);
    RECT r{0, 0, w, h - S(3)};
    DrawTextA(d->hDC, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

void ui_layout() {
    RECT rc;
    GetClientRect(g_ui.wnd, &rc);
    const int right = rc.right - S(kRight), fy = S(kRow), fh = S(28), bw = S(200), bx = right - S(40) - bw;
    // the edit, centred in its field
    TEXTMETRICA tm{};
    HDC dc = GetDC(g_ui.wnd);
    SelectObject(dc, g_ui.font);
    GetTextMetricsA(dc, &tm);
    ReleaseDC(g_ui.wnd, dc);
    MoveWindow(g_ui.edit, S(kValue + 8), fy + (fh - tm.tmHeight) / 2, right - S(130) - S(kValue) - S(16), tm.tmHeight, TRUE);
    MoveWindow(g_ui.browse, right - S(120), fy, S(120), fh, TRUE);
    MoveWindow(g_ui.go, bx, S(kTop + 8), bw, S(42), TRUE);
    MoveWindow(g_ui.quit, bx + S(40), S(kTop + 62), S(120), fh, TRUE);
}

// The test's picture (FFCC_DISC_WINDOW_SHOT=FILE.bmp): the window drawn off screen, its controls through WM_PRINT
// (the window stays hidden in a test, so nothing reaches the screen to be captured).
void ui_shot(const char* path) {
    RECT rc;
    GetClientRect(g_ui.wnd, &rc);
    HDC wdc = GetDC(g_ui.wnd);
    HDC mem = CreateCompatibleDC(wdc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = rc.right;
    bi.bmiHeader.biHeight = rc.bottom;   // bottom-up, as a .bmp stores it
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ ob = SelectObject(mem, bmp);
    ui_paint(mem, rc);
    const HWND kids[4] = {g_ui.edit, g_ui.browse, g_ui.go, g_ui.quit};
    for (int i = 0; i < 4; ++i) {
        RECT kr;
        GetWindowRect(kids[i], &kr);
        MapWindowPoints(nullptr, g_ui.wnd, (POINT*)&kr, 2);
        POINT o;
        SetViewportOrgEx(mem, kr.left, kr.top, &o);
        if (kids[i] == g_ui.edit) {   // an edit control doesn't draw through WM_PRINT: its text drawn here
            char t[kPath * 2];
            GetWindowTextA(g_ui.edit, t, sizeof t);
            RECT er{0, 0, kr.right - kr.left, kr.bottom - kr.top};
            SetBkMode(mem, TRANSPARENT);
            SetTextColor(mem, IsWindowEnabled(g_ui.edit) ? kText : kDimC);
            SelectObject(mem, g_ui.font);
            DrawTextA(mem, t, -1, &er, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_PATH_ELLIPSIS);
        } else {
            SendMessageA(kids[i], WM_PRINT, (WPARAM)mem, PRF_CLIENT | PRF_NONCLIENT | PRF_ERASEBKGND);
        }
        SetViewportOrgEx(mem, o.x, o.y, nullptr);
    }
    GdiFlush();
    const DWORD img = (DWORD)rc.right * (DWORD)rc.bottom * 4;
    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4d42;
    fh.bfOffBits = sizeof fh + sizeof bi.bmiHeader;
    fh.bfSize = fh.bfOffBits + img;
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(f, &fh, sizeof fh, &w, nullptr);
        WriteFile(f, &bi.bmiHeader, sizeof bi.bmiHeader, &w, nullptr);
        WriteFile(f, bits, img, &w, nullptr);
        CloseHandle(f);
    }
    SelectObject(mem, ob);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(g_ui.wnd, wdc);
}

LRESULT CALLBACK ui_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);   // drawn off screen first: no flicker while the bar moves
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bmp);
        ui_paint(mem, rc);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC:
        SetTextColor((HDC)wp, IsWindowEnabled((HWND)lp) ? kText : kDimC);
        SetBkColor((HDC)wp, kField);
        return (LRESULT)g_ui.field;
    case WM_DRAWITEM:
        ui_draw_button((const DRAWITEMSTRUCT*)lp);
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case kIdEdit:
            if (HIWORD(wp) == EN_CHANGE) ui_check();
            return 0;
        case kIdBrowse: {
            Str p;
            if (pick_disc(p)) SetWindowTextA(g_ui.edit, p.s);   // EN_CHANGE checks it
            return 0;
        }
        case kIdGo:
            ui_continue();
            return 0;
        case kIdQuit:
        case IDCANCEL:
            if (g_ui.state != kUiRefilling) DestroyWindow(h);
            return 0;
        case IDOK:
            ui_continue();
            return 0;
        }
        break;
    case kMsgChecked:
        EnableWindow(g_ui.go, g_ui.state == kUiOk);
        InvalidateRect(h, nullptr, FALSE);
        if (g_ui.test && (g_ui.state == kUiOk || g_ui.state == kUiBad || g_ui.state == kUiEmpty)) {
            Str shot;
            if (env("FFCC_DISC_WINDOW_SHOT", shot)) ui_shot(shot.s);
            if (seq(g_ui.test_press, "continue") && g_ui.state == kUiOk) ui_continue();
            else DestroyWindow(h);
        }
        return 0;
    case kMsgProgress:
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case kMsgRefilled:
        g_ui.state = kUiDone;
        DestroyWindow(h);
        return 0;
    case WM_CLOSE:
        if (g_ui.state != kUiRefilling) DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(h, msg, wp, lp);
}

// The window (above). disc: in, the path to show first (checked again: a refused one shows its reason); out, the
// accepted disc. refill_now: CONTINUE refills the package before closing. True when a disc was accepted (and refilled).
bool disc_window(const Str& pkg, const Str& user, Str& disc, bool refill_now, bool from_launcher) {
    memset(&g_ui, 0, sizeof g_ui);
    g_ui.pkg = &pkg, g_ui.user = &user, g_ui.refill_now = refill_now, g_ui.from_launcher = from_launcher;
    {
        Str t;
        if (env("FFCC_DISC_WINDOW_TEST", t)) {   // "PATH|continue" or "PATH|quit"
            g_ui.test = true;
            int bar = t.n;
            while (bar > 0 && t.s[bar] != '|') --bar;
            memcpy(g_ui.test_path, t.s, (size_t)bar);
            g_ui.test_path[bar] = 0;
            for (int i = 0; t.s[bar + 1 + i] && i < 15; ++i) g_ui.test_press[i] = t.s[bar + 1 + i];
        }
    }
    HMODULE u32 = GetModuleHandleA("user32.dll");
    using AwareFn = BOOL(WINAPI*)(HANDLE);
    using DpiFn = UINT(WINAPI*)();
    if (auto f = (AwareFn)GetProcAddress(u32, "SetProcessDpiAwarenessContext")) f((HANDLE)-4);   // per monitor v2
    auto gd = (DpiFn)GetProcAddress(u32, "GetDpiForSystem");
    g_ui.dpi = gd ? (int)gd() : 96;
    if (g_ui.dpi < 96) g_ui.dpi = 96;
    g_ui.field = CreateSolidBrush(kField);
    g_ui.font = CreateFontA(-S(18), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
    g_ui.big = CreateFontA(-S(28), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
    WNDCLASSEXA wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = ui_proc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.hCursor = LoadCursorA(nullptr, (LPCSTR)IDC_ARROW);
    wc.hIcon = LoadIconA(wc.hInstance, (LPCSTR)1);
    wc.lpszClassName = "ffcc-pc-disc";
    RegisterClassExA(&wc);
    RECT r{0, 0, S(kWide), S(kHigh)};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRectEx(&r, style, FALSE, WS_EX_CONTROLPARENT);
    const int ww = r.right - r.left, wh = r.bottom - r.top;
    g_ui.wnd = CreateWindowExA(WS_EX_CONTROLPARENT | (g_ui.test ? WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE : 0), wc.lpszClassName,
                               "Final Fantasy Crystal Chronicles (ffcc-pc)", style,
                               (GetSystemMetrics(SM_CXSCREEN) - ww) / 2, (GetSystemMetrics(SM_CYSCREEN) - wh) / 2, ww, wh,
                               nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_ui.wnd) fail(kNoDisc, "the disc window couldn't be opened");
    g_ui.edit = CreateWindowExA(0, "EDIT", "", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 0, 0, 10, 10, g_ui.wnd,
                                (HMENU)(INT_PTR)kIdEdit, wc.hInstance, nullptr);
    g_ui.browse = CreateWindowExA(0, "BUTTON", "Browse...", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10,
                                  g_ui.wnd, (HMENU)(INT_PTR)kIdBrowse, wc.hInstance, nullptr);
    g_ui.go = CreateWindowExA(0, "BUTTON", "Continue", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW | WS_DISABLED, 0, 0,
                              10, 10, g_ui.wnd, (HMENU)(INT_PTR)kIdGo, wc.hInstance, nullptr);
    g_ui.quit = CreateWindowExA(0, "BUTTON", from_launcher ? "Cancel" : "Quit", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                0, 0, 10, 10, g_ui.wnd, (HMENU)(INT_PTR)kIdQuit, wc.hInstance, nullptr);
    const HWND kids[4] = {g_ui.edit, g_ui.browse, g_ui.go, g_ui.quit};
    for (int i = 0; i < 4; ++i) SendMessageA(kids[i], WM_SETFONT, (WPARAM)g_ui.font, FALSE);
    ui_layout();
    // the first text: the refused disc with its reason (checked again), the test's path, else empty
    const char* first = g_ui.test ? g_ui.test_path : disc.s;
    if (*first) SetWindowTextA(g_ui.edit, first);   // EN_CHANGE: checked
    else {
        ui_set_why("Choose your own copy of the USA disc (.iso or .gcm).");
        if (g_ui.test) PostMessageA(g_ui.wnd, kMsgChecked, 0, 0);   // its picture
    }
    note(g_ui.test ? "disc window (test, hidden)" : "disc window: shown");
    if (!g_ui.test) {
        ShowWindow(g_ui.wnd, SW_SHOWNORMAL);
        SetForegroundWindow(g_ui.wnd);
        SetFocus(g_ui.browse);
    }
    MSG msg;
    while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
            ui_continue();
            continue;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE && g_ui.state != kUiRefilling) {
            DestroyWindow(g_ui.wnd);
            continue;
        }
        if (IsDialogMessageA(g_ui.wnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    DeleteObject(g_ui.font), DeleteObject(g_ui.big), DeleteObject(g_ui.field), DeleteObject(g_ui.back);
    UnregisterClassA(wc.lpszClassName, wc.hInstance);
    if (!g_ui.accepted) {
        note(from_launcher ? "disc window: cancelled" : "disc window: closed without a disc");
        return false;
    }
    disc = Str();
    disc.add(g_ui.path);
    return true;
}

// --- the game ------------------------------------------------------------------------------------
void prune_logs(const Str& logs, const char* prefix, int keep) {
    Str pat;
    pat.add(logs).add("\\").add(prefix).add("*");
    static char names[64][MAX_PATH];
    int n = 0;
    WIN32_FIND_DATAA f;
    HANDLE h = FindFirstFileA(pat.s, &f);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (n < 64 && !(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) memcpy(names[n++], f.cFileName, MAX_PATH);
    } while (FindNextFileA(h, &f));
    FindClose(h);
    // names carry the time (YYYYMMDD-HHMMSS): delete the oldest beyond `keep`
    for (int i = 0; i < n; ++i)
        for (int j = i + 1; j < n; ++j) {
            int k = 0;
            while (names[i][k] && names[i][k] == names[j][k]) ++k;
            if ((unsigned char)names[j][k] < (unsigned char)names[i][k]) {
                char tmp[MAX_PATH];
                memcpy(tmp, names[i], MAX_PATH);
                memcpy(names[i], names[j], MAX_PATH);
                memcpy(names[j], tmp, MAX_PATH);
            }
        }
    for (int i = 0; i + keep < n; ++i) {
        Str p;
        DeleteFileA(p.add(logs).add("\\").add(names[i]).s);
    }
}

// The game's output (a pipe) to its log, its "[netplay]" lines to the console and stderr too, until the
// game closes it (it exits).
void tee(HANDLE from, HANDLE log) {
    static char buf[4096], line[512];
    int ln = 0;
    DWORD got = 0;
    HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    while (ReadFile(from, buf, sizeof buf, &got, nullptr) && got) {
        DWORD w;
        if (log != INVALID_HANDLE_VALUE) WriteFile(log, buf, got, &w, nullptr);
        for (DWORD i = 0; i < got; ++i) {
            const char c = buf[i];
            if (c != '\n') {
                if (c != '\r' && ln < (int)sizeof line - 1) line[ln++] = c;
                continue;
            }
            line[ln] = 0;
            if (starts(line, "[netplay]") || starts(line, "[net] ")) {   // the session's lines, its stop's reason
                write_handle(e, line);
                write_handle(e, "\n");
                if (g_con && g_con != e) {
                    write_handle(g_con, line);
                    write_handle(g_con, "\r\n");
                }
                memcpy(g_net_last, line, (size_t)ln + 1);
            }
            ln = 0;
        }
    }
}

// The flags this program doesn't take, for the game's command line (the online flags, port/p6/netcli.h);
// a plain zeroed array: with no C runtime a global's constructor would never run
char g_game_args[kPath * 12];   // the launcher's plan: the online flags and --option NAME=VALUE for each option
int g_game_args_n = 0;
char g_cmd[kPath * 14];         // the game's command line (CreateProcessA's limit is 32,767)
bool game_arg(const char* a) {
    bool quote = !*a;
    for (const char* c = a; *c; ++c) quote = quote || *c == ' ' || *c == '\t';
    const int need = slen(a) + 3;
    if (g_game_args_n + need >= (int)sizeof g_game_args) return false;
    g_game_args[g_game_args_n++] = ' ';
    if (quote) g_game_args[g_game_args_n++] = '"';
    for (const char* c = a; *c; ++c) g_game_args[g_game_args_n++] = *c;
    if (quote) g_game_args[g_game_args_n++] = '"';
    g_game_args[g_game_args_n] = 0;
    return true;
}

// under Wine / Proton (Linux players of the Windows package): Wine loads its own builtin
// msvcp140 / vcruntime140 before the package's, and its std::mutex is the older layout the game's
// headers don't use (measured, Wine 9.0: "RtlReleaseSRWLockExclusive ... not owned exclusive", the
// first DVD completion never delivered, the boot stuck at field 2). The package's own (app-local) runtime
// fixes it: native first for those DLLs, in the game's (and the launcher window's) environment.
void wine_env() {
    static bool done = false;
    if (done) return;
    done = true;
    if (GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version")) {
        Str o;
        if (env("WINEDLLOVERRIDES", o)) o.add(";");
        o.add("msvcp140,msvcp140_1,msvcp140_atomic_wait,vcruntime140,vcruntime140_1=n,b");
        SetEnvironmentVariableA("WINEDLLOVERRIDES", o.s);
        note("Wine: the package's own C++ runtime DLLs first (WINEDLLOVERRIDES)");
    }
}

// the launcher's window, `bin\ffcc.exe --launcher --plan <user>\launcher-plan.txt`
// (port/online/launcher_ui.h: Play, and Online with join codes). Shown on a double-click (no game
// flags) unless --no-launcher; --launcher shows it with flags too. Its output goes to
// <user>\logs\launcher-ui.log. The plan's first line is "start" or "quit", then the game's flags, one
// per line, which become this program's game flags (online: the "[netplay]" console as with typed
// flags). Returns kUiQuit when the player quit, kUiDisc for the Play page's Change... (plan "disc": the disc
// window again), else kUiStart; a launcher that wrote no plan (it didn't start: exit N) is noted, and the game
// starts alone as before the launcher existed (kUiAlone).
enum UiResult { kUiQuit, kUiStart, kUiDisc, kUiAlone, kUiUpdate };   // kUiAlone: it wrote no plan; kUiUpdate: swap.h
int run_launcher_ui(const Str& pkg, const Str& user, const Str& disc) {
    Str exe, plan, out, cmd, tmp;
    exe.add(pkg).add("\\bin\\ffcc.exe");
    plan.add(user).add("\\launcher-plan.txt");
    out.add(user).add("\\logs\\launcher-ui.log");
    DeleteFileA(plan.s);
    SetEnvironmentVariableA("FFCC_DISC", disc.s);
    SetEnvironmentVariableA("FFCC_USER_DIR", user.s);
    wine_env();
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE lh = CreateFileA(out.s, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = lh;
    si.hStdError = lh;
    PROCESS_INFORMATION pi{};
    cmd.add("\"").add(exe).add("\" --launcher --plan \"").add(plan).add("\"");
    Str m;
    note(m.add("the launcher's window: ").add(cmd).s);
    const BOOL ok = CreateProcessA(exe.s, cmd.s, nullptr, nullptr, TRUE, 0, nullptr, user.s, &si, &pi);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    env_drop("FFCC_UPDATE_FAILED");   // said once
    DWORD code = 0;
    if (ok) {
        while (WaitForSingleObject(pi.hProcess, g_swap.pending ? 250 : INFINITE) == WAIT_TIMEOUT) swap_settle();
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (lh != INVALID_HANDLE_VALUE) CloseHandle(lh);
    swap_after_window();
    unsigned long long size = 0;
    char* text = slurp(plan.s, size);
    if (!ok || !text) {
        Str w;
        note(w.add("the launcher's window wrote no plan (").add(ok ? "exit " : "didn't start, error ").num(ok ? code : GetLastError())
                 .add("): starting the game alone; its log: ").add(out).s);
        release(text);
        return kUiAlone;
    }
    char* p = text;
    const char* first = take_line(p);
    if (seq(first, "disc")) {
        note("the launcher's Change...: the disc window");
        release(text);
        return kUiDisc;
    }
    if (seq(first, "update")) {
        release(text);
        return kUiUpdate;
    }
    if (!seq(first, "start")) {
        note("the player closed the launcher");
        release(text);
        return kUiQuit;
    }
    Str flags;
    while (*p) {
        const char* a = take_line(p);
        if (!*a) continue;
        if (seq(a, "--netplay")) g_net = true;
        if (!game_arg(a)) fail(kStart, "the launcher's plan is too long");
        flags.add(" ").add(a);
    }
    Str n;
    note(n.add("the launcher's plan: start").add(flags.n ? flags.s : " (alone)").s);
    release(text);
    return kUiStart;
}

// the session's lines: the terminal it was started from, else a console of its own (online only)
void open_net_console() {
    if (!g_net || g_headless || g_con) return;
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) AllocConsole();
    SetConsoleTitleA("Final Fantasy Crystal Chronicles (ffcc-pc): online");
    g_con = CreateFileA("CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (g_con == INVALID_HANDLE_VALUE) g_con = nullptr;
    write_handle(g_con, "\r\n");
}

// a package made with package.py --playtest: its manifest.json says so (a later public package unzipped over it
// replaces that file)
bool playtest_package(const Str& pkg) {
    Str p;
    unsigned long long n = 0;
    char* t = slurp(p.add(pkg).add("\\manifest.json").s, n);
    bool yes = false;
    for (const char* c = t; c && *c && !yes; ++c) yes = *c == '"' && starts(c, "\"playtest\": true");
    release(t);
    return yes;
}

// The launcher's window comes back after a game it started. Not in a test, whose script would only start another: there
// FFCC_LAUNCHER_BACK names the script of one more window.
bool window_again() {
    Str s;
    if (!env("FFCC_LAUNCHER_TEST", s)) return true;
    Str next;
    if (!env("FFCC_LAUNCHER_BACK", next)) return false;
    SetEnvironmentVariableA("FFCC_LAUNCHER_TEST", next.s);
    SetEnvironmentVariableA("FFCC_LAUNCHER_BACK", nullptr);
    return true;
}

int start_game(const Str& pkg, const Str& user, const Str& disc) {
    Str exe, logs, stamp, out, crash;
    exe.add(pkg).add("\\bin\\ffcc.exe");
    logs.add(user).add("\\logs");
    SYSTEMTIME st;
    GetLocalTime(&st);
    stamp.num(st.wYear).num2(st.wMonth).num2(st.wDay).add("-").num2(st.wHour).num2(st.wMinute).num2(st.wSecond);
    out.add(logs).add("\\ffcc-").add(stamp).add(".log");
    crash.add(logs).add("\\crash-").add(stamp).add(".json");
    SetEnvironmentVariableA("FFCC_DISC", disc.s);
    SetEnvironmentVariableA("FFCC_USER_DIR", user.s);
    Str tmp;
    const bool own_crash = !env("FFCC_CRASH_JSON", tmp);
    if (own_crash) SetEnvironmentVariableA("FFCC_CRASH_JSON", crash.s);
    // a playtest build records the run's inputs beside its log (port/debug/play_record.h)
    Str rec;
    rec.add(logs).add("\\play-").add(stamp).add(".rec");
    const bool own_rec = !env("FFCC_PLAY_RECORD", tmp) && playtest_package(pkg);
    if (own_rec) SetEnvironmentVariableA("FFCC_PLAY_RECORD", rec.s);
    Str mods;
    mods.add(user).add("\\mods");
    if (!env("FFCC_MODS", tmp) && is_dir(mods.s)) SetEnvironmentVariableA("FFCC_MODS", mods.s);
    if (g_headless && !env("FFCC_HEADLESS", tmp)) SetEnvironmentVariableA("FFCC_HEADLESS", "1");
    wine_env();
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE lh = CreateFileA(out.s, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE prd = nullptr, pwr = nullptr;   // online: the game's output through a pipe (tee)
    if (g_net && CreatePipe(&prd, &pwr, &sa, 0)) SetHandleInformation(prd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = pwr ? pwr : lh;
    si.hStdError = pwr ? pwr : lh;
    PROCESS_INFORMATION pi{};
    {
        int k = 0;
        auto put = [&](const char* t) {
            while (*t && k < (int)sizeof g_cmd - 1) g_cmd[k++] = *t++;
            g_cmd[k] = 0;
        };
        put("\"");
        put(exe.s);
        put("\"");
        put(g_game_args);
    }
    Str m;
    note(m.add("starting ").add(exe).add(", log ").add(out).s);
    write_handle(g_log, "  its flags:");   // the whole line (a note's Str holds 2 KB)
    write_handle(g_log, g_game_args_n ? g_game_args : " (none)");
    write_handle(g_log, "\r\n");
    const BOOL ok = CreateProcessA(exe.s, g_cmd, nullptr, nullptr, TRUE, 0, nullptr, user.s, &si, &pi);
    if (pwr) CloseHandle(pwr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        if (lh != INVALID_HANDLE_VALUE) CloseHandle(lh);
        Str e;
        fail(kStart, e.add("the game didn't start: ").add(exe).add(" (error ").num(GetLastError()).add(")").s);
    }
    if (prd) {
        tee(prd, lh);
        CloseHandle(prd);
    }
    if (lh != INVALID_HANDLE_VALUE) CloseHandle(lh);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (own_crash) SetEnvironmentVariableA("FFCC_CRASH_JSON", nullptr);   // each game its own (the launcher comes back)
    if (own_rec) SetEnvironmentVariableA("FFCC_PLAY_RECORD", nullptr);
    prune_logs(logs, "ffcc-", 10);
    prune_logs(logs, "crash-", 10);
    prune_logs(logs, "play-", 10);
    Str e;
    note(e.add("the game exited with ").num(code).s);
    if (code == 74 && g_net && starts(g_net_last, "[net] session over: ")) {   // a player quit: no fault (port/p6/net.cpp fail)
        if (!g_headless)
            MessageBoxA(nullptr, g_net_last + 20, "Final Fantasy Crystal Chronicles (ffcc-pc)", MB_OK | MB_ICONINFORMATION);
    } else if (code && !g_headless) {
        Str w;
        // 74: the session failed (a peer left, no peer, refused), 75: this player's game desynced
        w.add(g_net && (code == 74 || code == 75) ? "The online session stopped (exit code " : "The game stopped (exit code ")
            .num(code).add(").");
        if (g_net && g_net_last[0]) w.add("\n\n").add(g_net_last);
        w.add("\n\nIts log: ").add(out);
        if (GetFileAttributesA(crash.s) != INVALID_FILE_ATTRIBUTES) w.add("\nCrash report: ").add(crash);
        MessageBoxA(nullptr, w.s, "Final Fantasy Crystal Chronicles (ffcc-pc)", MB_OK | MB_ICONWARNING);
    }
    return (int)code;
}

// --- the command line -----------------------------------------------------------------------------
// returns how many there are, also past max (only max are stored)
int split_args(char* cl, char** argv, int max) {
    int n = 0;
    char* p = cl;
    while (*p) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        char* out = p;
        if (n < max) argv[n] = out;
        ++n;
        bool q = false;
        while (*p && (q || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') q = !q, ++p;
            else *out++ = *p++;
        }
        if (*p) ++p;
        *out = 0;
    }
    return n;
}

int run() {
    static char cl[32768];   // Windows' own limit
    const char* raw = GetCommandLineA();
    int i = 0;
    while (raw[i] && i < (int)sizeof cl - 1) cl[i] = raw[i], ++i;
    cl[i] = 0;
    // every option on the command line is two arguments: 64 dropped the last ones without a word
    static char* argv[256];
    const int argc = split_args(cl, argv, 256);
    if (raw[i] || argc > 256) fail(kStart, "the command line is too long");
    bool check_only = false, refill_only = false, want_ui = false, no_ui = false;
    Str disc_arg;
    for (int a = 1; a < argc; ++a) {
        if (seq(argv[a], "--headless")) g_headless = true;
        else if (seq(argv[a], "--launcher")) want_ui = true;
        else if (seq(argv[a], "--no-launcher")) no_ui = true;
        else if (seq(argv[a], "--check-disc")) check_only = true;
        else if (seq(argv[a], "--refill-only")) refill_only = true;
        else if (seq(argv[a], "--disc") && a + 1 < argc) disc_arg.add(argv[++a]);
        else {   // the game's (the online flags)
            if (seq(argv[a], "--netplay")) g_net = true;
            if (!game_arg(argv[a])) fail(kStart, "the command line is too long");
        }
    }
    // the launcher's window on a double-click (no game flags), or with --launcher
    const bool ui = !g_headless && !no_ui && (want_ui || g_game_args_n == 0);
    if (!ui) open_net_console();
    // the package's folder
    static char self[kPath * 2];
    DWORD sn = GetModuleFileNameA(nullptr, self, sizeof self);
    while (sn && self[sn - 1] != '\\') --sn;
    if (sn) self[sn - 1] = 0;
    Str pkg;
    pkg.add(self);
    for (int k = 0; k < pkg.n; ++k)
        if (pkg.s[k] == '?') fail(kWrite, "the package's folder name has characters this program can't use: move it to a plain path");
    // the user dir
    Str user;
    const char* kind = "env";   // FFCC_USER_DIR_KIND, the launcher's window names the fallback
    if (!env("FFCC_USER_DIR", user)) {
        kind = "package";
        user.add(pkg).add("\\user");
        if (!writable_dir(user.s)) {
            Str la;
            kind = "fallback";
            user = Str();
            if (env("LOCALAPPDATA", la)) {
                user.add(la).add("\\ffcc-pc");
                CreateDirectoryA(user.s, nullptr);
            }
        }
    } else {
        CreateDirectoryA(user.s, nullptr);
    }
    if (!user.n || !writable_dir(user.s)) fail(kWrite, "no writable user folder (beside the package or in %LOCALAPPDATA%)");
    SetEnvironmentVariableA("FFCC_USER_DIR_KIND", kind);
    Str logs;
    logs.add(user).add("\\logs");
    CreateDirectoryA(logs.s, nullptr);
    Str lp;
    lp.add(logs).add("\\launcher.log");
    open_log(lp, false);
    {
        Str m;
        note(m.add("package ").add(pkg).add(", user dir ").add(user).s);
        Str l;
        note(l.add("logs folder: ").add(logs).add(" (this file, the launcher window's launcher-ui.log, each game's ffcc-<time>.log and crash report)").s);
        if (seq(kind, "fallback")) {
            Str f;
            note(f.add("the package's folder ").add(pkg).add(" isn't writable: your saves, settings and logs are in ").add(user).s);
        }
    }
    swap_start(pkg);   // an update cut short, or just installed
    // 1. the CPU
    if (!cpu_fma3())
        fail(kCpu, "This CPU lacks FMA3 (or the OS doesn't enable AVX): the game needs an Intel Haswell / AMD Piledriver or later");
    note("CPU: FMA3 and AVX state present");
    // 2. the disc
    Str disc, why, from;
    bool from_ui = false;
    if (disc_arg.n) disc = disc_arg, from.add("--disc");
    else if (env("FFCC_DISC", disc)) from.add("FFCC_DISC");
    else if (env("FFCC_ISO", disc)) from.add("FFCC_ISO");
    else if (settings_disc(user, disc)) from.add("settings");
    else if (!g_headless) {   // the disc window (X-Men 2's flow): chosen, checked, refilled
        if (!disc_window(pkg, user, disc, !check_only, false)) quit_quietly(kNoDisc, "No disc chosen.");
        from.add("window");
        from_ui = true;
    } else {
        fail(kNoDisc, "No disc: pass --disc PATH, set FFCC_DISC, or put disc=PATH in the user folder's settings.ini");
    }
    for (;;) {
        Str m;
        note(m.add("disc (").add(from).add("): ").add(disc).s);
        why = Str();
        if (check_disc(disc.s, user, why)) break;
        Str r;
        r.add("Refusing the disc ").add(disc).add(":\n").add(why).add("\n\nOnly the unmodified USA disc dump is accepted.");
        if (g_headless) fail(kRefused, r.s);
        note(r.s);
        // the window again, the refused path in it with its reason (a moved or replaced file)
        if (!disc_window(pkg, user, disc, !check_only, false)) quit_quietly(kRefused, r.s);
        from = Str();
        from.add("window");
        from_ui = true;
    }
    note("the disc is the pinned USA dump");
    if (from_ui || disc_arg.n) save_settings(user, disc);
    if (check_only) return kOk;
    // 3. the refill (already done when the window's CONTINUE did it: then a check of refill.done)
    refill(pkg, disc.s);
    if (refill_only) return kOk;
    // 4. the launcher's window, then the game; its Change... shows the disc window again
    while (ui) {   // and the window again when the game has ended
        g_game_args_n = 0, g_game_args[0] = 0;   // --launcher with flags: the window's plan replaces them
        g_net = false, g_net_last[0] = 0;
        int r;
        for (;;) {
            r = run_launcher_ui(pkg, user, disc);
            if (r == kUiQuit) return kOk;
            if (r == kUiUpdate) {
                window_again();   // (a test's next script, the new version's)
                swap_run();
                continue;
            }
            if (r != kUiDisc) break;
            Str d = disc;   // kUiDisc: CANCEL keeps the disc it had
            if (disc_window(pkg, user, d, true, true)) {
                disc = d;
                save_settings(user, disc);
                Str m;
                note(m.add("disc (window, from the launcher): ").add(disc).s);
            }
            g_game_args_n = 0, g_game_args[0] = 0;
            g_net = false;
        }
        open_net_console();
        const int code = start_game(pkg, user, disc);
        if (r == kUiAlone || !window_again()) return code;
        if (g_con) {   // the session's console goes with it
            CloseHandle(g_con);
            g_con = nullptr;
            FreeConsole();
        }
    }
    return start_game(pkg, user, disc);
}

}   // namespace

extern "C" void __stdcall entry() {
    ExitProcess((UINT)run());
}
