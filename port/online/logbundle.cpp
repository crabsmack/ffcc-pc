// port/online/logbundle.cpp: the log bundle (logbundle.h has the design).
#include "logbundle.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "../debug/crc32.h"

namespace ffcc::logbundle {
namespace {

// ASCII only, no <cctype>: the game's MSL defines tolower and friends, and the CRT's would be a duplicate at link
bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_alnum(char c) { return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
char lower(char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; }

bool word_char(char c) { return is_alnum(c) || c == '_'; }
bool name_char(char c) { return is_alnum(c) || (c & 0x80); }   // a UTF-8 letter too
bool is_hex(char c) { return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
bool is_sep(char c) { return c == '/' || c == '\\'; }
bool one_of(char c, const char* set) {
    for (; *set; ++set)
        if (*set == c) return true;
    return false;
}

bool same_at(const std::string& s, size_t i, const std::string& t) {   // t at s[i], whatever its case
    if (i + t.size() > s.size()) return false;
    for (size_t k = 0; k < t.size(); ++k)
        if (lower(s[i + k]) != lower(t[k])) return false;
    return true;
}

// every case-blind occurrence of the whole word `needle` in `s` replaced by `tok`
int replace_word(std::string& s, const std::string& needle, const std::string& tok) {
    if (needle.empty()) return 0;
    int n = 0;
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const size_t e = i + needle.size();
        if (same_at(s, i, needle) && (i == 0 || !word_char(s[i - 1])) && (e == s.size() || !word_char(s[e]))) {
            out += tok;
            i = e;
            ++n;
        } else {
            out += s[i++];
        }
    }
    if (n) s.swap(out);
    return n;
}

// ---- folders (the rule of the Genesis ports' "Report a problem") ----------------------------------------
// Any path loses its folders and its file keeps its name. In doubt too much goes: a path runs to the last slash
// before something no path has.
const char* const kFolder = "<folder>";
const char* const kKnown[] = {"<user>", "<package>", "<home>"};   // save_logs()' tokens (launcher_ui.cpp)

// nothing before s[i] that would make it the middle of a word ("\n" in a JSON string is no letter n)
bool fresh(const std::string& s, size_t i) {
    return i == 0 || !name_char(s[i - 1]) || (i >= 2 && s[i - 2] == '\\' && one_of(s[i - 1], "nrt"));
}

bool drive_at(const std::string& s, size_t i) {   // C:\ or C:/
    return i + 2 < s.size() && is_alnum(s[i]) && !is_digit(s[i]) && s[i + 1] == ':' && is_sep(s[i + 2]) && fresh(s, i);
}

// where the path that s[i] is in can't go on: a line's end, a quote, a character no file name has, another drive's
// path, the next option (" --name") or argument (",name=")
size_t path_end(const std::string& s, size_t i, bool windows) {
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (one_of(c, "\r\n\t\"<>|*")) break;
        if (drive_at(s, i)) break;
        if (c == ':' && (windows || i + 1 == s.size() || one_of(s[i + 1], " /\r\n"))) break;
        if (c == ' ' && s.compare(i, 3, " --") == 0 && i + 3 < s.size() && is_alnum(s[i + 3])) break;
        if (c == ',') {
            size_t k = i + 1;
            while (k < s.size() && word_char(s[k])) ++k;
            if (k > i + 1 && k < s.size() && s[k] == '=') break;
        }
    }
    return i;
}

// a known folder by its token, whole: in "C:\Games (x86)\..." C:\Games is not one (take_paths takes that path). Only
// a slash, a quote or a line's end settles it, or that no slash follows in what could be the same path
int take_folder(std::string& s, const std::string& folder, const std::string& tok) {
    int n = 0;
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const size_t e = i + folder.size();
        bool hit = same_at(s, i, folder) && fresh(s, i) && (e == s.size() || !name_char(s[e]));
        if (hit && e < s.size() && !one_of(s[e], "/\\\"'\r\n"))
            hit = s.substr(e, path_end(s, e, true) - e).find_first_of("/\\") == std::string::npos;
        if (hit) {
            out += tok;
            i = e;
            ++n;
        } else {
            out += s[i++];
        }
    }
    if (n) s.swap(out);
    return n;
}

// a path at s[i]: how long what comes before its first folder is (a known folder's token, C:, the backslashes of
// \\server and \\?\C:), else npos; `known`: the token
size_t path_starts(const std::string& s, size_t i, std::string& known) {
    const size_t no = std::string::npos;
    const char c = s[i], next = i + 1 < s.size() ? s[i + 1] : '\n';
    known.clear();
    if (c == '<') {
        for (const char* t : kKnown) {
            const std::string tok = t;
            if (s.compare(i, tok.size(), tok) == 0 && i + tok.size() < s.size() && is_sep(s[i + tok.size()])) {
                known = tok;
                return tok.size();
            }
        }
        return no;
    }
    if (drive_at(s, i)) return 2;
    if (c == '\\') {   // \\server\share, \\?\C:\...: two backslashes, four in a JSON string
        size_t n = 0;
        while (i + n < s.size() && s[i + n] == '\\') ++n;
        if ((n != 2 && n != 4) || i + n >= s.size() || (i && s[i - 1] == '\\') || !fresh(s, i)) return no;
        const char f = s[i + n];
        if (f == '?' || f == '.') {
            n += 1 + n / 2;
            return drive_at(s, i + n) ? n + 2 : n;
        }
        return name_char(f) ? n : no;
    }
    if (c == '~') return next == '/' && fresh(s, i) ? 1 : no;
    if (c != '/' || is_sep(next) || one_of(next, " \r\n")) return no;
    if (i >= 7 && s.compare(i - 7, 7, "file://") == 0) return drive_at(s, i + 1) ? no : 0;   // file:///C:/: from the drive
    return fresh(s, i) && (i == 0 || !one_of(s[i - 1], "/\\.<>-_%)]")) ? 0 : no;
}

int take_paths(std::string& s) {
    int n = 0;
    std::string out, known;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const size_t lead = path_starts(s, i, known);
        if (lead == std::string::npos) {
            out += s[i++];
            continue;
        }
        const size_t from = std::min(i + lead, s.size());
        const bool back = s[i] == '\\' || (known.empty() ? lead == 2 : s[from] == '\\');
        size_t end = path_end(s, from, back);
        // a JSON string's \" : the backslash is the quote's, not the path's (a plain "C:\dir\" keeps its own)
        if (end < s.size() && s[end] == '"') {
            size_t run = 0;
            while (end - run > from && s[end - run - 1] == '\\') ++run;
            const bool json = s.compare(i, 4, "\\\\\\\\") == 0 || (from + 1 < s.size() && s[from] == '\\' && s[from + 1] == '\\');
            if (run % 2 && (json || s[from] == '/')) --end;
        }
        size_t cut = end;   // after the last slash ("a / b" is none)
        while (cut > from && (!is_sep(s[cut - 1]) || (cut > i + 1 && cut < end && s[cut - 2] == ' ' && s[cut] == ' '))) --cut;
        if (known.empty() && (cut == i || (s[i] == '/' && cut == i + 1))) {   // no folder after all: "/word"
            const size_t e = end > i ? end : i + 1;
            out.append(s, i, e - i);
            i = e;
            continue;
        }
        size_t dir = cut;
        while (dir > i && is_sep(s[dir - 1])) --dir;
        // a bare home folder: its last part is somebody's name
        const bool home = known.empty() && dir >= i + 5 && (same_at(s, dir - 5, "users") || same_at(s, dir - 5, "/home"));
        out += known.empty() ? kFolder : known;
        if (!home) out += "/", out.append(s, cut, end - cut);
        if (known.empty() || cut > from + 2) ++n;
        i = end;
    }
    if (n || out != s) s.swap(out);
    return n;
}

