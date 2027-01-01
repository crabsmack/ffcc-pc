// port/pacer.cpp: the real-time pacer; the contract is in pacer.h.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "pacer.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "compat/linux/android_app.h"
#include "debug/played_log.h"
#include "sdk/port_sdk.h"
#include "status.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace ffcc::pacer {
namespace {

// 59.94 Hz: a field is 1001/60000 s (the same ratio as port/sdk's 675,675 ticks at 40.5 MHz)
constexpr long long kFieldNum = 1001, kFieldDen = 60000;
constexpr long long kReanchorFields = 8;   // later than this: a stall, not a slow frame
#ifdef __linux__
constexpr long long kSpinUs = 250;         // Linux's timers wake ~0.05-0.1 ms late; 1500 spun 9 % of a slow PC's core
#else
constexpr long long kSpinUs = 1500;        // the last stretch is spun (timer wakeups are ~0.5-1 ms late)
#endif

bool s_on = false;
long long s_freq = 1;          // QPC ticks per second
long long s_qpc0 = 0;          // QPC at init (the log's time origin)
long long s_field_qpc = 0;     // one field in QPC ticks (rounded; the deadlines use the exact ratio)
long long s_anchor_qpc = 0;    // wall time of field s_anchor_field
long long s_anchor_field = -1;
HANDLE s_timer = nullptr;

long long s_fields = 0, s_late = 0, s_missed = 0, s_reanchors = 0;
long long s_wait_qpc = 0;      // total waited
long long s_frame_wait = 0;    // waited since the current logic frame began
long long s_frame_missed = 0;
long long s_frame_fields0 = 0;   // s_fields when the current logic frame began
long long s_frames = 0;
long long s_slip_us = 0;       // slip()'s total
long long s_shift = 0;         // align(): this clock's field count minus the game's
long long s_shift_moves = 0;   // the times it changed
long long s_slot_ahead_max = 0;   // the furthest due time wait_field_time was asked to wait for (QPC)
long long s_frame_start = -1;
long long s_frame_row = -1;
bool s_visible = false;
long long s_row = -1;
long long s_from_row = 0;   // FFCC_PACER_FROM=ROW: unpaced before that row (the paced segments)
// FFCC_PACER_RANGES=A-B,C-D (the timing sample, tools/timing_sample.py): paced only in rows [A, B),
// [C, D), ...; unpaced between them, the clock anchoring anew at each range's first field
constexpr int kMaxRanges = 32;
long long s_ranges[kMaxRanges][2];
int s_nranges = 0;
bool s_was_paced = false;
// FFCC_PACER_STALL=ROW:COUNT:MS[,...] (a planted control for the timing checks, never set in play):
// each logic frame of rows [ROW, ROW + COUNT) sleeps MS ms on the game thread, counted as its work
constexpr int kMaxStalls = 8;
long long s_stalls[kMaxStalls][3];
int s_nstalls = 0;
long long s_stall_frames = 0;
FILE* s_log = nullptr;
// the fast-forward: on while the key is held; speed 0 = no waits, else its own clock
bool s_fast = false;
double s_fast_speed = 0.0;
long long s_ff_anchor_field = -1, s_ff_anchor_qpc = 0;
long long s_ff_fields = 0, s_ff_wait_qpc = 0;

long long qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// whole seconds apart from the rest: Linux's counter runs at 1 GHz, and ticks * 1000000 passed 2^63 after 2 h 33 min
long long us(long long ticks) { return ticks / s_freq * 1000000 + ticks % s_freq * 1000000 / s_freq; }

// QPC of field n: anchor + (n - anchor_field) fields, exact (no accumulated rounding)
long long deadline(long long n) {
    return s_anchor_qpc + (n - s_anchor_field) * kFieldNum * s_freq / kFieldDen;
}

void wait_until(long long t) {
    for (;;) {
        const long long now = qpc();
        const long long left = t - now;
        if (left <= 0) {
            ffcc::played::waited_late(us(-left));
            return;
        }
        const long long left_us = us(left);
        if (left_us > kSpinUs && s_timer) {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>((left_us - kSpinUs) * 10);   // relative, 100 ns units
            if (SetWaitableTimerEx(s_timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
                WaitForSingleObject(s_timer, INFINITE);
                continue;
            }
        }
        if (left_us > kSpinUs) {
            Sleep(1);
        } else {
            YieldProcessor();
        }
    }
}

const char* env(const char* name) {
    const char* v = std::getenv(name);
    return v && *v ? v : nullptr;
}

// "A-B,C-D" / "R:C:M,R:C:M": up to `max` groups of `n` integers split by `sep`; returns the count
int parse_groups(const char* s, char sep, int n, long long (*out)[3], int max) {
    int k = 0;
    while (s && *s && k < max) {
        char* end = nullptr;
        long long v[3] = {0, 0, 0};
        int i = 0;
        for (; i < n; ++i) {
            v[i] = std::strtoll(s, &end, 10);
            if (end == s) return k;
            s = end;
            if (i + 1 < n) {
                if (*s != sep) return k;
                ++s;
            }
        }
        for (int j = 0; j < n; ++j) out[k][j] = v[j];
        ++k;
        if (*s == ',') ++s;
        else break;
    }
    return k;
}

bool paced_row(long long row) {
    if (s_nranges == 0) return row >= s_from_row;
    for (int i = 0; i < s_nranges; ++i) {
        if (row >= s_ranges[i][0] && row < s_ranges[i][1]) return true;
    }
    return false;
}

void first_visible() {
    // process creation to now, in ms (the boot bound of G7 counts from the process start)
    FILETIME c, e, k, u, now;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return;
    GetSystemTimePreciseAsFileTime(&now);
    const auto t = [](const FILETIME& f) {
        return (static_cast<unsigned long long>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
    };
    const long long ms = static_cast<long long>((t(now) - t(c)) / 10000);
    ffcc::status::set("boot_first_visible_ms", ms);
    ffcc::status::set("boot_first_visible_row", s_row);
    ffcc::status::set("boot_first_visible_field", s_fields);
}

}  // namespace

void init(bool free_play) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    s_freq = f.QuadPart;
    s_qpc0 = qpc();
    s_field_qpc = kFieldNum * s_freq / kFieldDen;
    const char* p = env("FFCC_PACER");
    s_on = p ? std::strcmp(p, "0") != 0 : free_play;
    if (const char* f = env("FFCC_PACER_FROM")) s_from_row = std::atoll(f);
    if (const char* r = env("FFCC_PACER_RANGES")) {
        long long g[kMaxRanges][3];
        s_nranges = parse_groups(r, '-', 2, g, kMaxRanges);
        for (int i = 0; i < s_nranges; ++i) {
            s_ranges[i][0] = g[i][0];
            s_ranges[i][1] = g[i][1];
        }
        ffcc::status::set("pacer_ranges", static_cast<long long>(s_nranges));
    }
    if (const char* st = env("FFCC_PACER_STALL")) {
        s_nstalls = parse_groups(st, ':', 3, s_stalls, kMaxStalls);
        ffcc::status::set("pacer_stalls", static_cast<long long>(s_nstalls));
    }
    if (s_on) {
        s_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!s_timer) s_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    if (const char* path = env("FFCC_PACER_LOG")) {
        s_log = std::fopen(path, "w");
        if (s_log) {
            std::setvbuf(s_log, nullptr, _IOFBF, 1 << 16);
            std::fprintf(s_log, "# qpc_freq %lld pacer %d field_us %.3f\n", s_freq, s_on ? 1 : 0,
                         1e6 * kFieldNum / kFieldDen);
        }
    }
    ffcc::status::set("pacer_on", s_on ? 1LL : 0LL);
}

bool on() { return s_on; }

// ffcc.exe --fr-rate-selftest's "slot_clock" and "long_run" (process exits after): a correction that ended 66 fields
// past where it began leaves the next slot three fields away, not 69 (the control: without align()); and ten hours on
// a 1 GHz counter convert exactly
bool selftest_slot_clock() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    s_freq = f.QuadPart;
    s_on = true, s_fast = false, s_nranges = 0, s_from_row = 0, s_row = 0;
    s_fields = s_anchor_field = 100;
    s_anchor_qpc = s_qpc0 = qpc();
    s_shift = 0;
    const long long control = field_time(169.0);
    align(167);   // this clock's field 101 is the game's 167
    const long long due = field_time(169.0);
    return due > 49000 && due < 51000 && control > 1000000;
}

