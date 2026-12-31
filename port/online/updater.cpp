// port/online/updater.cpp (see updater.h)
#define _CRT_SECURE_NO_WARNINGS
#include "updater.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "../achievements/http.h"
#include "json.h"
#include "public_repo.h"
#include "relay_crypto.h"

// stb_image's inflate (compiled in port/achievements/achievements.cpp): a whole raw deflate stream into olen bytes;
// the bytes written, -1 for a damaged stream or one that doesn't fit
extern "C" int stbi_zlib_decode_noheader_buffer(char* obuffer, int olen, const char* ibuffer, int ilen);

namespace fs = std::filesystem;

namespace ffcc::updater {

namespace {

#ifdef _WIN32
constexpr const char kAsset[] = "ffcc-pc-windows.zip", kTop[] = "ffcc-pc-windows/", kFront[] = "ffcc-pc.exe", kGame[] = "bin/ffcc.exe";
#else
constexpr const char kAsset[] = "ffcc-pc-linux.tar.gz", kTop[] = "ffcc-pc-linux/", kFront[] = "ffcc-pc", kGame[] = "bin/ffcc";
#endif
constexpr long long kMostDownload = 512ll << 20, kMostUnpacked = 1500ll << 20;   // today 33 MB and 211 MB
constexpr int kDownloadShare = 90;   // of the progress shown; the rest is unpacking and checking
const char* const kBeside[] = {"manifest.json", "refill.txt", "refill.done"};   // the package's files its manifest doesn't list

struct Fail {
    const char* why;
    std::string detail;
    bool page = false;
};
constexpr char kOffline[] = "The update couldn't be downloaded. Check your connection and try again.";
constexpr char kBroken[] = "The update couldn't be downloaded. Try again, or download it from its page.";
constexpr char kCant[] = "This update can't be installed here, so download it from its page.";
constexpr char kLocked[] = "The game's folder can't be written to, so download the new version from its page.";
constexpr char kNoRoom[] = "There isn't enough free space for the update.";
constexpr char kNoSum[] = "This update can't be checked, so download it from its page.";
constexpr char kOther[] = "Another window is already updating the game.";

struct Cancelled {};

std::string test_url() {
    const char* t = getenv("FFCC_UPDATE_URL");
    return t ? t : "";
}

bool starts(const std::string& s, const std::string& with) { return s.compare(0, with.size(), with) == 0; }

// GitHub's own addresses for this repo's releases: the asset's, and the store it redirects to
bool allowed(const std::string& url) {
    if (const std::string t = test_url(); !t.empty()) {
        const size_t host = t.find("://");
        return host != std::string::npos && starts(url, t.substr(0, t.find('/', host + 3)) + "/");
    }
    if (starts(url, "https://github.com/" FFCC_PUBLIC_REPO "/releases/download/")) return true;
    if (!starts(url, "https://")) return false;
    const std::string host = url.substr(8, url.find_first_of("/?#", 8) - 8);
    if (host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") != std::string::npos) return false;
    constexpr char kStore[] = ".githubusercontent.com";
    return host.size() > sizeof kStore && host.compare(host.size() - (sizeof kStore - 1), std::string::npos, kStore) == 0;
}

fs::path package_dir() {   // the front door's folder: this program is in its bin
#ifdef _WIN32
    char p[MAX_PATH * 4] = "";
    GetModuleFileNameA(nullptr, p, sizeof p);
    return fs::path(p).parent_path().parent_path();
#else
    std::error_code e;
    return fs::read_symlink("/proc/self/exe", e).parent_path().parent_path();
#endif
}

std::string sha256(const std::string& s) { return relaycrypto::hex(relaycrypto::sha256(s)); }

bool read_file(const fs::path& p, std::string* out) {
    out->clear();
    // io: read in pieces of 1 MiB, which go past stdio's buffer (tools/port/lowio_scan.py)
    FILE* f = fopen(p.string().c_str(), "rb");
    if (!f) return false;
    std::vector<char> buf(1 << 20);
    for (size_t n; (n = fread(buf.data(), 1, buf.size(), f)) > 0;) out->append(buf.data(), n);
    const bool ok = !ferror(f);
    fclose(f);
    return ok;
}

// on the disk before it returns: the swap's moves may reach it before the bytes would
bool write_file(const fs::path& p, const char* data, size_t n, bool program) {
    FILE* f = fopen(p.string().c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n && fflush(f) == 0;
#ifdef _WIN32
    ok = ok && _commit(_fileno(f)) == 0;
    (void)program;
#else
    ok = ok && fchmod(fileno(f), program ? 0755 : 0644) == 0 && fsync(fileno(f)) == 0;
#endif
    return (fclose(f) == 0) && ok;
}

// A path inside the package that both systems take as it is, and that isn't the player's
bool good_path(const std::string& p) {
    if (p.empty() || p.size() > 200) return false;
    for (const unsigned char c : p)
        if (c < 0x20 || c > 0x7E || strchr("\\:*?\"<>|", c)) return false;
    size_t at = 0;
    for (;;) {
        const size_t end = std::min(p.find('/', at), p.size());
        std::string part = p.substr(at, end - at);
        if (part.empty() || part.back() == '.' || part.back() == ' ') return false;   // also "." and ".."
        for (char& c : part) c = c >= 'A' && c <= 'Z' ? char(c + 32) : c;
        if (at == 0 && (part == "user" || starts(part, "ffcc-update"))) return false;
        const std::string stem = part.substr(0, part.find('.'));
        static const std::set<std::string> kDevices = {"con", "prn", "aux", "nul"};
        if (kDevices.count(stem) || (stem.size() == 4 && (starts(stem, "com") || starts(stem, "lpt")) && isdigit((unsigned char)stem[3]))) return false;
        if (end == p.size()) return true;
        at = end + 1;
    }
}

struct File {
    long long size = 0;
    std::string sha;
};
using Files = std::map<std::string, File>;

// manifest.json's files; false when it isn't one
bool manifest_files(const std::string& text, Files* out, std::string* release) {
    json::Json j;
    if (!json::parse(text, &j, 50000)) return false;
    const json::Json* files = j.get("files", json::Json::OBJ);
    if (!files || files->o.empty()) return false;
    *release = j.str("release");
    for (const auto& [name, f] : files->o) {
        const File one{f.num("size", -1), f.str("sha256")};
        if (!good_path(name) || one.size < 0 || one.sha.size() != 64) return false;
        (*out)[name] = one;
    }
    return true;
}

uint32_t le(const std::string& s, size_t at, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; ++i) v |= uint32_t((unsigned char)s[at + size_t(i)]) << 8 * i;
    return v;
}

}  // namespace

struct Job {
    std::string mine;
    fs::path package, dir;
    mutable std::mutex m;
    Status st;
    std::atomic<bool> stop{false}, over{false};
#ifdef _WIN32
    HANDLE lock = INVALID_HANDLE_VALUE;
#else
    int lock = -1;
#endif