// a dotted IPv4 address at s[i] (not inside a longer run of digits and dots): its length, else 0
size_t ipv4_at(const std::string& s, size_t i, std::string& ip) {
    if (i > 0 && (is_digit(s[i - 1]) || s[i - 1] == '.')) return 0;
    size_t j = i;
    int parts = 0;
    while (parts < 4) {
        size_t d = 0;
        int v = 0;
        while (j < s.size() && is_digit(s[j]) && d < 3) v = v * 10 + (s[j++] - '0'), ++d;
        if (!d || v > 255) return 0;
        if (++parts < 4) {
            if (j >= s.size() || s[j] != '.') return 0;
            ++j;
        }
    }
    if (j < s.size() && (is_digit(s[j]) || (s[j] == '.' && j + 1 < s.size() &&
                                                               is_digit(s[j + 1]))))
        return 0;   // a longer dotted run (a version such as 10.0.26300.1234.5): not an address
    ip = s.substr(i, j - i);
    return j - i;
}

bool kept_ip(const std::string& ip) {
    return ip.rfind("127.", 0) == 0 || ip == "0.0.0.0" || ip == "255.255.255.255" || ip == "::1";
}

// an address with colons can begin at s[i]: not inside a word or a longer run of colons ("peer:fe80::1" is one: a
// word that is no hex before its colon)
bool colon_start(const std::string& s, size_t i) {
    if (i == 0) return true;
    if (word_char(s[i - 1])) return false;
    if (s[i - 1] != ':') return true;
    bool word = false;
    for (size_t k = i - 1; k > 0 && word_char(s[k - 1]); --k) word |= !is_hex(s[k - 1]);
    return word;
}

