// port/launcher/launcher_linux.cpp: ffcc-pc, the Linux release package's front door (the
// counterpart of launcher.cpp's ffcc-pc.exe: a minimal launcher,
// the FMA3 check, the Linux user dir).
//
// The package ships every file that holds a run of the disc's bytes hollowed: bin/ffcc, the pipeline seed. refill.txt says where each run's
// bytes are on the disc (an offset in the ISO) and what each file's SHA-256 must be afterwards; it
// holds no disc bytes. This program:
//   1. checks the CPU (FMA3 + the OS's AVX state: the game is built with -mfma);
//   2. picks the user dir: FFCC_USER_DIR, else <package>/user when the package's folder is
//      writable, else $XDG_DATA_HOME/ffcc-pc ($HOME/.local/share/ffcc-pc). Everything the game
//      writes goes there (saves, config, caches, texture packs, mods, logs, crash reports);
//      uninstall = delete both folders; launcher.log names the logs folder (and the fallback, when
//      taken), and FFCC_USER_DIR_KIND (package | fallback | env) tells the launcher's window which;
//   3. finds the disc: --disc PATH, FFCC_DISC, FFCC_ISO, the user dir's settings.ini `disc=`, else a
//      file picker (zenity or kdialog, when one is installed and a display is there); checks it as
//      bin/ffcc does (size, then SHA-1 against the pin, the hash cached in <user>/disc-sha1.txt by
//      full path + size + mtime, the same key bin/ffcc reads) and refuses anything but the pinned USA
//      dump (exit 3); an accepted disc is remembered in settings.ini;
//   4. refills the package once from the disc (each file written beside itself with its mode, its
//      SHA-256 checked, then renamed over the hollowed one; refill.done records the table's hash);
//   4b. (launcher.cpp's step 4b) when started with no game flags (or with
//      --launcher; never --headless or --no-launcher) shows the launcher's window, `bin/ffcc --launcher`
//      (port/online/launcher_ui.h: Play, Online with join codes; SDL3 on X11 or Wayland), and takes the
//      game flags from the plan it writes (closed: exit 0; no plan written, e.g. no display: the game
//      starts alone, as before the window existed); its output in <user>/logs/launcher-ui.log;
//   5. starts bin/ffcc with FFCC_DISC and FFCC_USER_DIR set, its stdout/stderr in
//      <user>/logs/ffcc-<time>.log, its crash report in <user>/logs/crash-<time>.json, the working
//      directory the user dir; and returns its exit code (128 + the signal when one ended it).
// Flags: --headless (no dialogs: messages to stderr and the log only; the game gets FFCC_HEADLESS=1
// unless set), --disc PATH, --check-disc (stop after step 3), --refill-only (stop after step 4),
// --launcher / --no-launcher (the window with game flags too / never); any
// other flag goes to bin/ffcc (the online flags `--netplay lan|hub --seat N --seats M --bind
// HOST:PORT --peer HOST:PORT ...`, port/p6/netcli.h). With --netplay the session's "[netplay]" lines
// (waiting for the others, connected, why it stopped) show in this terminal; the game's whole output
// still goes to its log (read through a pipe here).
// Exit codes: the game's, else 3 refused disc, 21 no disc, 22 refill failed, 23 CPU lacks FMA3,
// 24 the game didn't start, 25 no writable user dir or package, 26 an update is being installed, or couldn't be.
// The launcher's "Update to 1.7" (plan "update"): swap.h moves the files the window downloaded and checked, and this program
// starts the new version's; <package>/ffcc-update holds them meanwhile.
//
// The system's C library only (dynamically: glibc 2.39 or later, as bin/ffcc), no C++ runtime; the
// SHA-1 is port/compat/linux/sha1.h (bin/ffcc's own), the SHA-256 below. Built by
// tools/port/package.py --os linux in the build's own WSL distro, never by tools/linux/build.py.

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "../compat/linux/sha1.h"

#ifndef FFCC_PIN_DISC_SHA1
#error "FFCC_PIN_DISC_SHA1 and FFCC_PIN_DISC_SIZE come from config/pins.toml (tools/port/package.py)"
#endif

namespace {

enum Exit { kOk = 0, kRefused = 3, kNoDisc = 21, kRefill = 22, kCpu = 23, kStart = 24, kWrite = 25, kUpdating = 26 };
constexpr const char* kTitle = "Final Fantasy Crystal Chronicles (ffcc-pc)";
constexpr int kPath = PATH_MAX * 2;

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
    Str& add_rel(const char* rel) { return add(rel); }   // a package path
    Str& num(unsigned long long v) {
        char b[24];
        std::snprintf(b, sizeof b, "%llu", v);
        return add(b);
    }
};

bool g_headless = false;
int g_log = -1;
pid_t g_child = 0;

void write_fd(int fd, const char* s) {
    if (fd < 0) return;
    size_t n = std::strlen(s);
    while (n) {
        const ssize_t w = write(fd, s, n);
        if (w <= 0) return;
        s += w;
        n -= (size_t)w;
    }
}

void note(const char* s) {
    write_fd(g_log, s);
    write_fd(g_log, "\n");
    write_fd(2, "[ffcc-pc] ");
    write_fd(2, s);
    write_fd(2, "\n");
}

// --- dialogs: zenity or kdialog, when not headless and a display is there --------------------------
bool on_path(const char* prog, Str& out) {
    const char* path = std::getenv("PATH");
    if (!path || !*path) path = "/usr/local/bin:/usr/bin:/bin";
    while (*path) {
        const char* e = std::strchr(path, ':');
        const int len = e ? (int)(e - path) : (int)std::strlen(path);
        out = Str();
        for (int i = 0; i < len; ++i) {
            const char c[2] = {path[i], 0};
            out.add(c);
        }
        out.add("/").add(prog);
        if (len && access(out.s, X_OK) == 0) return true;
        path += len + (e ? 1 : 0);
    }
    return false;
}