    ~Job() { unlock(); }

    bool take_lock() {
        const std::string p = (dir / "lock").string();
#ifdef _WIN32
        lock = CreateFileA(p.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        return lock != INVALID_HANDLE_VALUE;
#else
        lock = open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) == 0) return true;
        unlock();
        return false;
#endif
    }
    void unlock() {
#ifdef _WIN32
        if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);
        lock = INVALID_HANDLE_VALUE;
#else
        if (lock >= 0) close(lock);
        lock = -1;
#endif
    }

    void percent(int p) {
        if (stop) throw Cancelled{};
        std::lock_guard g(m);
        st.percent = std::max(st.percent, std::min(p, 100));
    }

    // the staging folder, empty and locked
    void folder() {
        std::error_code e;
        if (fs::symlink_status(dir, e).type() == fs::file_type::not_found) fs::create_directory(dir, e);
        if (fs::symlink_status(dir, e).type() != fs::file_type::directory) throw Fail{kLocked, "no folder " + dir.string(), true};
        if (!take_lock()) {
            if (fs::exists(dir / "lock", e)) throw Fail{kOther, "locked"};
            throw Fail{kLocked, "no lock file in " + dir.string(), true};
        }
        if (fs::exists(dir / "state", e)) throw Fail{kOther, "an update is being installed", true};
        fs::remove_all(dir / "new", e);
        fs::remove(dir / "files.txt", e);
        const fs::path probe = package / "bin" / ".ffcc-pc-write-test";
        const bool ok = write_file(probe, "", 0, false);
        fs::remove(probe, e);
        if (!ok) throw Fail{kLocked, "bin can't be written to", true};
    }