// an IPv6 address at s[i] (its %zone with it): its length, else 0; `ip`: lower case, a mapped IPv4 address as that
size_t ipv6_at(const std::string& s, size_t i, std::string& ip) {
    if (!colon_start(s, i)) return 0;
    auto two = [&](size_t k) { return k + 1 < s.size() && s[k] == ':' && s[k + 1] == ':'; };
    size_t j = i;
    int groups = 0;
    bool twice = false, digit = false;
    std::string v4;
    if (two(j)) twice = true, j += 2;
    while (true) {
        size_t h = 0;
        while (j + h < s.size() && is_hex(s[j + h])) digit |= is_digit(s[j + h++]);
        if (!h) break;
        if (j + h < s.size() && s[j + h] == '.' && (twice || groups == 6))   // ::ffff:1.2.3.4
            if (const size_t n = ipv4_at(s, j, v4)) {
                groups += 2, j += n;
                break;
            }
        if (h > 4) return 0;
        ++groups, j += h;
        if (two(j)) {
            if (twice) return 0;
            twice = true, j += 2;
        } else if (j + 1 < s.size() && s[j] == ':' && is_hex(s[j + 1])) {
            ++j;
        } else {
            break;
        }
    }
    if (twice ? groups > 7 : groups != 8) return 0;
    if (j < s.size() && (word_char(s[j]) || (s[j] == ':' && two(j)))) return 0;
    // a C++ name in a call chain ("ffcc::", "ffcc::add"), not an address
    if (groups <= 2 && (!digit || (j < s.size() && one_of(s[j], "(`<~")))) return 0;
    ip.clear();
    for (size_t k = i; k < j; ++k) ip += lower(s[k]);
    if (!v4.empty() && ip.rfind("::ffff:", 0) == 0) ip = v4;
    if (j + 1 < s.size() && s[j] == '%' && is_alnum(s[j + 1]))
        for (++j; j < s.size() && word_char(s[j]);) ++j;
    return j - i;
}

// a hardware address at s[i]: six pairs of hex digits between colons or dashes
size_t mac_at(const std::string& s, size_t i, std::string& mac) {
    if (i + 17 > s.size() || (s[i + 2] != ':' && s[i + 2] != '-')) return 0;
    const char sep = s[i + 2];
    if (sep == ':' ? !colon_start(s, i) : i > 0 && (word_char(s[i - 1]) || s[i - 1] == '-')) return 0;
    mac.clear();
    for (size_t k = 0; k < 17; ++k) {
        if (k % 3 == 2 ? s[i + k] != sep : !is_hex(s[i + k])) return 0;
        mac += k % 3 == 2 ? ':' : lower(s[i + k]);
    }
    if (i + 17 < s.size() && (word_char(s[i + 17]) || (s[i + 17] == sep && i + 18 < s.size() && is_hex(s[i + 18])))) return 0;
    return 17;
}

