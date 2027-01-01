// port/compat/linux/bionic_backtrace.h: glibc's <execinfo.h> backtrace() for bionic, which has it only from Android 13 on.
#pragma once
#include <unwind.h>

inline int backtrace(void** out, int max) {
    struct Walk {
        void** out;
        int max, n;
    } w{out, max, 0};
    _Unwind_Backtrace([](struct _Unwind_Context* c, void* p) -> _Unwind_Reason_Code {
        auto* w = static_cast<Walk*>(p);
        const uintptr_t pc = _Unwind_GetIP(c);
        if (!pc || w->n == w->max) return _URC_END_OF_STACK;
        w->out[w->n++] = reinterpret_cast<void*>(pc);
        return _URC_NO_REASON;
    }, &w);
    return w.n;
}