// The dialog program: "zenity", "kdialog" or nullptr (headless, no display, none installed).
const char* dialog_tool(Str& exe) {   // (none in a test of the launcher's)
    if (g_headless || std::getenv("FFCC_LAUNCHER_TEST") || !(std::getenv("DISPLAY") || std::getenv("WAYLAND_DISPLAY"))) return nullptr;
    if (on_path("zenity", exe)) return "zenity";
    if (on_path("kdialog", exe)) return "kdialog";
    return nullptr;
}

// Runs argv; its stdout (up to n-1 bytes, the last newline cut) into out when out; true when it exited 0.
bool run_tool(char* const* argv, char* out, size_t n) {
    int fd[2] = {-1, -1};
    if (out && pipe(fd) != 0) return false;
    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        if (out) {
            dup2(fd[1], 1);
            close(fd[0]);
            close(fd[1]);
        }
        execv(argv[0], argv);
        _exit(127);
    }
    size_t got = 0;
    if (out) {
        close(fd[1]);
        ssize_t r;
        while (got + 1 < n && (r = read(fd[0], out + got, n - 1 - got)) > 0) got += (size_t)r;
        close(fd[0]);
        out[got] = 0;
        while (got && (out[got - 1] == '\n' || out[got - 1] == '\r')) out[--got] = 0;
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

void message(bool error, const char* msg) {
    Str exe;
    const char* tool = dialog_tool(exe);
    if (!tool) return;
    if (!std::strcmp(tool, "zenity")) {
        char* argv[] = {exe.s, (char*)(error ? "--error" : "--info"), (char*)"--no-markup", (char*)"--title", (char*)kTitle,
                        (char*)"--text", (char*)msg, nullptr};
        run_tool(argv, nullptr, 0);
    } else {
        char* argv[] = {exe.s, (char*)"--title", (char*)kTitle, (char*)(error ? "--error" : "--msgbox"), (char*)msg, nullptr};
        run_tool(argv, nullptr, 0);
    }
}

bool pick_disc(Str& out) {
    Str exe;
    const char* tool = dialog_tool(exe);
    if (!tool) return false;
    static char got[kPath];
    bool ok;
    if (!std::strcmp(tool, "zenity")) {
        char* argv[] = {exe.s, (char*)"--file-selection", (char*)"--title",
                        (char*)"Choose your Final Fantasy Crystal Chronicles (USA) disc image",
                        (char*)"--file-filter=GameCube disc image | *.iso *.gcm *.ISO *.GCM", (char*)"--file-filter=All files | *",
                        nullptr};
        ok = run_tool(argv, got, sizeof got);
    } else {
        char* argv[] = {exe.s, (char*)"--title", (char*)"Choose your Final Fantasy Crystal Chronicles (USA) disc image",
                        (char*)"--getopenfilename", (char*)".", (char*)"*.iso *.gcm|GameCube disc image", nullptr};
        ok = run_tool(argv, got, sizeof got);
    }
    if (!ok || !got[0]) return false;
    out = Str();
    out.add(got);
    return true;
}

[[noreturn]] void leave(int code) {
    if (g_log >= 0) close(g_log);
    std::exit(code);
}

[[noreturn]] void fail_plain(int code, const char* msg) {
    Str m;
    m.add(msg).add(" (exit ").num((unsigned)code).add(")");
    note(m.s);
    message(true, msg);
    leave(code);
}

void swap_give_up();   // swap.h: a new version that can't go on gives way to the old one
[[noreturn]] void fail(int code, const char* msg) {
    Str m;
    m.add(msg).add(" (exit ").num((unsigned)code).add(")");
    note(m.s);
    message(true, msg);
    swap_give_up();
    leave(code);
}

bool env(const char* name, Str& out) {
    const char* v = std::getenv(name);
    if (!v || !*v) return false;
    out = Str();
    out.add(v);
    return true;
}

bool is_dir(const char* p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

bool mkdirs(const char* path) {
    Str p;
    p.add(path);
    for (int i = 1; i < p.n; ++i)
        if (p.s[i] == '/') {
            p.s[i] = 0;
            mkdir(p.s, 0755);
            p.s[i] = '/';
        }
    mkdir(p.s, 0755);
    return is_dir(p.s);
}

bool writable_dir(const char* dir) {
    if (!mkdirs(dir)) return false;
    Str t;
    t.add(dir).add("/.ffcc-pc-write-test");
    const int fd = open(t.s, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    close(fd);
    unlink(t.s);
    return true;
}

// A whole file into memory (+1 NUL); nullptr when it can't be read.
char* slurp(const char* path, unsigned long long& size) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return nullptr;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size > (1ll << 31)) {
        close(fd);
        return nullptr;
    }
    char* b = (char*)std::malloc((size_t)st.st_size + 1);
    size_t got = 0;
    while (b && got < (size_t)st.st_size) {
        const ssize_t r = read(fd, b + got, (size_t)st.st_size - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (!b || got != (size_t)st.st_size) {
        std::free(b);
        return nullptr;
    }
    b[got] = 0;
    size = got;
    return b;
}

bool spit(const char* path, const void* data, size_t n, mode_t mode = 0644) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return false;
    const char* p = (const char*)data;
    bool ok = true;
    while (ok && n) {
        const ssize_t w = write(fd, p, n);
        ok = w > 0;
        if (ok) p += w, n -= (size_t)w;
    }
    ok = close(fd) == 0 && ok;
    if (ok) chmod(path, mode);   // the umask may have taken bits off (the refilled exe's x bits)
    return ok;
}

// --- SHA-256 (FIPS 180-4; the refill's per-file check) ----------------------------------------------
struct Sha256 {
    unsigned h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    unsigned long long bytes = 0;
    unsigned char buf[64];
    size_t n = 0;
    static unsigned ror(unsigned x, int k) { return (x >> k) | (x << (32 - k)); }
    void block(const unsigned char* p) {
        static const unsigned K[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
        unsigned w[64];
        for (int i = 0; i < 16; ++i) w[i] = unsigned(p[4 * i]) << 24 | unsigned(p[4 * i + 1]) << 16 | unsigned(p[4 * i + 2]) << 8 | p[4 * i + 3];
        for (int i = 16; i < 64; ++i) {
            const unsigned s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const unsigned s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        unsigned a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const unsigned t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
            const unsigned t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += hh;
    }
    void data(const void* d, size_t len) {
        const unsigned char* p = (const unsigned char*)d;
        bytes += len;
        if (n) {
            const size_t take = len < 64 - n ? len : 64 - n;
            std::memcpy(buf + n, p, take);
            n += take, p += take, len -= take;
            if (n == 64) block(buf), n = 0;
        }
        for (; len >= 64; p += 64, len -= 64) block(p);
        if (len) std::memcpy(buf, p, len), n = len;
    }
    void hex(char out[65]) {
        const unsigned long long bits = bytes * 8;
        const unsigned char one = 0x80, zero = 0;
        data(&one, 1);
        while (n != 56) data(&zero, 1);
        unsigned char len[8];
        for (int i = 0; i < 8; ++i) len[i] = (unsigned char)(bits >> (56 - 8 * i));
        data(len, 8);
        static const char* x = "0123456789abcdef";
        for (int i = 0; i < 32; ++i) {
            const unsigned char v = (unsigned char)(h[i / 4] >> (24 - 8 * (i % 4)));
            out[2 * i] = x[v >> 4], out[2 * i + 1] = x[v & 15];
        }
        out[64] = 0;
    }
};

void sha256_mem(const void* p, size_t n, char out[65]) {
    Sha256 h;
    h.data(p, n);
    h.hex(out);
}

bool sha1_file(const char* path, char out[41]) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    const size_t chunk = 8u << 20;
    unsigned char* buf = (unsigned char*)std::malloc(chunk);
    ffcc::sha1::Ctx c;
    ssize_t r = 0;
    while (buf && (r = read(fd, buf, chunk)) > 0) ffcc::sha1::update(c, buf, (size_t)r);
    close(fd);
    const bool ok = buf && r == 0;
    std::free(buf);
    if (!ok) return false;
    unsigned char d[20];
    ffcc::sha1::finish(c, d);
    static const char* x = "0123456789abcdef";
    for (int i = 0; i < 20; ++i) out[2 * i] = x[d[i] >> 4], out[2 * i + 1] = x[d[i] & 15];
    out[40] = 0;
    return true;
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

// --- the disc (as port/main.cpp check_disc over port/compat/linux/win32_lite.cpp) ---------------
// true when it is the pin; else why not (into `why`). `path` is absolute (run() makes it so).
bool check_disc(const char* path, const Str& user, Str& why) {
    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode)) {
        why.add("cannot read ").add(path);
        return false;
    }
    const unsigned long long size = (unsigned long long)st.st_size;
    // bin/ffcc's key: the mtime as a FILETIME (100 ns ticks since 1601), win32_lite's to_filetime
    const unsigned long long mtime =
        (unsigned long long)st.st_mtim.tv_sec * 10000000ull + (unsigned long long)st.st_mtim.tv_nsec / 100 + 116444736000000000ull;
    if (size != (unsigned long long)FFCC_PIN_DISC_SIZE) {
        why.add("size ").num(size).add(" is not the pinned disc's ").num((unsigned long long)FFCC_PIN_DISC_SIZE);
        return false;
    }
    Str key;
    key.add(path).add("|").num(size).add("|").num(mtime);
    Str cache;
    cache.add(user).add("/disc-sha1.txt");
    char hex[41] = {};
    unsigned long long cn = 0;
    if (char* c = slurp(cache.s, cn)) {
        char* sp = std::strrchr(c, ' ');
        if (sp && sp - c == key.n && std::strlen(sp + 1) >= 40) {
            *sp = 0;
            if (!std::strcmp(c, key.s)) std::memcpy(hex, sp + 1, 40);
        }
        std::free(c);
    }
    if (!hex[0]) {
        note("hashing the disc (SHA-1, once; cached in the user dir)");
        if (!sha1_file(path, hex)) {
            why.add("read or hash failed: ").add(path);
            return false;
        }
        Str line;
        line.add(key).add(" ").add(hex);
        spit(cache.s, line.s, (size_t)line.n);
    }
    if (std::strcmp(hex, FFCC_PIN_DISC_SHA1) != 0) {
        why.add("SHA-1 ").add(hex).add(" is not the pinned USA disc's " FFCC_PIN_DISC_SHA1);
        return false;
    }
    return true;
}

// settings.ini: `disc=PATH` (the setting the front door keeps; the launcher's window keeps its options there
// too: their lines stay as they are when the disc is written)
bool settings_disc(const Str& user, Str& out) {
    Str p;
    p.add(user).add("/settings.ini");
    unsigned long long n = 0;
    char* t = slurp(p.s, n);
    if (!t) return false;
    bool got = false;
    for (char* line = t; *line;) {
        char* end = line;
        while (*end && *end != '\n' && *end != '\r') ++end;
        const char c = *end;
        *end = 0;
        if (!std::strncmp(line, "disc=", 5) && line[5]) {
            out = Str();
            out.add(line + 5);
            got = true;
        }
        line = c ? end + 1 : end;
    }
    std::free(t);
    return got;
}

void save_settings(const Str& user, const Str& disc) {
    Str p, head;
    p.add(user).add("/settings.ini");
    head.add("; ffcc-pc settings (the launcher's; delete to choose the disc again)\ndisc=").add(disc).add("\n");
    unsigned long long n = 0;
    char* old = slurp(p.s, n);   // the other lines (the window's options), kept
    char* body = (char*)std::malloc((size_t)head.n + (size_t)n + 2);
    if (!body) {
        std::free(old);
        return;
    }
    size_t k = 0;
    std::memcpy(body, head.s, (size_t)head.n);
    k += (size_t)head.n;
    for (char* line = old; line && *line;) {
        char* end = line;
        while (*end && *end != '\n') ++end;
        const size_t len = (size_t)(end - line);
        const bool ours = !std::strncmp(line, "disc=", 5) || !std::strncmp(line, "; ffcc-pc settings", 18);
        if (!ours && len && !(len == 1 && *line == '\r')) {
            std::memcpy(body + k, line, len);
            k += len;
            body[k++] = '\n';
        }
        line = *end ? end + 1 : end;
    }
    spit(p.s, body, k);
    std::free(body);
    std::free(old);
}

// --- the refill (refill.txt; the format of launcher.cpp's) -----------------------------------------
char* take_line(char*& p) {
    char* s = p;
    while (*p && *p != '\r' && *p != '\n') ++p;
    if (*p == '\r') *p++ = 0;
    if (*p == '\n') *p++ = 0;
    return s;
}
char* tok(char*& q) {
    while (*q == ' ' || *q == '\t') ++q;
    char* s = q;
    while (*q && *q != ' ' && *q != '\t') ++q;
    if (*q) *q++ = 0;
    return s;
}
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

// --- an update's swap (swap.h, shared with launcher.cpp) ------------------------------------------------
constexpr const char *kSep = "/", *kFrontDoor = "ffcc-pc", *kKept = nullptr;   // (a running program's file can be replaced)
int g_swap_lock = -1;
char** g_argv = nullptr;

bool seq(const char* a, const char* b) { return !std::strcmp(a, b); }
void* alloc(size_t n) { return std::malloc(n ? n : 1); }
void release(void* p) { std::free(p); }
void env_set(const char* k, const char* v) { setenv(k, v, 1); }
void env_drop(const char* k) { unsetenv(k); }
void nap() { usleep(100000); }

enum TreeHow { kLook, kFolders, kAll };
int g_patience;   // tenths of a second left for files something holds (swap.h fills it)

bool gone() { return errno == ENOENT || errno == ENOTDIR; }
bool fs_exists(const char* p) {
    struct stat st;
    return lstat(p, &st) == 0 || !gone();
}
bool held(int& i) {   // the last call failed, and may not in a moment
    if ((errno != EBUSY && errno != ETXTBSY && errno != EACCES && errno != EPERM) || g_patience <= 0 || ++i > 20) return false;
    --g_patience;
    nap();
    return true;
}
long long fs_size(const char* p) {
    struct stat st;
    return lstat(p, &st) == 0 && S_ISREG(st.st_mode) ? (long long)st.st_size : -1;
}
void sync_dir(const char* p) {   // the folder p is in: its names reach the disk
    Str d;
    d.add(p);
    if (char* s = std::strrchr(d.s, '/')) *s = 0;
    const int fd = open(d.s, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) fsync(fd), close(fd);
}
bool fs_move(const char* from, const char* to) {
    int i = 0;
    do {
        if (fs_exists(to)) return false;
        if (rename(from, to) == 0) return true;
    } while (held(i));
    return false;
}
void fs_dirs(const char* p) {
    Str d;
    d.add(p);
    if (char* s = std::strrchr(d.s, '/')) *s = 0;
    mkdirs(d.s);
}
bool fs_drop_dir(const char* p) { return rmdir(p) == 0; }
bool fs_delete(const char* p) {
    int i = 0;
    do if (unlink(p) == 0 || gone()) return true;
    while (held(i));
    return false;
}
bool fs_put(const char* p, const char* text) {
    Str t;
    t.add(p).add(".new");
    const int fd = open(t.s, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    const bool ok = write(fd, text, std::strlen(text)) == (ssize_t)std::strlen(text) && fsync(fd) == 0;
    sync();   // the moves before it, too
    if (close(fd) != 0 || !ok) return false;
    int i = 0;
    do if (rename(t.s, p) == 0) return sync_dir(p), true;
    while (held(i));
    return false;
}
bool fs_tree(const char* dir, TreeHow how) {
    DIR* d = opendir(dir);
    bool found = !d && !gone();
    while (dirent* e = d ? readdir(d) : nullptr) {
        if (seq(e->d_name, ".") || seq(e->d_name, "..")) continue;
        Str p;
        p.add(dir).add("/").add(e->d_name);
        struct stat st;
        if (lstat(p.s, &st) == 0 && S_ISDIR(st.st_mode)) found = fs_tree(p.s, how) || found;
        else if (how != kAll) found = true;
        else fs_delete(p.s);
    }
    if (d) closedir(d);
    if (how != kLook) rmdir(dir);
    return found;
}
Str swap_path(const char* part, const char* rel);
bool swap_lock() {
    if (g_swap_lock >= 0) return true;
    const int fd = open(swap_path("lock", nullptr).s, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    struct stat a, b;   // (the file of that name, not one deleted meanwhile)
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0 && fstat(fd, &a) == 0 && stat(swap_path("lock", nullptr).s, &b) == 0 && a.st_ino == b.st_ino) g_swap_lock = fd;
    else if (fd >= 0) close(fd);
    return g_swap_lock >= 0;
}
void swap_unlock(bool drop) {
    if (drop && g_swap_lock >= 0) unlink(swap_path("lock", nullptr).s);
    if (g_swap_lock >= 0) close(g_swap_lock);
    g_swap_lock = -1;
}

#include "swap.h"

bool swap_front_in() {
    const Str at = swap_home(kFrontDoor), kept = swap_path("old", kFrontDoor), copy = swap_path("front.new");
    fs_dirs(kept.s);
    if (link(at.s, kept.s) != 0) {   // a file system without links: a copy, whole before it has the name
        unsigned long long n = 0;
        char* b = slurp(at.s, n);
        const bool ok = b && spit(copy.s, b, (size_t)n, 0755);
        std::free(b);
        sync();
        if (!ok || !swap_move(copy, kept)) return false;
    }
    return rename(swap_path("new", kFrontDoor).s, at.s) == 0;
}
bool same_bytes(const char* a, const char* b) {
    unsigned long long n = 0, m = 0;
    char *x = slurp(a, n), *y = slurp(b, m);
    const bool same = x && y && n == m && !std::memcmp(x, y, (size_t)n);
    release(x), release(y);
    return same;
}
bool swap_front_back() {
    const Str at = swap_home(kFrontDoor), kept = swap_path("old", kFrontDoor);
    if (!fs_exists(kept.s)) return true;   // never moved
    if (fs_exists(at.s) && !same_bytes(at.s, kept.s) && !swap_front_is_new() && !swap_aside(at, kFrontDoor)) return false;
    return rename(kept.s, at.s) == 0 && fs_delete(kept.s);   // (two names of one file: rename does nothing)
}

[[noreturn]] void swap_restart() {
    const Str exe = swap_home(kFrontDoor);
    execv(exe.s, g_argv);
    fail_plain(kStart, "The game didn't start: open ffcc-pc again.");
}

bool read_at(int fd, unsigned long long off, void* dst, size_t n) {
    char* p = (char*)dst;
    while (n) {
        const ssize_t r = pread(fd, p, n, (off_t)off);
        if (r <= 0) return false;
        p += r, off += (unsigned long long)r, n -= (size_t)r;
    }
    return true;
}

void refill(const Str& pkg, const char* disc) {
    Str table, done;
    table.add(pkg).add("/refill.txt");
    done.add(pkg).add("/refill.done");
    unsigned long long tn = 0;
    char* t = slurp(table.s, tn);
    if (!t) fail(kRefill, "refill.txt is missing from the package: unpack the package again");
    char tsha[65];
    sha256_mem(t, (size_t)tn, tsha);
    unsigned long long dn = 0;
    if (char* d = slurp(done.s, dn)) {
        const bool same = dn >= 64 && (d[64] = 0, !std::strcmp(d, tsha));
        std::free(d);
        if (same) {
            std::free(t);
            note("the package is refilled");
            return;
        }
    }
    const int iso = open(disc, O_RDONLY | O_CLOEXEC);
    if (iso < 0) fail(kRefill, "the disc can't be opened for the refill");
    char* p = t;
    if (std::strcmp(take_line(p), "ffcc-pc refill 1") != 0) fail(kRefill, "refill.txt: not a refill table (unpack the package again)");
    int files = 0, refilled = 0;
    while (*p) {
        char* q = take_line(p);
        char* kw = tok(q);
        if (std::strcmp(kw, "file") != 0) continue;   // disc_size, disc_sha1 (the disc is checked), blank lines
        unsigned long long size = 0, nruns = 0;
        const bool ok = u64(tok(q), size);
        char* full = tok(q);
        char* hollow = tok(q);
        const bool ok2 = u64(tok(q), nruns);
        char* rel = rest(q);
        if (!*rel || !ok || !ok2 || std::strlen(full) != 64 || std::strlen(hollow) != 64 || std::strstr(rel, ".."))
            fail(kRefill, "refill.txt: a bad file line");
        Str path, tmp;
        path.add(pkg).add("/").add(rel);
        tmp.add(path).add(".refill");
        ++files;
        struct stat st;
        unsigned long long n = 0;
        char* b = stat(path.s, &st) == 0 ? slurp(path.s, n) : nullptr;
        if (!b || n != size) {
            Str m;
            fail(kRefill, m.add("missing or damaged: ").add(rel).add(" (unpack the package again)").s);
        }
        char have[65];
        sha256_mem(b, (size_t)n, have);
        const bool already = !std::strcmp(have, full);
        if (!already && std::strcmp(have, hollow) != 0) {
            Str m;
            fail(kRefill, m.add("changed since packaging: ").add(rel).add(" (unpack the package again)").s);
        }
        for (unsigned long long i = 0; i < nruns; ++i) {
            char* rl = take_line(p);
            char* k = tok(rl);
            unsigned long long off = 0, len = 0, doff = 0;
            const bool r = !std::strcmp(k, "run") && u64(tok(rl), off) && u64(tok(rl), len) && u64(tok(rl), doff);
            if (!r || off + len > size || doff + len > (unsigned long long)FFCC_PIN_DISC_SIZE)
                fail(kRefill, "refill.txt: a bad run line");
            if (!already && !read_at(iso, doff, b + off, (size_t)len)) fail(kRefill, "the disc could not be read");
        }
        if (!already) {
            sha256_mem(b, (size_t)n, have);
            if (std::strcmp(have, full) != 0) {
                Str m;
                fail(kRefill, m.add("refilled ").add(rel).add(" does not hash to the build's SHA-256 (a different disc?)").s);
            }
            if (!spit(tmp.s, b, (size_t)n, st.st_mode & 07777) || rename(tmp.s, path.s) != 0) {
                unlink(tmp.s);
                Str m;
                fail(kWrite, m.add("can't write ").add(path).add(": move the folder somewhere you can write to").s);
            }
            ++refilled;
        }
        std::free(b);
    }
    close(iso);
    std::free(t);
    if (!spit(done.s, tsha, 64)) fail(kWrite, "can't write refill.done in the package");
    Str m;
    note(m.add("refilled ").num((unsigned)refilled).add(" of ").num((unsigned)files).add(" files from the disc").s);
}

// --- the game ------------------------------------------------------------------------------------
void prune_logs(const Str& logs, const char* prefix, int keep) {
    dirent** names = nullptr;
    const int n = scandir(logs.s, &names, nullptr, alphasort);   // names carry the time: oldest first
    if (n < 0) return;
    int matching = 0;
    for (int i = 0; i < n; ++i)
        if (!std::strncmp(names[i]->d_name, prefix, std::strlen(prefix))) ++matching;
    for (int i = 0; i < n; ++i) {
        if (!std::strncmp(names[i]->d_name, prefix, std::strlen(prefix)) && matching > keep) {
            Str p;
            unlink(p.add(logs).add("/").add(names[i]->d_name).s);
            --matching;
        }
        std::free(names[i]);
    }
    std::free(names);
}

volatile sig_atomic_t g_told_to_stop = 0;
void forward(int sig) {
    g_told_to_stop = 1;
    if (g_child > 0) kill(g_child, sig);
}

// the flags this program doesn't take go to the game (the online flags, port/p6/netcli.h); with
// --netplay the game's output is read here: all of it to the log, its "[netplay]" lines (waiting for the
// others, connected, why a session stopped) to this terminal too.
constexpr int kMaxGameArgs = 192;   // the launcher's plan: two per option (--option NAME=VALUE)
char* g_game_args[kMaxGameArgs];
int g_game_argc = 0;
bool g_net = false;
char g_net_last[512];   // the last "[netplay]" line: a stopped session's reason

void tee(int from, int log_fd) {
    char buf[4096], line[512];
    int ln = 0;
    ssize_t got;
    for (;;) {
        got = read(from, buf, sizeof buf);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        if (log_fd >= 0) {
            const char* p = buf;
            size_t n = (size_t)got;
            while (n) {
                const ssize_t w = write(log_fd, p, n);
                if (w <= 0) break;
                p += w, n -= (size_t)w;
            }
        }
        for (ssize_t i = 0; i < got; ++i) {
            const char c = buf[i];
            if (c != '\n') {
                if (ln < (int)sizeof line - 1) line[ln++] = c;
                continue;
            }
            line[ln] = 0;
            if (!std::strncmp(line, "[netplay]", 9) || !std::strncmp(line, "[net] ", 6)) {   // the session's lines
                write_fd(2, line);
                write_fd(2, "\n");
                std::memcpy(g_net_last, line, (size_t)ln + 1);
            }
            ln = 0;
        }
    }
}

// the launcher's window, `bin/ffcc --launcher --plan <user>/launcher-plan.txt` (launcher.cpp's
// run_launcher_ui on POSIX). Its output goes to <user>/logs/launcher-ui.log. The plan's first line is
// "start" or "quit", then the game's flags, one per line, which become this program's game flags (online:
// the "[netplay]" lines in this terminal as with typed flags). Returns kUiQuit when the player quit, kUiDisc for
// the Play page's Change... (plan "disc": the picker again), else kUiStart; a window that
// wrote no plan (it didn't start: no display, exit N) is noted, and the game starts alone (kUiAlone).
enum UiResult { kUiQuit, kUiStart, kUiDisc, kUiAlone, kUiUpdate };   // kUiAlone: it wrote no plan; kUiUpdate: swap.h
int run_launcher_ui(const Str& pkg, const Str& user, const Str& disc) {
    Str exe, plan, out;
    exe.add(pkg).add("/bin/ffcc");
    plan.add(user).add("/launcher-plan.txt");
    out.add(user).add("/logs/launcher-ui.log");
    unlink(plan.s);
    setenv("FFCC_DISC", disc.s, 1);
    setenv("FFCC_USER_DIR", user.s, 1);
    {
        Str m;
        note(m.add("the launcher's window: ").add(exe).add(" --launcher --plan ").add(plan).s);
    }
    const pid_t pid = fork();
    if (pid == 0) {
        const int lf = open(out.s, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        const int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        if (lf >= 0) dup2(lf, 1), dup2(lf, 2);
        if (chdir(user.s) == 0) {
            char* argv[] = {exe.s, (char*)"--launcher", (char*)"--plan", plan.s, nullptr};
            execv(exe.s, argv);
        }
        _exit(127);
    }
    int code = -1;
    if (pid > 0) {
        g_child = pid;
        struct sigaction sa{};
        sa.sa_handler = forward;
        sigaction(SIGINT, &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);
        sigaction(SIGHUP, &sa, nullptr);
        int st = 0;
        for (pid_t w; (w = waitpid(pid, &st, g_swap.pending ? WNOHANG : 0)) == 0 || (w < 0 && errno == EINTR);)
            if (w == 0) nap(), swap_settle();
        g_child = 0;
        code = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1;
    }
    env_drop("FFCC_UPDATE_FAILED");   // said once
    swap_after_window();
    unsigned long long size = 0;
    char* text = slurp(plan.s, size);
    if (pid <= 0 || !text) {
        Str w;
        if (pid <= 0) w.add("the launcher's window wrote no plan (fork failed");
        else w.add("the launcher's window wrote no plan (exit ").num((unsigned)code);
        note(w.add("): starting the game alone; its log: ").add(out).s);
        std::free(text);
        return kUiAlone;
    }
    char* p = text;
    const char* first = take_line(p);
    if (!std::strcmp(first, "disc")) {
        note("the launcher's Change...: the picker");
        std::free(text);
        return kUiDisc;
    }
    if (seq(first, "update")) {
        std::free(text);
        return kUiUpdate;
    }
    if (std::strcmp(first, "start") != 0) {
        note("the player closed the launcher");
        std::free(text);
        return kUiQuit;
    }
    Str flags;
    while (*p) {
        const char* a = take_line(p);
        if (!*a) continue;
        if (g_game_argc >= kMaxGameArgs) fail(kStart, "the launcher's plan is too long");
        if (!std::strcmp(a, "--netplay")) g_net = true;
        g_game_args[g_game_argc++] = strdup(a);   // kept for the game's exec (the plan's text is freed)
        flags.add(" ").add(a);
    }
    Str n;
    note(n.add("the launcher's plan: start").add(flags.n ? flags.s : " (alone)").s);
    std::free(text);
    return kUiStart;
}

// launcher.cpp's: a package made with package.py --playtest says so in its manifest.json
bool playtest_package(const Str& pkg) {
    Str p;
    unsigned long long n = 0;
    char* t = slurp(p.add(pkg).add("/manifest.json").s, n);
    const bool yes = t && std::strstr(t, "\"playtest\": true");
    std::free(t);
    return yes;
}

// The launcher's window comes back after a game it started. Not when this program was told to stop (a signal, passed on
// to the game), and not in a test, whose script would only start another: there FFCC_LAUNCHER_BACK names the script of
// one more window.
bool window_again() {
    Str s;
    if (g_told_to_stop) return false;
    if (!env("FFCC_LAUNCHER_TEST", s)) return true;
    Str next;
    if (!env("FFCC_LAUNCHER_BACK", next)) return false;
    setenv("FFCC_LAUNCHER_TEST", next.s, 1);
    unsetenv("FFCC_LAUNCHER_BACK");
    return true;
}

// The new version stays this program's child, so a terminal keeps it
void swap_new_version() {
    Str kind, log;
    if (env("FFCC_USER_DIR", log)) log.add("/logs/launcher.log");
    if (env("FFCC_USER_DIR_KIND", kind) && !seq(kind.s, "env")) env_drop("FFCC_USER_DIR");
    env_set("FFCC_UPDATE_CHILD", "1");
    if (g_log >= 0) close(g_log);   // the new version writes the same one
    g_log = -1;
    const Str exe = swap_home(kFrontDoor), up = swap_path("up");
    const pid_t pid = fork();
    if (pid == 0) {
        char* argv[] = {(char*)exe.s, (char*)"--launcher", nullptr};
        execv(exe.s, argv);
        _exit(127);
    }
    if (pid > 0) {
        g_child = pid;
        struct sigaction sa{};
        sa.sa_handler = forward;
        sigaction(SIGINT, &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);
        sigaction(SIGHUP, &sa, nullptr);
        int st = 0;
        bool opened = false;
        for (pid_t w; (w = waitpid(pid, &st, opened ? 0 : WNOHANG)) == 0 || (w < 0 && errno == EINTR);) {
            if (w == 0) nap();
            if (!opened && fs_exists(up.s)) opened = true, swap_unlock(false);   // the new version tidies up
        }
        g_child = 0;
        if (opened || fs_exists(up.s)) std::exit(WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1);
    }
    env_drop("FFCC_UPDATE_CHILD");
    g_log = open(log.s, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
}

int start_game(const Str& pkg, const Str& user, const Str& disc) {
    Str exe, logs, out, crash;
    exe.add(pkg).add("/bin/ffcc");
    logs.add(user).add("/logs");
    char stamp[32];
    const time_t now = time(nullptr);
    struct tm lt;
    localtime_r(&now, &lt);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &lt);
    out.add(logs).add("/ffcc-").add(stamp).add(".log");
    crash.add(logs).add("/crash-").add(stamp).add(".json");
    setenv("FFCC_DISC", disc.s, 1);
    setenv("FFCC_USER_DIR", user.s, 1);
    Str tmp;
    const bool own_crash = !env("FFCC_CRASH_JSON", tmp);
    if (own_crash) setenv("FFCC_CRASH_JSON", crash.s, 1);
    // a playtest build records the run's inputs beside its log (port/debug/play_record.h)
    Str rec;
    rec.add(logs).add("/play-").add(stamp).add(".rec");
    const bool own_rec = !env("FFCC_PLAY_RECORD", tmp) && playtest_package(pkg);
    if (own_rec) setenv("FFCC_PLAY_RECORD", rec.s, 1);
    Str mods;
    mods.add(user).add("/mods");
    if (!env("FFCC_MODS", tmp) && is_dir(mods.s)) setenv("FFCC_MODS", mods.s, 1);
    if (g_headless && !env("FFCC_HEADLESS", tmp)) setenv("FFCC_HEADLESS", "1", 1);
    {
        Str m;
        note(m.add("starting ").add(exe).add(", log ").add(out).s);
    }
    int err[2];   // the exec's errno, back from the child (closed on a successful exec)
    if (pipe2(err, O_CLOEXEC) != 0) fail(kStart, "the game didn't start: pipe failed");
    int outp[2] = {-1, -1};   // online: the game's output, read here (tee)
    if (g_net && pipe2(outp, O_CLOEXEC) != 0) fail(kStart, "the game didn't start: pipe failed");
    const pid_t pid = fork();
    if (pid < 0) fail(kStart, "the game didn't start: fork failed");
    if (pid == 0) {
        close(err[0]);
        const int lf = g_net ? outp[1] : open(out.s, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        const int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        if (lf >= 0) dup2(lf, 1), dup2(lf, 2);
        if (chdir(user.s) == 0) {
            char* argv[kMaxGameArgs + 2];
            int n = 0;
            argv[n++] = exe.s;
            for (int i = 0; i < g_game_argc; ++i) argv[n++] = g_game_args[i];
            argv[n] = nullptr;
            execv(exe.s, argv);
        }
        const int e = errno;
        (void)!write(err[1], &e, sizeof e);
        _exit(127);
    }
    close(err[1]);
    g_child = pid;
    struct sigaction sa{};
    sa.sa_handler = forward;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);
    int e = 0;
    ssize_t r;
    while ((r = read(err[0], &e, sizeof e)) < 0 && errno == EINTR) {
    }
    close(err[0]);
    if (g_net) {   // until the game closes its output (it exits)
        close(outp[1]);
        const int lf = open(out.s, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        tee(outp[0], lf);
        close(outp[0]);
        if (lf >= 0) close(lf);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
    }
    g_child = 0;
    if (r == (ssize_t)sizeof e) {
        Str m;
        fail(kStart, m.add("the game didn't start: ").add(exe).add(" (").add(std::strerror(e)).add(")").s);
    }
    const int code = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1;
    if (own_crash) unsetenv("FFCC_CRASH_JSON");   // each game its own (the launcher comes back)
    if (own_rec) unsetenv("FFCC_PLAY_RECORD");
    prune_logs(logs, "ffcc-", 10);
    prune_logs(logs, "crash-", 10);
    prune_logs(logs, "play-", 10);
    {
        Str m;
        note(m.add("the game exited with ").num((unsigned)code).s);
    }
    static const char kOver[] = "[net] session over: ";   // a player quit: no fault (port/p6/net.cpp fail)
    if (code == 74 && g_net && !std::strncmp(g_net_last, kOver, sizeof kOver - 1)) {
        message(false, g_net_last + sizeof kOver - 1);
    } else if (code) {
        Str w;
        // 74: the session failed (a peer left, no peer, refused), 75: this player's game desynced
        w.add(g_net && (code == 74 || code == 75) ? "The online session stopped (exit code " : "The game stopped (exit code ")
            .num((unsigned)code).add(").");
        if (g_net && g_net_last[0]) w.add("\n\n").add(g_net_last);
        w.add("\n\nIts log: ").add(out);
        struct stat cs;
        if (stat(crash.s, &cs) == 0) w.add("\nCrash report: ").add(crash);
        message(false, w.s);
    }
    return code;
}

int run(int argc, char** argv) {
    bool check_only = false, refill_only = false, want_ui = false, no_ui = false;
    Str disc_arg;
    for (int a = 1; a < argc; ++a) {
        if (!std::strcmp(argv[a], "--headless")) g_headless = true;
        else if (!std::strcmp(argv[a], "--launcher")) want_ui = true;
        else if (!std::strcmp(argv[a], "--no-launcher")) no_ui = true;
        else if (!std::strcmp(argv[a], "--check-disc")) check_only = true;
        else if (!std::strcmp(argv[a], "--refill-only")) refill_only = true;
        else if (!std::strcmp(argv[a], "--disc") && a + 1 < argc) disc_arg.add(argv[++a]);
        else if (g_game_argc < kMaxGameArgs) {   // the game's (the online flags)
            if (!std::strcmp(argv[a], "--netplay")) g_net = true;
            g_game_args[g_game_argc++] = argv[a];
        } else {
            fail(kStart, "too many arguments");
        }
    }
    // the launcher's window with no game flags (a start from a file manager or a bare
    // ./ffcc-pc), or with --launcher
    const bool ui = !g_headless && !no_ui && (want_ui || g_game_argc == 0);
    // the package's folder: this program's own
    static char self[kPath];
    const ssize_t sn = readlink("/proc/self/exe", self, sizeof self - 1);
    if (sn <= 0) fail(kWrite, "can't find the package's folder (/proc/self/exe)");
    self[sn] = 0;
    if (char* sl = std::strrchr(self, '/')) *sl = 0;
    Str pkg;
    pkg.add(self[0] ? self : "/");
    // the user dir
    Str user;
    const char* kind = "env";   // FFCC_USER_DIR_KIND, the launcher's window names the fallback
    if (!env("FFCC_USER_DIR", user)) {
        kind = "package";
        user.add(pkg).add("/user");
        if (!writable_dir(user.s)) {
            Str base;
            kind = "fallback";
            user = Str();
            if (env("XDG_DATA_HOME", base) && base.s[0] == '/') user.add(base).add("/ffcc-pc");
            else if (env("HOME", base)) user.add(base).add("/.local/share/ffcc-pc");
        }
    }
    if (!user.n || !writable_dir(user.s)) fail(kWrite, "no writable user folder (beside the package or in $XDG_DATA_HOME)");
    setenv("FFCC_USER_DIR_KIND", kind, 1);
    Str logs;
    logs.add(user).add("/logs");
    mkdirs(logs.s);
    Str lp;
    lp.add(logs).add("/launcher.log");
    g_log = open(lp.s, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    {
        Str m;
        note(m.add("package ").add(pkg).add(", user dir ").add(user).s);
        Str l;
        note(l.add("logs folder: ").add(logs).add(" (this file, the launcher window's launcher-ui.log, each game's ffcc-<time>.log and crash report)").s);
        if (!std::strcmp(kind, "fallback")) {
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
    else if (Str t; dialog_tool(t)) {
        message(false, "Choose your own dump of the Final Fantasy Crystal Chronicles (USA) disc.\n\n"
                       "Only the unmodified USA disc image (.iso) is accepted.");
        if (!pick_disc(disc)) fail(kNoDisc, "No disc chosen.");
        from.add("picker");
        from_ui = true;
    } else {
        fail(kNoDisc, "No disc: pass --disc PATH, set FFCC_DISC, or put disc=PATH in the user folder's settings.ini");
    }
    for (;;) {
        // absolute, so bin/ffcc (started in the user dir) finds the same file under the same cache key
        static char real[kPath];
        if (realpath(disc.s, real)) disc = Str(), disc.add(real);
        Str m;
        note(m.add("disc (").add(from).add("): ").add(disc).s);
        why = Str();
        if (check_disc(disc.s, user, why)) break;
        Str r;
        r.add("Refusing the disc ").add(disc).add(":\n").add(why).add("\n\nOnly the unmodified USA disc dump is accepted.");
        Str t;
        if (!dialog_tool(t)) fail(kRefused, r.s);
        message(true, r.s);
        if (!pick_disc(disc)) fail(kRefused, r.s);
        from = Str();
        from.add("picker");
        from_ui = true;
    }
    note("the disc is the pinned USA dump");
    if (from_ui || disc_arg.n) save_settings(user, disc);
    if (check_only) return kOk;
    // 3. the refill
    refill(pkg, disc.s);
    if (refill_only) return kOk;
    // 4. the launcher's window, then the game
    while (ui) {   // and the window again when the game has ended
        g_game_argc = 0;   // --launcher with flags: the window's plan replaces them
        g_net = false, g_net_last[0] = 0;
        int r;
        for (;;) {
            r = run_launcher_ui(pkg, user, disc);
            if (r == kUiQuit) return kOk;
            if (r == kUiUpdate) {
                window_again();   // (a test's next script, the new version's)
                swap_run();
                if (g_told_to_stop) return kOk;
                continue;
            }
            if (r != kUiDisc) break;
            // kUiDisc: the picker; a refused or cancelled choice keeps the disc it had
            Str d, w;
            if (pick_disc(d)) {
                static char real[kPath];
                if (realpath(d.s, real)) d = Str(), d.add(real);
                if (check_disc(d.s, user, w)) {
                    disc = d;
                    save_settings(user, disc);
                    Str m;
                    note(m.add("disc (picker, from the launcher): ").add(disc).s);
                } else {
                    Str r2;
                    r2.add("Refusing the disc ").add(d).add(":\n").add(w).add("\n\nOnly the unmodified USA disc dump is accepted.");
                    note(r2.s);
                    message(true, r2.s);
                }
            }
            g_game_argc = 0;
            g_net = false;
        }
        const int code = start_game(pkg, user, disc);
        if (r == kUiAlone || !window_again()) return code;
    }
    return start_game(pkg, user, disc);
}

}   // namespace

int main(int argc, char** argv) {
    g_argv = argv;
    const int code = run(argc, argv);
    if (g_log >= 0) close(g_log);
    return code;
}