// the text with f(line, its end left out) in place of each line; f false: the line goes
template <class F>
std::string each_line(const std::string& s, F f) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        size_t e = s.find('\n', i);
        const size_t next = e == std::string::npos ? s.size() : e + 1;
        if (e == std::string::npos) e = s.size();
        if (e > i && s[e - 1] == '\r') --e;
        std::string line = s.substr(i, e - i);
        if (f(line)) out += line, out.append(s, e, next - e);
        i = next;
    }
    return out;
}

// settings.ini: a value that is a path keeps its last part alone (a relative one too), and an account's lines go
// (this port keeps it in achievements.ini, which never goes in)
std::string redact_settings(const std::string& text, Redactions& r) {
    bool account = false;
    return redact(each_line(text, [&](std::string& line) {
        if (!line.empty() && line[0] == '[') account = same_at(line, 0, "[achievements]") || same_at(line, 0, "[retroachievements]");
        if (account) {
            ++r.count;
            return false;
        }
        const size_t eq = line.find('='), cut = line.find_last_of("/\\");
        if (line.empty() || one_of(line[0], ";#") || eq == std::string::npos || cut == std::string::npos || cut < eq) return true;
        line = line.substr(0, eq + 1) + kFolder + "/" + line.substr(cut + 1);
        ++r.count;
        return true;
    }), r);
}

// the RetroAchievements names a log holds, as words to take out everywhere: rcheevos logs the name and the display
// name as it signs in and out (rc_client.c), and a log can be older than a sign-out
void account_names(const std::string& text, Redactions& r) {
    const std::string tag = "rcheevos: ", in = "Attempting to log in ", with = " (with ", done = " logged in successfully",
                      out = "Logging ", end = " out";
    for (size_t i = 0; (i = text.find(tag, i)) != std::string::npos;) {
        i += tag.size();
        std::string l = text.substr(i, text.find_first_of("\r\n", i) - i), name;
        auto ends = [&](const std::string& t) { return l.size() > t.size() && l.compare(l.size() - t.size(), t.size(), t) == 0; };
        if (l.compare(0, in.size(), in) == 0) name = l.substr(in.size(), l.find(with) == std::string::npos ? l.npos : l.find(with) - in.size());
        else if (ends(done)) name = l.substr(0, l.size() - done.size());
        else if (l.compare(0, out.size(), out) == 0 && ends(end) && l.size() > out.size() + end.size())
            name = l.substr(out.size(), l.size() - out.size() - end.size());
        if (!name.empty() && std::none_of(r.words.begin(), r.words.end(), [&](const auto& w) { return w.first == name; }))
            r.words.emplace_back(name, "<account>");
    }
}

void put16(std::string& b, uint32_t v) { b += char(v & 0xFF), b += char((v >> 8) & 0xFF); }
void put32(std::string& b, uint32_t v) { put16(b, v & 0xFFFF), put16(b, v >> 16); }

std::string read_file(const std::string& path, bool* ok) {
    std::string s;
    *ok = false;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return s;
    // the whole file in one read (logs of a few MB; tools/port/lowio_scan.py's rule: no small reads in a loop)
    long size = -1;
    if (std::fseek(f, 0, SEEK_END) == 0) size = std::ftell(f);
    if (size > 0 && std::fseek(f, 0, SEEK_SET) == 0) {
        s.resize(size_t(size));
        s.resize(std::fread(&s[0], 1, s.size(), f));
    }
    std::fclose(f);
    *ok = size >= 0;
    return s;
}

// the newest `keep` names in `dir` matching `pattern` (the names carry their time: the last ones by name)
std::vector<std::string> newest(const std::string& dir, const char* pattern, int keep) {
    std::vector<std::string> names;
    int n = 0;
    char** g = SDL_GlobDirectory(dir.c_str(), pattern, 0, &n);
    if (g) {
        for (int i = 0; i < n; ++i) names.emplace_back(g[i]);
        SDL_free(g);
    }
    std::sort(names.begin(), names.end());
    if ((int)names.size() > keep) names.erase(names.begin(), names.end() - keep);
    return names;
}

}  // namespace