    void room(long long need) {
        std::error_code e;
        const fs::space_info s = fs::space(dir, e);
        if (!e && s.available < (unsigned long long)need) throw Fail{kNoRoom, std::to_string(s.available) + " bytes free, " + std::to_string(need) + " needed", true};
    }

    std::string download() {
        const std::string agent = "ffcc-pc/" + mine, api = test_url();
        const HttpResult r = http_request(api.empty() ? "https://api.github.com/repos/" FFCC_PUBLIC_REPO "/releases/latest" : api, "", "", agent);
        if (r.status != 200) throw Fail{r.status > 0 ? kBroken : kOffline, "the release: status " + std::to_string(r.status) + " " + r.error, r.status > 0};
        json::Json j;
        if (!json::parse(r.body, &j)) throw Fail{kBroken, "the release's answer isn't readable", true};
        std::string v = j.str("tag_name");
        if (!v.empty() && v[0] == 'v') v.erase(0, 1);
        if (!release_number(v)) throw Fail{kBroken, "the release has no number", true};
        {
            std::lock_guard g(m);
            st.version = v;
        }
        if (!release_newer(v, mine)) throw Fail{"This is the newest version.", v};
        const json::Json* asset = nullptr;
        if (const json::Json* all = j.get("assets", json::Json::ARR))
            for (const json::Json& a : all->a)
                if (a.str("name") == kAsset) asset = &a;
        const std::string digest = asset ? asset->str("digest") : "", url = asset ? asset->str("browser_download_url") : "";
        const long long size = asset ? asset->num("size", 0) : 0;
        if (!starts(digest, "sha256:") || digest.size() != 7 + 64 || size <= 0 || size > kMostDownload)
            throw Fail{kNoSum, "size " + std::to_string(size) + ", digest '" + digest + "'", true};
        room(size * 8);   // (unpacked: about six times as much)
        std::string body;
        body.reserve((size_t)size);
        const HttpResult d = http_download(url, agent, allowed, [&](const char* p, size_t n) {
            if ((long long)(body.size() + n) > size) return false;
            body.append(p, n);
            percent_now(int((long long)body.size() * kDownloadShare / size));
            return !stop;
        }, [&] { return stop.load(); });
        if (stop) throw Cancelled{};
        if ((long long)body.size() != size || d.status != 200)
            throw Fail{kBroken, "status " + std::to_string(d.status) + ", " + std::to_string(body.size()) + " of " + std::to_string(size) + " bytes " + d.error, true};
        if (const std::string got = sha256(body); got != digest.substr(7)) throw Fail{kBroken, "SHA-256 " + got + ", not " + digest.substr(7), true};
        return body;
    }
    void percent_now(int p) {   // (inside curl's callback: nothing may be thrown through it)
        std::lock_guard g(m);
        st.percent = std::max(st.percent, p);
    }

    // the archive's files, in memory until they are checked and completed
    struct Entry {
        std::string body;
        bool program;
    };
    std::map<std::string, Entry> got;
    std::set<std::string> seen;   // in lower case: Windows has one file for "A" and "a"
    long long unpacked = 0;
    void put(const std::string& full, std::string&& body, bool program) {
        if (!starts(full, kTop)) throw Fail{kCant, "outside the package's folder: " + full};
        const std::string rel = full.substr(strlen(kTop));
        std::string key = rel;
        for (char& c : key) c = c >= 'A' && c <= 'Z' ? char(c + 32) : c;
        if (!good_path(rel) || !seen.insert(key).second) throw Fail{kCant, "a path it can't hold: " + rel};
        unpacked += (long long)body.size();
        if (unpacked > kMostUnpacked) throw Fail{kCant, "too large"};
        got[rel] = {std::move(body), program};
    }

