/* port/gekko/axfx.h: the AXFX effects' inline asm in C: reverb_std.c HandleReverb2,
 * reverb_hi.c DoCrossTalk + HandleReverb, reverb_hi_4ch.c HandleReverbDpl2 (the same loop on the
 * 4-channel work), chorus.c do_src1 / do_src2. Each function computes what its instructions compute,
 * in the order they compute it; tools/port/axfx_tests.py runs the asm text itself in an interpreter
 * against these (port/tests/p2w4_axfx_tests.cpp) and requires bit equality.
 *
 * The loops are scalar Gekko floating point (only DoCrossTalk uses paired singles), with no
 * quantized loads or stores: every operand is a single held in a double register. Each op as the
 * oracle (Dolphin 2609b, Jit64, its defaults) computes it:
 *   fmuls / fadds / fsubs, ps_mul, ps_sum0: the exact result rounded to single (Dolphin rounds a
 *     double result to single; for single inputs that double rounding is innocuous) = C's float ops.
 *   fmadds / fnmsubs: a*c + b (resp. -(a*c - b)) rounded ONCE to single. Dolphin 2609b's
 *     Core.AccurateFmadds (default true: MainSettings.cpp, Jit64 fmaddXX) computes the double FMA
 *     and, when the double lands exactly on a single-precision tie (its low 29 fraction bits are
 *     0x10000000), moves it one double ulp towards the exact value using the sum's exact error
 *     (2Sum). That is gekko_fmadds (fmadds.h, shared with ps.h's madd()). It differs from plain double
 *     rounding only on those ties, and from the hardware only when the single result is subnormal (the tie
 *     test looks at the bit position of a normal single).
 *   fctiwz / fctiw: truncation / round-to-nearest-even (FPSCR RN = 0, the SDK's default) to s32,
 *     saturating (>= 2^31 -> 0x7FFFFFFF, < -2^31 and NaN -> 0x80000000); stfiwx stores that word.
 *   the i2fMagic idiom (xoris 0x8000 under a 0x43300000 high word, lfd, fsubs 2^52 + 2^31): exactly
 *     (float)(s32) rounded to nearest = C's int -> float conversion.
 * Plain C (valid C++ too; the AXFX units compile as C, the test as C++), no intrinsics, so
 * -ffp-contract never matters: each fused op is spelled out in double, every other op is a
 * separate float statement.
 *
 * The kernels take the decomp's own AXFX structs (dolphin/axfx.h), so they run on the host structs
 * (64-bit pointers); the delay-line points stay byte offsets, as the asm keeps them. The AUX
 * buffers are host s32 (the host DSP writes them natively). */
#ifndef FFCC_PORT_GEKKO_AXFX_H
#define FFCC_PORT_GEKKO_AXFX_H

#include <stdint.h>
#include <dolphin/axfx.h>

/* the stray pointer word of reverb_hi's pre-delay (below); the test maps it to a GC address */
#ifndef FFCC_AXFX_PTR32
#define FFCC_AXFX_PTR32(p) ((uint32_t)(uintptr_t)(p))
#endif

/* fmadds as Dolphin 2609b computes it (see the header comment): the one shared model, fmadds.h
 * (ps.h's madd() uses it too) */
#include "fmadds.h"
static inline float gekko_axfx_fmadds(float a, float c, float b) { return gekko_fmadds(a, c, b); }
/* fnmsubs d = -(a*c - b): Dolphin's msub is the madd of -b, rounded to single, then negated */
static inline float gekko_axfx_fnmsubs(float a, float c, float b) { return -gekko_axfx_fmadds(a, c, -b); }

static inline int32_t gekko_axfx_sat(double r) {
    if (r != r) return INT32_MIN;
    if (r >= 2147483648.0) return INT32_MAX;
    if (r < -2147483648.0) return INT32_MIN;
    return (int32_t)r;
}
/* fctiwz: truncation toward zero, saturating */
static inline int32_t gekko_axfx_fctiwz(float x) { return gekko_axfx_sat(__builtin_trunc((double)x)); }
/* fctiw with RN = 0: round to nearest, ties to even, saturating */
static inline int32_t gekko_axfx_fctiw(float x) { return gekko_axfx_sat(__builtin_rint((double)x)); }
/* the i2fMagic conversion */
static inline float gekko_axfx_i2f(int32_t v) { return (float)v; }

/* the float at a delay line's byte offset */
static inline float* gekko_axfx_at(float* base, int32_t byteOff) { return (float*)((char*)base + byteOff); }

/* one delay-line step as the asm does it: store at in, load at out (the store first: when the
 * points meet, the load sees the new value); each point += 4 and wraps to 0 at length */