std::string redact(const std::string& text, Redactions& r) {
    if (r.off) return text;
    std::string s = text;
    // the known folders first (longest first: the user dir inside the package before the package), each spelling
    std::vector<std::pair<std::string, std::string>> paths;
    for (auto [p, tok] : r.paths) {
        while (!p.empty() && is_sep(p.back())) p.pop_back();
        if (p.size() < 4 || p.find_first_of("/\\") == std::string::npos) continue;   // ".", "C:": they would eat the text
        std::string fwd = p, back = p, json;
        std::replace(fwd.begin(), fwd.end(), '\\', '/');
        std::replace(back.begin(), back.end(), '/', '\\');
        for (char c : back) json += c == '\\' ? std::string("\\\\") : std::string(1, c);   // as a JSON string has it
        for (const std::string& f : {p, fwd, back, json}) paths.emplace_back(f, tok);
    }
    std::stable_sort(paths.begin(), paths.end(),
                     [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    for (const auto& [p, tok] : paths) r.count += take_folder(s, p, tok);
    r.count += take_paths(s);
    // join and reply codes (port/online/joincode.h: they hold the host's or a guest's addresses)
    for (const char* label : {"FFC-", "FFR-"}) {
        size_t i = 0;
        while ((i = s.find(label, i)) != std::string::npos) {
            size_t j = i + 4;
            while (j < s.size() && (is_alnum(s[j]) || s[j] == '-')) ++j;
            if (j - i < 8) {   // too short to be a code
                i = j;
                continue;
            }
            const std::string tok = std::string(label) + "<code>";
            s.replace(i, j - i, tok);
            i += tok.size();
            ++r.count;
        }
    }
    // network and hardware addresses
    {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size();) {
            std::string ip;
            const char* kind = "ip";
            size_t n = is_digit(s[i]) ? ipv4_at(s, i, ip) : 0;
            if (!n && is_hex(s[i]) && (n = mac_at(s, i, ip)) != 0) kind = "hw";
            if (!n && (is_hex(s[i]) || s[i] == ':')) n = ipv6_at(s, i, ip);
            if (n && !kept_ip(ip)) {
                auto it = r.ips.find(ip);
                if (it == r.ips.end()) it = r.ips.emplace(ip, kind + std::to_string(r.ips.size() + 1)).first;
                out += it->second;
                ++r.count;
                i += n;
            } else if (n) {
                out.append(s, i, n);
                i += n;
            } else {
                out += s[i++];
            }
        }
        s.swap(out);
    }
    for (const auto& [w, tok] : r.words)
        if (w.size() >= 2) r.count += replace_word(s, w, tok);   // a letter would take out half the text
    return s;
}

bool write_zip(const std::string& path, const std::vector<std::pair<std::string, std::string>>& entries) {
    std::time_t now = std::time(nullptr);
    std::tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &now);
#else
    localtime_r(&now, &lt);
#endif
    const uint32_t dtime = uint32_t(lt.tm_hour << 11 | lt.tm_min << 5 | lt.tm_sec / 2);
    const uint32_t ddate = uint32_t((lt.tm_year - 80) << 9 | (lt.tm_mon + 1) << 5 | lt.tm_mday);
    std::string body, central;
    for (const auto& [name, data] : entries) {
        if (data.size() >= 0xFFFFFFFFull || body.size() >= 0xFFFFFFFFull) return false;   // no zip64 here
        ffcc::trace::Crc32 c;
        c.bytes(data.data(), data.size());
        const uint32_t off = uint32_t(body.size());
        std::string h;
        put32(h, 0x04034b50), put16(h, 20), put16(h, 0x0800), put16(h, 0), put16(h, dtime), put16(h, ddate);
        put32(h, c.value), put32(h, uint32_t(data.size())), put32(h, uint32_t(data.size()));
        put16(h, uint32_t(name.size())), put16(h, 0);
        body += h, body += name, body += data;
        std::string d;
        put32(d, 0x02014b50), put16(d, 20), put16(d, 20), put16(d, 0x0800), put16(d, 0), put16(d, dtime), put16(d, ddate);
        put32(d, c.value), put32(d, uint32_t(data.size())), put32(d, uint32_t(data.size()));
        put16(d, uint32_t(name.size())), put16(d, 0), put16(d, 0), put16(d, 0), put16(d, 0), put32(d, 0), put32(d, off);
        central += d, central += name;
    }
    std::string end;
    put32(end, 0x06054b50), put16(end, 0), put16(end, 0), put16(end, uint32_t(entries.size()));
    put16(end, uint32_t(entries.size())), put32(end, uint32_t(central.size())), put32(end, uint32_t(body.size()));
    put16(end, 0);
    const std::string tmp = path + ".part";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(body.data(), 1, body.size(), f) == body.size() &&
              std::fwrite(central.data(), 1, central.size(), f) == central.size() &&
              std::fwrite(end.data(), 1, end.size(), f) == end.size();
    ok = std::fclose(f) == 0 && ok;
    if (!ok) {
        std::remove(tmp.c_str());
        return false;
    }
    std::remove(path.c_str());
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}