    // a zip as tools/port/package.py writes it: stored or deflated files, no zip64
    void unzip(const std::string& z) {
        size_t end = std::string::npos;
        for (size_t back = 22; back <= z.size() && back < 22 + 65536; ++back)
            if (z.compare(z.size() - back, 4, "PK\5\6", 4) == 0) {
                end = z.size() - back;
                break;
            }
        if (end == std::string::npos) throw Fail{kCant, "no zip"};
        const uint32_t count = le(z, end + 10, 2);
        size_t at = le(z, end + 16, 4);
        for (uint32_t i = 0; i < count; ++i) {
            if (at + 46 > end || z.compare(at, 4, "PK\1\2", 4)) throw Fail{kCant, "the zip's list"};
            const uint32_t flags = le(z, at + 8, 2), how = le(z, at + 10, 2), packed = le(z, at + 20, 4), size = le(z, at + 24, 4), mode = le(z, at + 38, 4) >> 16;
            const size_t name_n = le(z, at + 28, 2), next = at + 46 + name_n + le(z, at + 30, 2) + le(z, at + 32, 2), local = le(z, at + 42, 4);
            if (next > end || local + 30 > z.size()) throw Fail{kCant, "the zip's list"};
            const std::string name = z.substr(at + 46, name_n);
            at = next;
            if (!name.empty() && name.back() == '/') continue;   // a folder: made with its files
            if ((mode & 0170000) != 0 && (mode & 0170000) != 0100000) throw Fail{kCant, "a link: " + name};
            const size_t data = local + 30 + le(z, local + 26, 2) + le(z, local + 28, 2);
            if ((flags & 1) || (how != 0 && how != 8) || size > (uint32_t)kMostUnpacked || data + packed > z.size() || (how == 0 && packed != size))
                throw Fail{kCant, "an entry it can't read: " + name};
            std::string out(z, data, how == 0 ? size : 0);
            if (how == 8) {
                out.resize((size_t)size + 1);
                if (stbi_zlib_decode_noheader_buffer(&out[0], (int)size + 1, z.data() + data, (int)packed) != (int)size) throw Fail{kCant, "inflating " + name};
                out.resize(size);
            }
            put(name, std::move(out), false);
            percent(kDownloadShare + int(2 * (i + 1) / count));
        }
    }

    // a tar.gz as tools/port/package_linux.py writes it: plain files and folders, names that fit the header
    void untar(const std::string& z) {
        if (z.size() < 28 || z.compare(0, 3, "\x1f\x8b\x08", 3)) throw Fail{kCant, "no gzip"};
        const int flags = (unsigned char)z[3];
        size_t at = 10;
        if (flags & 4) at += 2 + le(z, at, 2);
        for (const int bit : {8, 16})   // a name, a comment
            if (flags & bit) {
                const size_t nul = z.find('\0', at);
                at = nul == std::string::npos ? z.size() : nul + 1;
            }
        if (flags & 2) at += 2;
        const long long size = le(z, z.size() - 4, 4);
        if (at + 8 >= z.size() || size > kMostUnpacked) throw Fail{kCant, "the gzip's header"};
        std::string t((size_t)size + 1, '\0');
        if (stbi_zlib_decode_noheader_buffer(&t[0], (int)size + 1, z.data() + at, int(z.size() - 8 - at)) != (int)size) throw Fail{kCant, "inflating"};
        t.resize((size_t)size);
        for (size_t h = 0; h + 512 <= t.size() && t[h];) {
            const auto text = [&](size_t off, size_t n) { return std::string(&t[h + off], strnlen(&t[h + off], n)); };
            const std::string prefix = text(345, 155), name = (prefix.empty() ? "" : prefix + "/") + text(0, 100);
            const long long n = strtoll(text(124, 12).c_str(), nullptr, 8), mode = strtoll(text(100, 8).c_str(), nullptr, 8);
            const char kind = t[h + 156];
            if (n < 0 || n > (long long)(t.size() - h - 512)) throw Fail{kCant, "cut off at " + name};
            if (kind == '0' || kind == 0) put(name, t.substr(h + 512, (size_t)n), mode & 0111);
            else if (kind != '5') throw Fail{kCant, "neither a file nor a folder: " + name};
            h += 512 + (size_t(n) + 511) / 512 * 512;
            percent(kDownloadShare + int(2 * h / t.size()));
        }
    }