static inline float gekko_axfx_dl(float* inputs, int32_t length, int32_t* in, int32_t* out, float v) {
    float o;
    *gekko_axfx_at(inputs, *in) = v;
    *in += 4;
    if (*in == length) *in = 0;
    o = *gekko_axfx_at(inputs, *out);
    *out += 4;
    if (*out == length) *out = 0;
    return o;
}

static const float gekko_axfx_value0_3 = 0.3f; /* reverb_std.c / reverb_hi.c value0_3, value0_6 */
static const float gekko_axfx_value0_6 = 0.6f;

/* reverb_std.c HandleReverb2(sptr, rv): three channels in one call (k = 0..2), sptr walking on
 * through the contiguous left/right/surround AUX buffers (160 samples each). Per sample: optional
 * pre-delay, two combs, an all-pass, a one-pole low-pass, an all-pass, the wet/dry mix. */
static inline void gekko_axfx_reverb_std(s32* sptr, AXFX_REVSTD_WORK* rv) {
    const float apc = rv->allPassCoeff;             /* f2 */
    const float damp = rv->damping;                 /* f11 */
    const float wet = rv->level * gekko_axfx_value0_6; /* f3 = fmuls f8, f9 */
    const float dry = gekko_axfx_value0_6 - wet;    /* f4 = fsubs f9, f3 */
    int k, i;
    for (k = 0; k < 3; k++) {
        const float cc0 = rv->combCoef[2 * k], cc1 = rv->combCoef[2 * k + 1]; /* f19, f20 */
        float lp = rv->lpLastout[k];                                        /* f7 */
        float* const pdLine = rv->preDelayLine[k];                          /* r27 */
        float* pdPtr = rv->preDelayPtr[k];                                  /* r28 */
        const int32_t pdTime = rv->preDelayTime;
        float* const pdEnd = pdTime != 0 ? pdLine + (pdTime - 1) : 0;        /* r22 */
        AXFX_REVSTD_DELAYLINE* const C0 = &rv->C[2 * k];
        AXFX_REVSTD_DELAYLINE* const C1 = &rv->C[2 * k + 1];
        AXFX_REVSTD_DELAYLINE* const A0 = &rv->AP[2 * k];
        AXFX_REVSTD_DELAYLINE* const A1 = &rv->AP[2 * k + 1];
        int32_t c0i = C0->inPoint, c0o = C0->outPoint, c1i = C1->inPoint, c1o = C1->outPoint;
        int32_t a0i = A0->inPoint, a0o = A0->outPoint, a1i = A1->inPoint, a1o = A1->outPoint;
        float c0l = C0->lastOutput, c1l = C1->lastOutput, a0l = A0->lastOutput, a1l = A1->lastOutput; /* f15-f18 */
        for (i = 0; i < 160; i++) {
            const float in = gekko_axfx_i2f(sptr[0]); /* f12 (the asm loads it a sample ahead: same value) */
            float x = in;                            /* f13 */
            float s0, s1, t, y, d;
            if (pdTime != 0) {
                x = *pdPtr;
                pdPtr++;
                pdPtr[-1] = in;
                if (pdPtr == pdEnd) pdPtr = pdLine;
            }
            s0 = gekko_axfx_fmadds(cc0, c0l, x); /* f8 */
            s1 = gekko_axfx_fmadds(cc1, c1l, x); /* f9 */
            *gekko_axfx_at(C0->inputs, c0i) = s0;
            *gekko_axfx_at(C1->inputs, c1i) = s1;
            t = *gekko_axfx_at(C0->inputs, c0o);   /* f14 */
            c1l = *gekko_axfx_at(C1->inputs, c1o); /* f16 */
            c0i += 4; c0o += 4; c1i += 4; c1o += 4;
            if (c0i == C0->length) c0i = 0;
            if (c0o == C0->length) c0o = 0;
            if (c1i == C1->length) c1i = 0;
            if (c1o == C1->length) c1o = 0;
            c0l = t;
            t = t + c1l;
            y = gekko_axfx_fmadds(apc, a0l, t);                     /* f9 */
            t = gekko_axfx_fnmsubs(apc, y, a0l);                    /* f14 */
            a0l = gekko_axfx_dl(A0->inputs, A0->length, &a0i, &a0o, y); /* f17 */
            t = t * gekko_axfx_value0_3;
            t = gekko_axfx_fmadds(damp, lp, t);
            y = gekko_axfx_fmadds(apc, a1l, t);
            lp = t;
            *gekko_axfx_at(A1->inputs, a1i) = y;
            t = gekko_axfx_fnmsubs(apc, y, a1l);
            d = dry * in; /* f8 = fmuls f4, f12 */
            a1l = *gekko_axfx_at(A1->inputs, a1o);
            a1i += 4; a1o += 4;
            t = gekko_axfx_fmadds(wet, t, d);
            if (a1i == A1->length) a1i = 0;
            if (a1o == A1->length) a1o = 0;
            sptr[0] = gekko_axfx_fctiwz(t);
            sptr++;
        }
        C0->inPoint = c0i; C0->outPoint = c0o; C1->inPoint = c1i; C1->outPoint = c1o;
        C0->lastOutput = c0l; C1->lastOutput = c1l;
        A0->inPoint = a0i; A0->outPoint = a0o; A1->inPoint = a1i; A1->outPoint = a1o;
        A0->lastOutput = a0l; A1->lastOutput = a1l;
        rv->lpLastout[k] = lp;
        rv->preDelayPtr[k] = pdPtr;
    }
}

