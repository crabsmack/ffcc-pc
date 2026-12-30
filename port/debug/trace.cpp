// See trace.h.
#include "trace.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "crc32.h"
#include "debug.h"
#include "textbuf.h"
#include "../plat.h"

namespace ffcc::debug {
namespace {
struct DumpRange {
    std::string name;
    const void* ptr;
    size_t size;
};
std::vector<DumpRange>& dumps() {
    static std::vector<DumpRange> d;
    return d;
}
}  // namespace

void register_dump(const char* name, const void* ptr, size_t size) {
    for (auto& d : dumps())
        if (d.name == name) {
            d.ptr = ptr;
            d.size = size;
            return;
        }
    dumps().push_back({name, ptr, size});
}

void unregister_dump(const char* name) {
    auto& v = dumps();
    for (size_t i = 0; i < v.size(); ++i)
        if (v[i].name == name) {
            v.erase(v.begin() + long(i));
            return;
        }
}
}  // namespace ffcc::debug

namespace ffcc::trace {
namespace {

std::string env(const char* name) {
    char buf[2048];
    const DWORD k = GetEnvironmentVariableA(name, buf, sizeof(buf));
    return (k > 0 && k < sizeof(buf)) ? std::string(buf, k) : std::string();
}

struct State {
    bool ready = false;
    HANDLE out = INVALID_HANDLE_VALUE;
    std::string path, ref_path, diff_path;
    std::vector<uint8_t> ref;  // the reference's rows (after its header)
    int ref_rows = 0;
    int ref_row_bytes = kRowBytes;    // kV1RowBytes for a schema-v1 reference
    int ref_columns = kColumnCount;   // the columns it carries (kV1ColumnCount for v1)
    bool compare = false;
    bool stop_at_diff = false;
    long long max_rows = 0;
    double tol = 1e-3;
    int rows = 0;
    int plant_row = -1;
    int plant_end = -1;   // the last planted row (FFCC_PLANT=field:ROW-END:NAME; plant_row alone otherwise)
    int plant_col = -1;
    std::vector<bool> only;   // FFCC_TRACE_FIELDS: the columns compared (empty: every one)
    FirstDiff diff{-1, nullptr, 0, 0};
};
State S;

int column(const char* name) {
    for (int i = 0; i < kColumnCount; ++i)
        if (std::strcmp(kColumns[i].name, name) == 0) return i;
    return -1;
}

double value(const Column& c, const uint8_t* row) {
    const uint32_t v = get_be(row + c.offset, c.size);
    switch (c.type) {
        case Type::U8: case Type::U16: case Type::U32: return double(v);
        case Type::S8: return double(int8_t(v));
        case Type::S16: return double(int16_t(v));
        case Type::S32: return double(int32_t(v));
        case Type::F32: return double(from_bits(v));
    }
    return 0;
}

// compare.py float_ok
bool float_ok(double a, double b, double tol) {
    if (std::isnan(a) || std::isnan(b)) return std::isnan(a) && std::isnan(b);
    if (a == b) return true;
    double m = 1.0;
    if (std::fabs(a) > m) m = std::fabs(a);
    if (std::fabs(b) > m) m = std::fabs(b);
    return std::fabs(a - b) <= tol * m;
}

void num(debug::TextBuf& t, const Column& c, double v) {
    if (c.type == Type::F32) {
        if (std::isnan(v)) t.raw("\"nan\"");
        else if (std::isinf(v)) t.raw(v > 0 ? "\"inf\"" : "\"-inf\"");
        else t.printf("%.9g", v);
    } else {
        t.printf("%.0f", v);
    }
}

std::string dir_of(const std::string& p) {
    const size_t k = p.find_last_of("/\\");
    return k == std::string::npos ? std::string() : p.substr(0, k + 1);
}

void write_first_diff(int row, const uint8_t* ref, const uint8_t* got, const std::vector<int>& bad) {
    const std::string dump_dir = S.diff_path + ".dump";
    std::vector<std::string> files;
    if (!debug::dumps().empty()) CreateDirectoryA(dump_dir.c_str(), nullptr);
    static char buf[1 << 17];
    debug::TextBuf j(buf, sizeof(buf));
    const Column& f = kColumns[bad[0]];
    j.printf("{\"row\": %d, \"field\": ", row);
    j.str(f.name);
    j.raw(", \"ref\": ");
    num(j, f, value(f, ref));
    j.raw(", \"got\": ");
    num(j, f, value(f, got));
    j.raw(", \"fields\": [");
    for (size_t i = 0; i < bad.size(); ++i) {
        if (i) j.raw(", ");
        j.str(kColumns[bad[i]].name);
    }
    j.raw("], \"values\": {");
    for (size_t i = 0; i < bad.size(); ++i) {
        const Column& c = kColumns[bad[i]];
        if (i) j.raw(", ");
        j.str(c.name);
        j.raw(": {\"ref\": ");
        num(j, c, value(c, ref));
        j.raw(", \"got\": ");
        num(j, c, value(c, got));
        j.printf(", \"ref_hex\": \"%0*x\", \"got_hex\": \"%0*x\"}", c.size * 2, get_be(ref + c.offset, c.size), c.size * 2,
                 get_be(got + c.offset, c.size));
    }
    const int gf = column("game_frame"), sc = column("scene"), sh = column("script_hash");
    j.printf("}, \"game_frame\": %.0f, \"scene\": %.0f, \"script_hash\": \"%08x\", \"compare\": \"lockstep\", \"float_tol\": %g",
             value(kColumns[gf], got), value(kColumns[sc], got), get_be(got + kColumns[sh].offset, 4), S.tol);
    j.raw(", \"trace\": ");
    j.str(S.path.c_str(), true);
    j.raw(", \"ref_trace\": ");
    j.str(S.ref_path.c_str());
    j.raw(", \"dumps\": [");
    bool first = true;
    for (const auto& d : debug::dumps()) {
        const std::string file = dump_dir + FFCC_SEP + d.name + ".bin";
        HANDLE h = CreateFileA(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD w = 0;
        const bool ok = h != INVALID_HANDLE_VALUE && WriteFile(h, d.ptr, DWORD(d.size), &w, nullptr) && w == d.size;
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        Crc32 c;
        c.bytes(d.ptr, d.size);
        if (!first) j.raw(", ");
        first = false;
        j.raw("{\"name\": ");
        j.str(d.name.c_str());
        j.printf(", \"addr\": \"0x%llx\", \"size\": %zu, \"crc32\": \"%08x\", \"ok\": %s, \"file\": ",
                 (unsigned long long)(uintptr_t)d.ptr, d.size, c.value, ok ? "true" : "false");
        j.str(file.c_str());
        j.raw("}");
    }
    j.raw("], \"chain\": ");
    static char chain[1 << 14];
    debug::stack_json(chain, sizeof(chain), 1, 12);
    j.raw(chain);
    j.raw("}\n");
    HANDLE h = CreateFileA(S.diff_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(h, j.p, DWORD(j.n), &w, nullptr);
        CloseHandle(h);
    }
    std::fprintf(stderr, "trace: first difference from %s at row %d: %s (ref %.9g, got %.9g); wrote %s\n",
                 S.ref_path.c_str(), row, f.name, value(f, ref), value(f, got), S.diff_path.c_str());
}

bool load_ref() {
    FILE* f = std::fopen(S.ref_path.c_str(), "rb");
    if (!f) {
        std::fprintf(stderr, "trace: cannot open FFCC_TRACE_REF %s\n", S.ref_path.c_str());
        return false;
    }
    std::setvbuf(f, nullptr, _IOFBF, 4u << 20);   // few large reads at low I/O priority (gba.cpp's si log)
    uint8_t h[kHeaderBytes];
    const bool head = std::fread(h, 1, kHeaderBytes, f) == kHeaderBytes;
    std::vector<uint8_t> body;
    uint8_t chunk[1 << 16];
    size_t k;
    while ((k = std::fread(chunk, 1, sizeof(chunk), f)) > 0) body.insert(body.end(), chunk, chunk + k);
    std::fclose(f);
    // a schema-v1 reference (recorded before v2) compares on the v1 columns: its rows are the
    // first kV1RowBytes of a v2 row (trace_schema.toml)
    const bool v1 = head && get_be(h + 8, 2) == 1 && get_be(h + 12, 2) == kV1RowBytes && get_be(h + 14, 2) == kV1GameBytes;
    const bool cur = head && get_be(h + 8, 2) == kSchema && get_be(h + 12, 2) == kRowBytes && get_be(h + 14, 2) == kGameBytes;
    if (!head || std::memcmp(h, kMagic, 8) != 0 || get_be(h + 10, 2) != kHeaderBytes || !(v1 || cur)) {
        std::fprintf(stderr, "trace: FFCC_TRACE_REF %s is not a schema-%d trace with %d-byte rows (nor schema 1, %d)\n",
                     S.ref_path.c_str(), kSchema, kRowBytes, kV1RowBytes);
        return false;
    }
    S.ref = std::move(body);
    S.ref_row_bytes = v1 ? kV1RowBytes : kRowBytes;
    S.ref_columns = v1 ? kV1ColumnCount : kColumnCount;
    S.ref_rows = int(S.ref.size() / S.ref_row_bytes);
    return true;
}

}  // namespace

void init() {
    if (S.ready) return;
    S.ready = true;
    S.path = env("FFCC_TRACE");
    S.ref_path = env("FFCC_TRACE_REF");
    S.diff_path = env("FFCC_FIRST_DIFF");
    if (S.diff_path.empty()) S.diff_path = (S.path.empty() ? std::string() : dir_of(S.path)) + "first_diff.json";
    S.stop_at_diff = env("FFCC_TRACE_STOP") == "1";
    if (const std::string r = env("FFCC_TRACE_ROWS"); !r.empty()) S.max_rows = std::atoll(r.c_str());
    if (const std::string t = env("FFCC_TRACE_TOL"); !t.empty()) S.tol = std::atof(t.c_str());
    // FFCC_TRACE_FIELDS=NAME,NAME..: a diagnostic: only these columns are compared, so the first-diff dump is taken
    // where one of them first parts (a reported field, e.g. gbaque_crc, behind earlier differences elsewhere)
    if (const std::string fs = env("FFCC_TRACE_FIELDS"); !fs.empty()) {
        S.only.assign(kColumnCount, false);
        size_t a = 0;
        while (a <= fs.size()) {
            const size_t b = fs.find(',', a);
            const std::string name = fs.substr(a, b == std::string::npos ? std::string::npos : b - a);
            const int k = column(name.c_str());
            if (k >= 0) S.only[size_t(k)] = true;
            else std::fprintf(stderr, "trace: FFCC_TRACE_FIELDS: no column '%s'\n", name.c_str());
            if (b == std::string::npos) break;
            a = b + 1;
        }
    }
    const std::string plant = env("FFCC_PLANT");
    if (plant.rfind("field:", 0) == 0) {
        const char* p = plant.c_str() + 6;
        char* end = nullptr;
        S.plant_row = int(std::strtol(p, &end, 10));
        S.plant_end = S.plant_row;
        if (end && *end == '-') S.plant_end = int(std::strtol(end + 1, &end, 10));   // ROW-END: every row of the span
        const char* name = (end && *end == ':') ? end + 1 : "rng";
        S.plant_col = column(name);
        if (S.plant_col < 0 || kColumns[S.plant_col].kind == Kind::Producer) {
            std::fprintf(stderr, "trace: FFCC_PLANT=%s: no game field '%s'; nothing planted\n", plant.c_str(), name);
            S.plant_row = -1;
        }
    }
    if (!S.path.empty()) {
        S.out = CreateFileA(S.path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (S.out == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "trace: cannot create FFCC_TRACE %s\n", S.path.c_str());
        } else {
            uint8_t h[kHeaderBytes] = {};
            std::memcpy(h, kMagic, 8);
            put_be(h + 8, kSchema, 2);
            put_be(h + 10, kHeaderBytes, 2);
            put_be(h + 12, kRowBytes, 2);
            put_be(h + 14, kGameBytes, 2);
            std::memcpy(h + 16, "GCCE01", 6);
            put_be(h + 24, kHookPc, 4);
            std::string producer = env("FFCC_TRACE_PRODUCER");
            if (producer.empty()) producer = "ffcc-pc port";
            std::memcpy(h + 28, producer.data(), producer.size() < 32 ? producer.size() : 32);
            DWORD w = 0;
            WriteFile(S.out, h, kHeaderBytes, &w, nullptr);
        }
    }
    if (!S.ref_path.empty()) S.compare = load_ref();
}

bool enabled() {
    init();
    return S.out != INVALID_HANDLE_VALUE || S.compare;
}

bool frame(const Row& row) {
    init();
    uint8_t bytes[kRowBytes];
    serialize(row, bytes);
    const int i = S.rows;
    if (S.plant_row >= 0 && i >= S.plant_row && i <= S.plant_end) {
        const Column& c = kColumns[S.plant_col];
        if (c.type == Type::F32) bytes[c.offset] ^= 0x40;  // exponent bit 30
        else bytes[c.offset + c.size - 1] ^= 0x01;
    }
    if (S.out != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(S.out, bytes, kRowBytes, &w, nullptr);
    }
    ++S.rows;
    bool go = !(S.max_rows > 0 && S.rows >= S.max_rows);
    if (S.compare && S.diff.row < 0 && i < S.ref_rows) {
        const uint8_t* ref = S.ref.data() + size_t(i) * size_t(S.ref_row_bytes);
        std::vector<int> bad;
        for (int pass = 0; pass < 2; ++pass)  // compare.py: exact and key fields first, then floats
            for (int k = 0; k < S.ref_columns; ++k) {
                const Column& c = kColumns[k];
                if (!S.only.empty() && !S.only[size_t(k)]) continue;
                if (pass == 0 && (c.kind == Kind::Exact || c.kind == Kind::Key)) {
                    if (std::memcmp(ref + c.offset, bytes + c.offset, c.size) != 0) bad.push_back(k);
                } else if (pass == 1 && c.kind == Kind::Float) {
                    if (!float_ok(value(c, ref), value(c, bytes), S.tol)) bad.push_back(k);
                }
            }
        if (!bad.empty()) {
            const Column& c = kColumns[bad[0]];
            S.diff = {i, c.name, value(c, ref), value(c, bytes)};
            write_first_diff(i, ref, bytes, bad);
            if (S.stop_at_diff) go = false;
        }
    }
    return go;
}

int rows_written() { return S.rows; }
FirstDiff first_diff() { return S.diff; }

void close() {
    if (S.out != INVALID_HANDLE_VALUE) {
        CloseHandle(S.out);
        S.out = INVALID_HANDLE_VALUE;
    }
}

}  // namespace ffcc::trace