    // The files with blanked parts, completed from the player's disc as the front door does it at a first start (refill.txt), so
    // the new version opens at once. Not every one done: refill.done stays as it came, and the front door sees to the rest.
    void refill(const Files& fresh) {
        const std::string& table = got["refill.txt"].body;
        const char* disc = getenv("FFCC_DISC");
        const std::unique_ptr<FILE, int (*)(FILE*)> held(disc && *disc ? fopen(disc, "rb") : nullptr, fclose);   // (a cancel throws)
        FILE* const iso = held.get();
        if (iso) setvbuf(iso, nullptr, _IONBF, 0);   // 600,000 short runs all over the disc: only what each needs
        bool all = iso && starts(table, "ffcc-pc refill 1\n");
        Entry* e = nullptr;
        std::string rel, full, blank, body;
        const auto close = [&] {   // the file before this line: either as the archive has it blanked, or whole
            if (!e) return;
            const std::string was = sha256(e->body);
            if (was != full && was != blank) throw Fail{kCant, "SHA-256 of " + rel};
            if (was != full && all && sha256(body) == full) e->body.swap(body);
            else all = all && was == full;
            e = nullptr;
        };
        for (size_t at = 0; at < table.size();) {
            const size_t end = std::min(table.find('\n', at), table.size());
            if (table.compare(at, 5, "file ") == 0 && end - at < 500) {
                char a[65], b[65], name[256];
                close();
                if (sscanf(table.substr(at, end - at).c_str(), "file %*d %64s %64s %*d %255[^\r]", a, b, name) != 3) throw Fail{kCant, "refill.txt"};
                const auto f = fresh.find(name);
                if (f == fresh.end() || f->second.sha != a) throw Fail{kCant, std::string("refill.txt names ") + name};
                rel = name, full = a, blank = b, e = &got[rel], body = all ? e->body : "";
                hollow.insert(rel);
                percent(kDownloadShare + 2 + int(4 * hollow.size() / fresh.size()));
            } else if (e && all && table.compare(at, 4, "run ") == 0) {   // run OFF LEN DISC_OFF
                char* p = nullptr;
                const long long off = strtoll(&table[at + 4], &p, 10), n = strtoll(p, &p, 10), from = strtoll(p, &p, 10);
                if (off < 0 || n <= 0 || from < 0 || off > (long long)body.size() || n > (long long)body.size() - off) throw Fail{kCant, "refill.txt"};
#ifdef _WIN32
                all = _fseeki64(iso, from, SEEK_SET) == 0;
#else
                all = fseeko(iso, from, SEEK_SET) == 0;
#endif
                all = all && fread(&body[(size_t)off], 1, (size_t)n, iso) == (size_t)n;
            }
            at = end + 1;
        }
        close();
        if (all) got["refill.done"].body = sha256(table);
        else fprintf(stderr, "[launcher] update: not completed from the disc here\n");
    }
    std::set<std::string> hollow;

    // Every file is the new manifest's; then they are written, read back, and listed for the front door
    void check() {
        std::string text, release;
        Files fresh, old;
        if (!manifest_files(got["manifest.json"].body, &fresh, &release)) throw Fail{kCant, "the new manifest.json"};
        if (release != st.version) throw Fail{kCant, "the package is version " + release};
        if (!fresh.count(kFront) || !fresh.count(kGame)) throw Fail{kCant, "no programs in the package"};
        refill(fresh);
        for (const auto& [rel, f] : fresh)
            if (!got.count(rel) || (long long)got[rel].body.size() != f.size || (!hollow.count(rel) && sha256(got[rel].body) != f.sha)) throw Fail{kCant, "not as listed: " + rel};
        for (const char* n : kBeside) {
            if (got[n].body.empty()) throw Fail{kCant, std::string("no ") + n};
            fresh[n] = {};
        }
        if (got.size() != fresh.size()) throw Fail{kCant, std::to_string(got.size()) + " files, " + std::to_string(fresh.size()) + " listed"};
        size_t done = 0;
        for (const auto& [rel, g] : got) {
            const fs::path to = dir / "new" / rel;
            std::error_code e;
            fs::create_directories(to.parent_path(), e);
            if (!write_file(to, g.body.data(), g.body.size(), g.program)) {
                const fs::space_info s = fs::space(dir, e);
                if (!e && s.available < g.body.size() + (1 << 20)) throw Fail{kNoRoom, "writing " + rel, true};
                throw Fail{kLocked, "can't write " + to.string(), true};
            }
            percent(kDownloadShare + 6 + int(3 * ++done / got.size()));
        }
        for (const auto& [rel, g] : got)
            if (!read_file(dir / "new" / rel, &text) || text != g.body) throw Fail{kCant, "written, and not there: " + rel};   // (a virus scanner took it)
        if (!read_file(package / "manifest.json", &text) || !manifest_files(text, &old, &release)) throw Fail{kLocked, "this version's manifest.json", true};
        for (const char* n : kBeside) old[n] = {};
        std::string list = "ffcc-pc update 1\nfrom " + mine + "\nto " + st.version + "\n";
        std::set<std::string> all;
        for (const auto& [rel, f] : old) all.insert(rel);
        for (const auto& [rel, f] : fresh) all.insert(rel);
        for (const std::string& rel : all) {   // file IN-THE-OLD IN-THE-NEW SIZE SHA256 REL
            const bool now = fresh.count(rel);
            list += std::string("file ") + (old.count(rel) ? "1 " : "0 ") + (now ? "1 " : "0 ") + (now ? std::to_string(got[rel].body.size()) + " " + sha256(got[rel].body) : "0 -") + " " + rel + "\n";
        }
        if (!write_file(dir / "files.txt", list.data(), list.size(), false)) throw Fail{kLocked, "can't write files.txt", true};
    }