/* reverb_hi.c DoCrossTalk(l, r, cross, invcross): per sample pair, products rounded to single
 * (ps_mul), summed (ps_sum0), then fctiw (round to nearest):
 *   l' = l*invcross + r*cross, r' = l*cross + r*invcross. (The asm's ps_muls0 by 1.0f is exact.) */
static inline void gekko_axfx_crosstalk(s32* l, s32* r, float cross, float invcross) {
    int i;
    for (i = 0; i < 160; i++) {
        const float L = gekko_axfx_i2f(l[i]), R = gekko_axfx_i2f(r[i]);
        const float pl0 = L * invcross, pl1 = R * cross; /* f11 = f9 * f3 */
        const float pr0 = L * cross, pr1 = R * invcross; /* f12 = f9 * f4 */
        const float nl = pl0 + pl1;
        const float nr = pr0 + pr1;
        l[i] = gekko_axfx_fctiw(nl);
        r[i] = gekko_axfx_fctiw(nr);
    }
}

/* reverb_hi.c HandleReverb(sptr, rv, k) and reverb_hi_4ch.c HandleReverbDpl2 (the same asm on
 * AXFX_REVHI_WORK_DPL2), one channel k of 160 samples: three combs, two all-passes, the low-pass,
 * a third all-pass, the wet/dry mix. The works differ in size, not in field types, so the caller
 * passes its fields (the asm loads them at entry, preDelayPtr[k] every sample).
 *
 * The pre-delay, as the asm does it (an SDK bug, kept): it reads rv->preDelayPtr[k] afresh every
 * sample, steps it, and stores the stepped pointer at preDelayLine[k] + the GC offset of
 * preDelayPtr in the work (`stw r29, preDelayPtr(r30)`, r30 = the line) instead of back into rv.
 * So the pointer never moves: the pre-delay is one sample through line[0], and each sample writes a
 * pointer word into the line at byte pdPtrGcOff (0x1B8; DPL2 0x244), which the line never reads
 * back (only line[0] is read). Here the word is FFCC_AXFX_PTR32(p), written only when it lies
 * inside the line: on the GameCube a shorter line has it land in whatever the heap holds next. */