Result make(const std::string& user_dir, const std::vector<std::string>& out_dirs, const std::string& stamp,
            const std::string& version, Redactions& r, int keep) {
    Result res;
    const std::string logs = user_dir + "/logs";
    std::vector<std::pair<std::string, std::string>> want;   // (name in the zip, path)
    for (const char* n : {"launcher.log", "launcher-ui.log"}) want.emplace_back(std::string("logs/") + n, logs + "/" + n);
    for (const char* pat : {"ffcc-*.log", "crash-*.json"})
        for (const std::string& n : newest(logs, pat, keep)) want.emplace_back("logs/" + n, logs + "/" + n);
    for (const std::string& n : newest(logs, "play-*.rec", 1)) want.emplace_back("logs/" + n, logs + "/" + n);
    want.emplace_back("settings.ini", user_dir + "/settings.ini");
    std::vector<std::pair<std::string, std::string>> entries;
    std::string list;
    const int before = r.count;
    for (const auto& [name, path] : want) {
        bool ok = false;
        std::string data = read_file(path, &ok);
        if (!ok) continue;
        account_names(data, r);   // of every file, before any is redacted
        res.files.push_back(name);
        list += "  " + name + " (" + std::to_string(data.size()) + " bytes)\n";
        entries.emplace_back(name, std::move(data));
    }
    if (!r.off)
        for (auto& [name, data] : entries) {
            if (name == "settings.ini") {
                data = redact_settings(data, r);
                continue;
            }
            // a recording past its header is numbers only: megabytes of them, and a name could match one
            size_t head = data.size();
            if (name.rfind("logs/play-", 0) == 0) head = std::min(head, data.find("\nbegin\n"));
            data = redact(data.substr(0, head), r) + data.substr(head);
        }
    res.redacted = r.count - before;
    if (entries.empty()) {
        res.error = "no logs in " + logs + " yet (play a session first)";
        return res;
    }
    std::string man = "ffcc-pc logs for the developer\n";
    man += "build: " + version + "\nmade: " + stamp + " (this PC's local time)\n";
#ifdef _WIN32
    man += "system: Windows\n";
#else
    man += "system: Linux\n";
#endif
    man += "files:\n" + list;
    man += "taken out before saving (" + std::to_string(res.redacted) + " places): every folder's path (<user>, "
           "<package>, <home>, <folder>; a file keeps its name), this PC's user and computer names, network and hardware "
           "addresses (ip1, hw2, ...), join codes, the RetroAchievements sign-in.\n"
           "Nothing else is in this file: no saves, no memory card, no settings but the options chosen. A play-*.rec "
           "(playtest builds only) holds the buttons pressed in the last run.\n";
    entries.insert(entries.begin(), {"MANIFEST.txt", man});
    res.files.insert(res.files.begin(), "MANIFEST.txt");
    for (const std::string& dir : out_dirs) {
        if (dir.empty()) continue;
        const std::string path = dir + "/ffcc-logs-" + stamp + ".zip";
        if (!write_zip(path, entries)) continue;
        res.path = path;
        bool ok = false;
        res.bytes = (long long)read_file(path, &ok).size();
        res.ok = true;
        return res;
    }
    res.error = "couldn't write the zip in " + (out_dirs.empty() ? std::string("(no folder)") : out_dirs.front());
    return res;
}

}  // namespace ffcc::logbundle