    void run() {
        Status::State end = Status::READY;
        Fail f{""};
        bool whole = false;   // the archive is GitHub's: what fails after that would again, so there is the page
        try {
            folder();
            const std::string body = download();
            whole = true;
#ifdef _WIN32
            unzip(body);
#else
            untar(body);
#endif
            check();
        } catch (const Fail& x) {
            end = Status::FAILED, f = x, f.page = f.page || whole;
        } catch (const Cancelled&) {
            end = Status::CANCELLED;
        } catch (const std::exception& x) {   // no memory
            end = Status::FAILED, f = {kCant, x.what(), true};
        }
        got.clear();
        if (end != Status::READY) clear();
        std::lock_guard g(m);
        st.state = end, st.why = f.why, st.detail = f.detail, st.page = f.page;
        if (end == Status::READY) st.percent = 100;
    }

    void clear() {   // nothing of ours stays
#ifdef _WIN32
        const bool held = lock != INVALID_HANDLE_VALUE;
#else
        const bool held = lock >= 0;
#endif
        std::error_code e;
        if (held && !fs::exists(dir / "state", e)) {
            fs::remove_all(dir / "new", e);
            fs::remove(dir / "files.txt", e);
            unlock();
            fs::remove(dir / "lock", e);
        } else {
            unlock();
        }
        if (fs::symlink_status(dir, e).type() == fs::file_type::directory) fs::remove(dir, e);   // when it is empty
    }
};

std::shared_ptr<Job> start(const std::string& mine, const std::shared_ptr<Job>& after) {
    auto j = std::make_shared<Job>();
    j->mine = mine, j->package = package_dir(), j->dir = j->package / "ffcc-update";
    std::string why;
    http_available(&why);   // (libcurl's start-up on this thread, before the job's)
    std::thread([j, after] {
        while (after && !after->over) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        j->run();
        j->over = true;
    }).detach();
    return j;
}

Status status(const std::shared_ptr<Job>& j) {
    std::lock_guard g(j->m);
    return j->st;
}

void cancel(const std::shared_ptr<Job>& j) { j->stop = true; }

bool finished(const std::shared_ptr<Job>& j, int wait_ms) {
    for (; !j->over && wait_ms > 0; wait_ms -= 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return j->over;
}

bool came_up() {
    const fs::path dir = package_dir() / "ffcc-update";
    std::string state;
    std::error_code e;
    if (!read_file(dir / "state", &state)) return fs::symlink_status(dir / "state", e).type() == fs::file_type::not_found;
    return !starts(state, "swapped") || write_file(dir / "up", "", 0, false);
}

bool release_number(const std::string& name) {
    bool number = !name.empty() && name.size() < 16 && name.find('.') != std::string::npos && name.front() != '.' && name.back() != '.';
    for (char c : name) number &= (c >= '0' && c <= '9') || c == '.';
    return number;
}

bool release_newer(const std::string& a, const std::string& b) {
    const char *p = a.c_str(), *q = b.c_str();
    while (*p || *q) {
        char *pe, *qe;
        const long x = strtol(p, &pe, 10), y = strtol(q, &qe, 10);
        if (x != y) return x > y;
        p = *pe == '.' ? pe + 1 : "", q = *qe == '.' ? qe + 1 : "";
    }
    return false;
}

}  // namespace ffcc::updater