static inline void gekko_axfx_reverb_hi(s32* sptr, AXFX_REVHI_DELAYLINE* Cs, AXFX_REVHI_DELAYLINE* APs,
                                        const f32* combCoef, f32* lpLastout, float apc, float damp, float level,
                                        int32_t pdTime, f32* const* preDelayLine, f32* const* preDelayPtr, int k,
                                        int32_t pdPtrGcOff) {
    const float wet = level * gekko_axfx_value0_6; /* f3 */
    const float dry = gekko_axfx_value0_6 - wet;   /* f4 */
    AXFX_REVHI_DELAYLINE* const C0 = &Cs[3 * k];
    AXFX_REVHI_DELAYLINE* const C1 = &Cs[3 * k + 1];
    AXFX_REVHI_DELAYLINE* const C2 = &Cs[3 * k + 2];
    AXFX_REVHI_DELAYLINE* const A0 = &APs[3 * k];
    AXFX_REVHI_DELAYLINE* const A1 = &APs[3 * k + 1];
    AXFX_REVHI_DELAYLINE* const A2 = &APs[3 * k + 2];
    const float cc0 = combCoef[3 * k], cc1 = combCoef[3 * k + 1], cc2 = combCoef[3 * k + 2]; /* f22-f24 */
    float lp = lpLastout[k];                                                               /* f25 */
    int32_t c0i = C0->inPoint, c0o = C0->outPoint, c1i = C1->inPoint, c1o = C1->outPoint, c2i = C2->inPoint,
            c2o = C2->outPoint;
    int32_t a0i = A0->inPoint, a0o = A0->outPoint, a1i = A1->inPoint, a1o = A1->outPoint, a2i = A2->inPoint,
            a2o = A2->outPoint;
    float c0l = C0->lastOutput, c1l = C1->lastOutput, c2l = C2->lastOutput; /* f16-f18 */
    float a0l = A0->lastOutput, a1l = A1->lastOutput, a2l = A2->lastOutput; /* f19-f21 */
    int i;
    for (i = 0; i < 160; i++) {
        const float in = gekko_axfx_i2f(sptr[0]); /* f12 */
        float x = in;                            /* f13 */
        float s0, s1, s2, t, y, d;
        if (pdTime != 0) {
            float* const line = preDelayLine[k]; /* r30 */
            float* p = preDelayPtr[k];           /* r29: never written back (the bug) */
            p++;
            x = p[-1];
            p[-1] = in;
            if (p == (float*)((char*)line + (pdTime - 1) * 4)) p = line;
            if ((int64_t)pdTime * 4 >= (int64_t)pdPtrGcOff + 4)
                *(uint32_t*)((char*)line + pdPtrGcOff) = FFCC_AXFX_PTR32(p);
        }
        s0 = gekko_axfx_fmadds(cc0, c0l, x); /* f8 */
        s1 = gekko_axfx_fmadds(cc1, c1l, x); /* f9 */
        *gekko_axfx_at(C0->inputs, c0i) = s0;
        *gekko_axfx_at(C1->inputs, c1i) = s1;
        t = *gekko_axfx_at(C0->inputs, c0o);   /* f14 */
        c1l = *gekko_axfx_at(C1->inputs, c1o); /* f17 */
        c0i += 4; c0o += 4; c1i += 4; c1o += 4;
        c0l = t;
        t = t + c1l;
        if (c0i == C0->length) c0i = 0;
        s2 = gekko_axfx_fmadds(cc2, c2l, x); /* f8 */
        if (c0o == C0->length) c0o = 0;
        if (c1i == C1->length) c1i = 0;
        c2l = gekko_axfx_dl(C2->inputs, C2->length, &c2i, &c2o, s2); /* f18 */
        if (c1o == C1->length) c1o = 0;
        t = t + c2l;
        y = gekko_axfx_fmadds(apc, a0l, t); /* f9 */
        t = gekko_axfx_fnmsubs(apc, y, a0l);
        a0l = gekko_axfx_dl(A0->inputs, A0->length, &a0i, &a0o, y); /* f19 */
        y = gekko_axfx_fmadds(apc, a1l, t);                         /* f8 */
        t = gekko_axfx_fnmsubs(apc, y, a1l);
        a1l = gekko_axfx_dl(A1->inputs, A1->length, &a1i, &a1o, y); /* f20 */
        t = t * gekko_axfx_value0_3;
        t = gekko_axfx_fmadds(damp, lp, t);
        y = gekko_axfx_fmadds(apc, a2l, t); /* f9 */
        lp = t;
        *gekko_axfx_at(A2->inputs, a2i) = y;
        t = gekko_axfx_fnmsubs(apc, y, a2l);
        d = dry * in;                          /* f8 */
        a2l = *gekko_axfx_at(A2->inputs, a2o); /* f21 */
        a2i += 4; a2o += 4;
        t = gekko_axfx_fmadds(wet, t, d);
        if (a2i == A2->length) a2i = 0;
        if (a2o == A2->length) a2o = 0;
        sptr[0] = gekko_axfx_fctiwz(t);
        sptr++;
    }
    C0->inPoint = c0i; C0->outPoint = c0o; C1->inPoint = c1i; C1->outPoint = c1o; C2->inPoint = c2i; C2->outPoint = c2o;
    C0->lastOutput = c0l; C1->lastOutput = c1l; C2->lastOutput = c2l;
    A0->inPoint = a0i; A0->outPoint = a0o; A1->inPoint = a1i; A1->outPoint = a1o; A2->inPoint = a2i; A2->outPoint = a2o;
    A0->lastOutput = a0l; A1->lastOutput = a1l; A2->lastOutput = a2l;
    lpLastout[k] = lp;
}

/* chorus.c's tap index: rlwinm r10, posLo, 7, 21, 27 (rotate left 7, keep bits 4..10), as the asm
 * has it: bits 29-31 and 0-3 of posLo (the low 16 are always 0 here, pitchLo being << 16), times
 * 16 bytes: four taps of rsmpTab12khz. */
static inline const float* gekko_axfx_taps(const float* tab, uint32_t posLo) {
    const uint32_t rot = (posLo << 7) | (posLo >> 25);
    return (const float*)((const char*)tab + (rot & 0x7F0u));
}

