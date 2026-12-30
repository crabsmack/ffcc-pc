// A fixed-buffer text builder for port/debug's reports: no heap, no CRT stream locks, so it is
// usable from the crash path. JSON helpers escape strings (Windows paths have backslashes).
#pragma once

#include <cstdarg>
#include <cstddef>
#include <cstdio>

namespace ffcc::debug {

struct TextBuf {
    char* p;
    size_t cap;
    size_t n = 0;

    TextBuf(char* buf, size_t size) : p(buf), cap(size) { if (cap) p[0] = 0; }

    void raw(const char* s) {
        while (*s && n + 1 < cap) p[n++] = *s++;
        p[n] = 0;
    }
    void printf(const char* fmt, ...) {
        if (n + 1 >= cap) return;
        va_list ap;
        va_start(ap, fmt);
        const int k = std::vsnprintf(p + n, cap - n, fmt, ap);
        va_end(ap);
        if (k > 0) n = (n + size_t(k) < cap) ? n + size_t(k) : cap - 1;
    }
    // A JSON string literal (with quotes), or null for a null/empty pointer when null_if_empty.
    void str(const char* s, bool null_if_empty = false) {
        if (!s || (null_if_empty && !*s)) {
            raw("null");
            return;
        }
        raw("\"");
        for (; *s && n + 8 < cap; ++s) {
            const unsigned char c = (unsigned char)*s;
            if (c == '"' || c == '\\') {
                p[n++] = '\\';
                p[n++] = char(c);
            } else if (c < 0x20) {
                n += size_t(std::snprintf(p + n, cap - n, "\\u%04x", c));
            } else {
                p[n++] = char(c);
            }
        }
        p[n] = 0;
        raw("\"");
    }
};

}  // namespace ffcc::debug