bool selftest_long_run() {
    s_freq = 1000000000;
    return us(36000 * s_freq + 1500) == 36000000001ll;
}

long long now_us() { return us(qpc() - s_qpc0); }

void slip(long long us) {
    if (!s_on || s_anchor_field < 0 || us <= 0) return;
    s_anchor_qpc += us * s_freq / 1000000;
    s_slip_us += us;
}

void slip_late(long long most_us) {
    if (!s_on || s_anchor_field < 0 || s_fast || !paced_row(s_row) || most_us <= 0) return;
    const long long late = us(qpc() - deadline(s_fields + 1));   // the next field's, already past
    if (late > 0) slip(late < most_us ? late : most_us);
}

void set_fast(bool on, double speed) {
    if (on == s_fast) return;
    s_fast = on;
    s_fast_speed = speed > 0.0 ? speed : 0.0;
    s_ff_anchor_field = -1;
    if (!on) s_anchor_field = -1;   // the normal clock starts again: the next field is due when it comes
}

// fractional field f's wall time on the fields' clock (QPC), or -1 when nothing is paced now
static long long field_qpc(double f) {
    if (!s_on || s_anchor_field < 0 || s_fast || !paced_row(s_row)) return -1;
    return s_anchor_qpc + static_cast<long long>((f + static_cast<double>(s_shift - s_anchor_field)) *
                                                 static_cast<double>(kFieldNum * s_freq) / kFieldDen);
}

long long field_time(double f) {
    const long long due = field_qpc(f);
    return due < 0 ? -1 : us(due - s_qpc0);
}

void align(uint32_t retrace) {
    const long long shift = s_fields + 1 - static_cast<long long>(retrace);
    if (shift != s_shift) ++s_shift_moves;
    s_shift = shift;
}