/* chorus.c do_src1(src): pitch below 1 (pitchHi 0): 160 output samples of a 4-tap interpolation
 * over the history f1..f4, the source advancing one sample when posLo carries (addc, mcrxr). */
static inline void gekko_axfx_chorus_src1(AXFX_CHORUS_SRCINFO* src, const float* tab) {
    uint32_t posLo = src->posLo, posHi = src->posHi; /* r4, r5 */
    const uint32_t pitchLo = src->pitchLo, trigger = src->trigger, target = src->target;
    const s32* const base = src->smpBase;
    s32* dest = src->dest;
    s32* const old = src->old;
    float f1 = gekko_axfx_i2f(old[0]), f2 = gekko_axfx_i2f(old[1]), f3 = gekko_axfx_i2f(old[2]);
    float f4 = gekko_axfx_i2f(base[posHi]);
    int n = 160;
    for (;;) {
        const float* t = gekko_axfx_taps(tab, posLo);
        const uint32_t sum = posLo + pitchLo;
        const int carry = sum < posLo;
        float v;
        posLo = sum;
        v = f1 * t[0];
        v = gekko_axfx_fmadds(f2, t[1], v);
        v = gekko_axfx_fmadds(f3, t[2], v);
        if (!carry) {
            v = gekko_axfx_fmadds(f4, t[3], v);
            *dest++ = gekko_axfx_fctiwz(v);
            if (--n == 0) break;
            continue;
        }
        posHi++;
        f1 = f2; f2 = f3; f3 = f4; /* after their products: in the asm each fmr follows its use */
        if (posHi == trigger) posHi = target;
        v = gekko_axfx_fmadds(f4, t[3], v);
        dest++;
        dest[-1] = gekko_axfx_fctiwz(v);
        if (--n == 0) break;
        f4 = gekko_axfx_i2f(base[posHi]);
    }
    old[0] = gekko_axfx_fctiwz(f1);
    old[1] = gekko_axfx_fctiwz(f2);
    old[2] = gekko_axfx_fctiwz(f3);
    src->posLo = posLo;
    src->posHi = posHi;
}

/* chorus.c do_src2(src): pitch in [1, 2) (pitchHi 1): the source advances one sample per output,
 * two when posLo carries. */
static inline void gekko_axfx_chorus_src2(AXFX_CHORUS_SRCINFO* src, const float* tab) {
    uint32_t posLo = src->posLo, posHi = src->posHi;
    const uint32_t pitchLo = src->pitchLo, trigger = src->trigger, target = src->target;
    const s32* const base = src->smpBase;
    s32* dest = src->dest;
    s32* const old = src->old;
    float f1 = gekko_axfx_i2f(old[0]), f2 = gekko_axfx_i2f(old[1]), f3 = gekko_axfx_i2f(old[2]);
    float f4 = gekko_axfx_i2f(base[posHi]);
    int n = 160;
    for (;;) {
        const float* t = gekko_axfx_taps(tab, posLo);
        const uint32_t sum = posLo + pitchLo;
        const int carry = sum < posLo;
        float v;
        posLo = sum;
        posHi++;
        if (!carry) {
            v = f1 * t[0];
            f1 = f2;
            v = gekko_axfx_fmadds(f2, t[1], v);
            f2 = f3;
            v = gekko_axfx_fmadds(f3, t[2], v);
            f3 = f4;
            if (posHi == trigger) posHi = target;
            v = gekko_axfx_fmadds(f4, t[3], v);
        } else {
            uint32_t p1;
            float n3;
            if (posHi == trigger) posHi = target;
            p1 = posHi;
            posHi++;
            n3 = gekko_axfx_i2f(base[p1]); /* the new f3 */
            v = f1 * t[0];
            f1 = f3;
            v = gekko_axfx_fmadds(f2, t[1], v);
            v = gekko_axfx_fmadds(f3, t[2], v);
            f3 = n3;
            f2 = f4;
            if (posHi == trigger) posHi = target;
            v = gekko_axfx_fmadds(f4, t[3], v);
        }
        dest++;
        dest[-1] = gekko_axfx_fctiwz(v);
        if (--n == 0) break;
        f4 = gekko_axfx_i2f(base[posHi]);
    }
    old[0] = gekko_axfx_fctiwz(f1);
    old[1] = gekko_axfx_fctiwz(f2);
    old[2] = gekko_axfx_fctiwz(f3);
    src->posLo = posLo;
    src->posHi = posHi;
}

#endif /* FFCC_PORT_GEKKO_AXFX_H */