long long missed() { return s_missed; }

long long wait_field_time(double f) {
    const long long due = field_qpc(f);
    if (due < 0) return -1;
    const long long now = qpc();
    if (now < due) {
        if (due - now > s_slot_ahead_max) s_slot_ahead_max = due - now;
        wait_until(due);
        const long long after = qpc();
        s_wait_qpc += after - now;
        s_frame_wait += after - now;
    }
    return us(due - s_qpc0);
}

void field(uint32_t) {
    ++s_fields;
    if (s_on && s_fast) {   // fast-forward (FFCC_PACER_FROM doesn't apply: the key was held)
        ++s_ff_fields;
        if (s_fast_speed > 0.0) {   // due at speed x real time, on a clock anchored at the press
            const long long n = s_fields;
            const long long now = qpc();
            if (s_ff_anchor_field < 0) {
                s_ff_anchor_field = n;
                s_ff_anchor_qpc = now;
            }
            const long long due = s_ff_anchor_qpc + static_cast<long long>(static_cast<double>((n - s_ff_anchor_field) *
                                                                          kFieldNum * s_freq / kFieldDen) / s_fast_speed);
            if (now < due) {
                wait_until(due);
                const long long after = qpc();
                s_ff_wait_qpc += after - now;
                s_frame_wait += after - now;
            } else if (now - due > kReanchorFields * s_field_qpc) {   // a stall: this clock starts again too
                s_ff_anchor_field = n;
                s_ff_anchor_qpc = now;
            }
        }
    } else if (s_on && paced_row(s_row)) {
        if (!s_was_paced) s_anchor_field = -1;   // a paced range begins: its first field is due now
        s_was_paced = true;
        const long long n = s_fields;
        long long now = qpc();
        if (s_anchor_field < 0) {
            s_anchor_field = n;   // the first field is due now
            s_anchor_qpc = now;
        }
        const long long due = deadline(n);
        if (now < due) {
            wait_until(due);
            const long long after = qpc();
            s_wait_qpc += after - now;
            s_frame_wait += after - now;
        } else if (now > due) {
            ++s_late;
            const long long late = now - due;
            if (late > s_field_qpc) {
                ++s_missed;
                ++s_frame_missed;
            }
            if (late > kReanchorFields * s_field_qpc) {   // a stall: start the clock again from here
                s_anchor_field = n;
                s_anchor_qpc = now;
                ++s_reanchors;
            }
        }
    } else {
        s_was_paced = false;
    }
    if (!s_visible && !port_vi_black()) {
        s_visible = true;
        first_visible();
    }
}

Counts counts() { return {s_fields, s_missed, s_ff_fields, us(s_wait_qpc + s_ff_wait_qpc)}; }

void logic_frame(long long row) {
    ffcc::played::logic_frame(row);
    s_row = row;
    const long long now = qpc();
    if (s_frame_start >= 0 && s_log) {
        const long long wall = now - s_frame_start;
        std::fprintf(s_log, "%lld,%lld,%lld,%lld,%lld,%lld\n", s_frame_row, us(s_frame_start - s_qpc0),
                     us(wall - s_frame_wait), us(s_frame_wait), s_frame_missed, s_fields - s_frame_fields0);
    }
    if (s_frame_start >= 0) ffcc::droid::logic_frame(us(now - s_frame_start - s_frame_wait), s_fields - s_frame_fields0);
    s_frame_start = now;
    s_frame_row = row;
    s_frame_wait = 0;
    s_frame_missed = 0;
    s_frame_fields0 = s_fields;
    ++s_frames;
    for (int i = 0; i < s_nstalls; ++i) {   // FFCC_PACER_STALL: the planted control, this frame's work
        if (row >= s_stalls[i][0] && row < s_stalls[i][0] + s_stalls[i][1] && s_stalls[i][2] > 0) {
            Sleep(static_cast<DWORD>(s_stalls[i][2]));
            ++s_stall_frames;
            break;
        }
    }
}

void finish() {
    ffcc::status::set("pacer_fields", s_fields);
    ffcc::status::set("pacer_late_fields", s_late);
    ffcc::status::set("pacer_missed_fields", s_missed);
    ffcc::status::set("pacer_reanchors", s_reanchors);
    ffcc::status::set("pacer_wait_ms", us(s_wait_qpc) / 1000);
    ffcc::status::set("logic_frames", s_frames);
    if (s_slip_us) ffcc::status::set("pacer_slip_ms", s_slip_us / 1000);
    ffcc::status::set("pacer_shift", s_shift);
    ffcc::status::set("pacer_shift_moves", s_shift_moves);
    ffcc::status::set("pacer_slot_ahead_max_ms", us(s_slot_ahead_max) / 1000);
    if (s_nstalls) ffcc::status::set("pacer_stall_frames", s_stall_frames);
    if (s_ff_fields) {
        ffcc::status::set("pacer_ff_fields", s_ff_fields);
        ffcc::status::set("pacer_ff_wait_ms", us(s_ff_wait_qpc) / 1000);
    }
    if (s_log) std::fflush(s_log);
}

}  // namespace ffcc::pacer
