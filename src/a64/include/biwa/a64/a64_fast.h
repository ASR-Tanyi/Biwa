/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Biwa contributors */

/* The FP fast path of lifted code (docs/design/04-cpu-recompiler.md, "Fast path in lifted code").
   Each sem_fast_X has the signature of the exact core sem_X and gives the same value: it computes
   with the host's instructions, checks the result cheaply, and only when the check fires calls the
   exact core, out of line, on the original operands. The host's MXCSR follows FPCR here: its
   rounding mode, and DAZ and FTZ from FPCR.FZ; the exact cores run with DAZ and FTZ off, so the
   slow path switches them off around its call. FPSR is best effort: the flags the host raises.
   The cores with no fast path yet are only the slow path.

   CallWriter writes these names for the exact ones in its fast mode; the interpreter and strict_fp
   use the exact cores. Without SSE (other hosts) every sem_fast_X is the exact core. */

#ifndef BIWA_A64_FAST_H
#define BIWA_A64_FAST_H

#include "biwa/a64/a64_sem.h"

#if defined(__x86_64__)
#include <immintrin.h>
#endif

#ifdef __cplusplus
extern "C" {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wold-style-cast"
#endif

/* The slow paths, sem_fast_slow_X for each core here: the exact core, out of line in fast.c,
   compiled once and never inlined into lifted code (on x86 with DAZ and FTZ off around it; the
   flags it raises stay). Hosts without the SSE paths call them for everything: inlined at every
   instruction, the exact cores' lanes and cases multiply lifted code's size and compile time.
   X(type, name, parameters, arguments). */
#define SEM_FAST_SLOW_CORES(X)                                                                                    \
    X(uint64_t, fp_binary, (BiwaCpu * cpu, bool dbl, unsigned op, uint64_t a, uint64_t b), (cpu, dbl, op, a, b))  \
    X(uint64_t, fp_sqrt, (BiwaCpu * cpu, bool dbl, uint64_t a), (cpu, dbl, a))                                    \
    X(uint64_t, fp_muladd, (BiwaCpu * cpu, bool dbl, uint64_t addend, uint64_t a, uint64_t b),                    \
      (cpu, dbl, addend, a, b))                                                                                   \
    X(uint64_t, fp_convert, (BiwaCpu * cpu, bool from_dbl, uint64_t x), (cpu, from_dbl, x))                       \
    X(uint64_t, fp_to_int,                                                                                        \
      (BiwaCpu * cpu, bool dbl, uint64_t x, unsigned fbits, unsigned rounding, unsigned bits, bool is_unsigned),  \
      (cpu, dbl, x, fbits, rounding, bits, is_unsigned))                                                          \
    X(uint64_t, fp_round_int, (BiwaCpu * cpu, bool dbl, uint64_t x, unsigned rounding, bool exact),               \
      (cpu, dbl, x, rounding, exact))                                                                             \
    X(SemVec, simd_fp3,                                                                                           \
      (BiwaCpu * cpu, unsigned op, bool q, bool scalar, bool pairwise, bool dbl, SemVec a, SemVec b, SemVec acc), \
      (cpu, op, q, scalar, pairwise, dbl, a, b, acc))                                                             \
    X(SemVec, simd_fp_reduce, (BiwaCpu * cpu, unsigned op, bool dbl, unsigned lanes, SemVec a),                   \
      (cpu, op, dbl, lanes, a))                                                                                   \
    X(SemVec, simd_fp1,                                                                                           \
      (BiwaCpu * cpu, unsigned op, bool q, bool scalar, bool dbl, SemVec a, unsigned rounding, bool is_unsigned,  \
       unsigned fbits, bool exact),                                                                               \
      (cpu, op, q, scalar, dbl, a, rounding, is_unsigned, fbits, exact))                                          \
    X(SemVec, simd_fcvtl, (BiwaCpu * cpu, bool q, bool dbl, SemVec a), (cpu, q, dbl, a))                          \
    X(SemVec, simd_fcvtn, (BiwaCpu * cpu, bool q, bool scalar, bool dbl, bool odd, SemVec a, SemVec old),         \
      (cpu, q, scalar, dbl, odd, a, old))

#define SEM_FAST_DECLARE_SLOW(type, name, params, args) \
    __attribute__((cold, noinline)) type sem_fast_slow_##name params;
SEM_FAST_SLOW_CORES(SEM_FAST_DECLARE_SLOW)
#undef SEM_FAST_DECLARE_SLOW

#if defined(__x86_64__)

#define SEM_MXCSR_DAZ 0x0040u
#define SEM_MXCSR_FTZ 0x8000u

/* MXCSR for FPCR in the fast path: its rounding mode, and DAZ and FTZ with FZ. */
static inline unsigned sem_fast_mxcsr(uint32_t fpcr) {
    return sem_mxcsr_rounding(fpcr) | ((fpcr & SEM_FPCR_FZ) != 0 ? SEM_MXCSR_DAZ | SEM_MXCSR_FTZ : 0);
}

/* Before lifted code runs on a host thread: FPCR's mode, no flags raised. */
static inline void sem_fast_fp_enter(const BiwaCpu* cpu) { _mm_setcsr(SEM_MXCSR_MASKS | sem_fast_mxcsr(cpu->fpcr)); }

/* MSR FPCR in the fast path: the writable bits, and MXCSR's mode with them (the flags kept). */
static inline void sem_fast_set_fpcr(BiwaCpu* cpu, uint64_t value) {
    cpu->fpcr = (uint32_t)value & SEM_FPCR_MASK;
    _mm_setcsr((_mm_getcsr() & (SEM_MXCSR_MASKS | SEM_MXCSR_FLAGS)) | sem_fast_mxcsr(cpu->fpcr));
}

/* A host result ARM gives too: not a NaN (ARM's NaN propagation and default NaN differ from x86's)
   and, with FZ, not the smallest normal (ARM flushes results tiny before rounding, which takes in
   those that round up to it; FTZ flushes those tiny after rounding). */
static inline bool sem_fast_ok(const BiwaCpu* cpu, bool dbl, uint64_t r) {
    const uint64_t magnitude = sem_fp_magnitude(dbl, r);
    if (magnitude > sem_fp_infinity(dbl)) {
        return false;
    }
    return (cpu->fpcr & SEM_FPCR_FZ) == 0 || magnitude != sem_fp_min_normal(dbl);
}

/* FADD, FSUB, FMUL, FDIV. */
static inline uint64_t sem_fast_fp_binary(BiwaCpu* cpu, bool dbl, unsigned op, uint64_t a, uint64_t b) {
    uint64_t r = 0;
    if (dbl) {
        const double x = sem_f64(a);
        const double y = sem_f64(b);
        r = sem_f64_bits(op == SEM_FP_ADD ? x + y : op == SEM_FP_SUB ? x - y : op == SEM_FP_MUL ? x * y : x / y);
    } else {
        const float x = sem_f32((uint32_t)a);
        const float y = sem_f32((uint32_t)b);
        r = sem_f32_bits(op == SEM_FP_ADD ? x + y : op == SEM_FP_SUB ? x - y : op == SEM_FP_MUL ? x * y : x / y);
    }
    return sem_fast_ok(cpu, dbl, r) ? r : sem_fast_slow_fp_binary(cpu, dbl, op, a, b);
}

/* FSQRT. */
static inline uint64_t sem_fast_fp_sqrt(BiwaCpu* cpu, bool dbl, uint64_t a) {
    const uint64_t r = dbl ? sem_f64_bits(_mm_cvtsd_f64(_mm_sqrt_sd(_mm_setzero_pd(), _mm_set_sd(sem_f64(a)))))
                           : sem_f32_bits(_mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(sem_f32((uint32_t)a)))));
    return sem_fast_ok(cpu, dbl, r) ? r : sem_fast_slow_fp_sqrt(cpu, dbl, a);
}

/* FMADD (and the others, operands negated by the caller): addend + a * b, fused (FMA3). */
static inline uint64_t sem_fast_fp_muladd(BiwaCpu* cpu, bool dbl, uint64_t addend, uint64_t a, uint64_t b) {
#if defined(__FMA__)
    const uint64_t r = dbl ? sem_f64_bits(_mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(sem_f64(a)), _mm_set_sd(sem_f64(b)),
                                                                     _mm_set_sd(sem_f64(addend)))))
                           : sem_f32_bits(_mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(sem_f32((uint32_t)a)),
                                                                     _mm_set_ss(sem_f32((uint32_t)b)),
                                                                     _mm_set_ss(sem_f32((uint32_t)addend)))));
    if (sem_fast_ok(cpu, dbl, r)) {
        return r;
    }
#endif
    return sem_fast_slow_fp_muladd(cpu, dbl, addend, a, b);
}

/* FCVT between single and double precision: CVTSD2SS rounds as MXCSR says (and with FZ flushes
   results tiny after rounding: the smallest normal goes to the exact core), CVTSS2SD is exact. */
static inline uint64_t sem_fast_fp_convert(BiwaCpu* cpu, bool from_dbl, uint64_t x) {
    if (from_dbl) {
        const uint64_t r = sem_f32_bits(_mm_cvtss_f32(_mm_cvtsd_ss(_mm_setzero_ps(), _mm_set_sd(sem_f64(x)))));
        return sem_fast_ok(cpu, false, r) ? r : sem_fast_slow_fp_convert(cpu, from_dbl, x);
    }
    const uint64_t r = sem_f64_bits(_mm_cvtsd_f64(_mm_cvtss_sd(_mm_setzero_pd(), _mm_set_ss(sem_f32((uint32_t)x)))));
    return sem_fast_ok(cpu, true, r) ? r : sem_fast_slow_fp_convert(cpu, from_dbl, x);
}

/* ROUNDSD / ROUNDSS for ARM's rounding (nearest, +inf, -inf, zero; not ties away, which they do not
   have), raising no exception. In lifted code `rounding` is a constant but for FRINTI. */
static inline __m128d sem_fast_round_sd(__m128d x, unsigned rounding) {
    switch (rounding) {
        case SEM_ROUND_UP:
            return _mm_round_sd(x, x, _MM_FROUND_TO_POS_INF | _MM_FROUND_NO_EXC);
        case SEM_ROUND_DOWN:
            return _mm_round_sd(x, x, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);
        case SEM_ROUND_ZERO:
            return _mm_round_sd(x, x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
        default:
            return _mm_round_sd(x, x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    }
}
static inline __m128 sem_fast_round_ss(__m128 x, unsigned rounding) {
    switch (rounding) {
        case SEM_ROUND_UP:
            return _mm_round_ss(x, x, _MM_FROUND_TO_POS_INF | _MM_FROUND_NO_EXC);
        case SEM_ROUND_DOWN:
            return _mm_round_ss(x, x, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);
        case SEM_ROUND_ZERO:
            return _mm_round_ss(x, x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
        default:
            return _mm_round_ss(x, x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    }
}

/* FRINTN, FRINTP, FRINTM, FRINTZ, FRINTI, and FRINTX (`exact`: FPCR's rounding, which MXCSR has,
   raising the inexact flag). FRINTA (ties away) and NaNs go to the exact core. */
static inline uint64_t sem_fast_fp_round_int(BiwaCpu* cpu, bool dbl, uint64_t x, unsigned rounding, bool exact) {
    if (rounding != SEM_ROUND_AWAY) {
        uint64_t r = 0;
        if (dbl) {
            const __m128d v = _mm_set_sd(sem_f64(x));
            r = sem_f64_bits(
                _mm_cvtsd_f64(exact ? _mm_round_sd(v, v, _MM_FROUND_CUR_DIRECTION) : sem_fast_round_sd(v, rounding)));
        } else {
            const __m128 v = _mm_set_ss(sem_f32((uint32_t)x));
            r = sem_f32_bits(
                _mm_cvtss_f32(exact ? _mm_round_ss(v, v, _MM_FROUND_CUR_DIRECTION) : sem_fast_round_ss(v, rounding)));
        }
        if (sem_fp_magnitude(dbl, r) <= sem_fp_infinity(dbl)) {
            return r;
        }
    }
    return sem_fast_slow_fp_round_int(cpu, dbl, x, rounding, exact);
}

/* FCVT[NPMZ][SU] (scalar, integer and fixed-point): scaled by 2^fbits (exact), rounded with ROUNDSD,
   converted with CVTTSD2SI to 64 bits. A 32-bit result is range-checked; a 64-bit signed one is
   INT64_MIN for a NaN or an overflow (and -2^63 itself). Those go to the exact core, and so do ties
   away (FCVTA*) and 64-bit unsigned results. */
static inline uint64_t sem_fast_fp_to_int(BiwaCpu* cpu, bool dbl, uint64_t x, unsigned fbits, unsigned rounding,
                                          unsigned bits, bool is_unsigned) {
    if (rounding != SEM_ROUND_AWAY && !(is_unsigned && bits == 64)) {
        int64_t i = 0;
        if (dbl) {
            double value = sem_f64(x);
            if (fbits != 0) {
                value *= sem_f64((uint64_t)(1023 + fbits) << 52);
            }
            const __m128d v = _mm_set_sd(value);
            i = _mm_cvttsd_si64(rounding == SEM_ROUND_ZERO ? v : sem_fast_round_sd(v, rounding));
        } else {
            float value = sem_f32((uint32_t)x);
            if (fbits != 0) {
                value *= sem_f32((uint32_t)(127 + fbits) << 23);
            }
            const __m128 v = _mm_set_ss(value);
            i = _mm_cvttss_si64(rounding == SEM_ROUND_ZERO ? v : sem_fast_round_ss(v, rounding));
        }
        if (bits == 64) {
            if (i != INT64_MIN) {
                return (uint64_t)i;
            }
        } else if (is_unsigned ? i >= 0 && i <= (int64_t)UINT32_MAX : i >= INT32_MIN && i <= INT32_MAX) {
            return (uint32_t)i;
        }
    }
    return sem_fast_slow_fp_to_int(cpu, dbl, x, fbits, rounding, bits, is_unsigned);
}

/* A 64-bit unsigned integer as a double or a single, rounded once as MXCSR says: below 2^63 as a
   signed one (CVTSI2SD), above it halved with the dropped bit kept as a sticky bit, converted and
   doubled (exact). Clang's own sequence for a double subtracts magic numbers and gives -0 for 0
   when rounding downwards. */
static inline double sem_fast_u64_to_f64(uint64_t value) {
    if ((int64_t)value >= 0) {
        return (double)(int64_t)value;
    }
    const double half = (double)(int64_t)((value >> 1) | (value & 1));
    return half + half;
}
static inline float sem_fast_u64_to_f32(uint64_t value) {
    if ((int64_t)value >= 0) {
        return (float)(int64_t)value;
    }
    const float half = (float)(int64_t)((value >> 1) | (value & 1));
    return half + half;
}

/* SCVTF, UCVTF (scalar): sem_int_to_fp without FENV_ACCESS, so that it inlines; each conversion is
   one CVTSI2SD / CVTSI2SS (32-bit values widened first), rounding as MXCSR says, and the scaling by
   2^-fbits is exact (the result is never tiny). */
static inline uint64_t sem_fast_int_to_fp(bool dbl, uint64_t value, unsigned bits, bool is_unsigned, unsigned fbits) {
    const int64_t wide =
        bits == 32 ? (is_unsigned ? (int64_t)(uint32_t)value : (int64_t)(int32_t)(uint32_t)value) : (int64_t)value;
    const bool unsigned64 = is_unsigned && bits == 64;
    if (dbl) {
        const double r = unsigned64 ? sem_fast_u64_to_f64(value) : (double)wide;
        return sem_f64_bits(fbits == 0 ? r : r * sem_f64((uint64_t)(1023 - fbits) << 52));
    }
    const float r = unsigned64 ? sem_fast_u64_to_f32(value) : (float)wide;
    return sem_f32_bits(fbits == 0 ? r : r * sem_f32((uint32_t)(127 - fbits) << 23));
}

/* ---- AdvSIMD FP: four single or two double lanes in a 128-bit register ---- */

/* The lanes as Clang vectors (bit patterns too). A form works on `lanes` of them (2S: two of four;
   the scalar forms: one); the others may hold anything, so the checks look at the active lanes
   alone and the result for Vd has the rest cleared. */
typedef int32_t SemI32x4 __attribute__((vector_size(16)));
typedef int64_t SemI64x2 __attribute__((vector_size(16)));

static inline __m128 sem_fast_ps(SemVec v) { return (__m128)_mm_loadu_si128((const __m128i*)v.b); }
static inline __m128d sem_fast_pd(SemVec v) { return (__m128d)_mm_loadu_si128((const __m128i*)v.b); }
/* The first `bytes` of `r` for Vd, the rest clear. */
static inline SemVec sem_fast_result(__m128i r, unsigned bytes) {
    SemVec v;
    _mm_storeu_si128((__m128i*)v.b, r);
    for (unsigned i = bytes; i < 16; ++i) {
        v.b[i] = 0;
    }
    return v;
}

/* The lanes whose result ARM may not give (bit i for lane i): a NaN, or with FZ the smallest
   normal (see sem_fast_ok). */
static inline unsigned sem_fast_bad_ps(bool fz, __m128 r) {
    unsigned bad = (unsigned)_mm_movemask_ps((__m128)(r != r));
    if (fz) {
        bad |= (unsigned)_mm_movemask_ps((__m128)(((SemI32x4)r & 0x7FFFFFFF) == 0x00800000));
    }
    return bad;
}
static inline unsigned sem_fast_bad_pd(bool fz, __m128d r) {
    unsigned bad = (unsigned)_mm_movemask_pd((__m128d)(r != r));
    if (fz) {
        bad |= (unsigned)_mm_movemask_pd((__m128d)(((SemI64x2)r & 0x7FFFFFFFFFFFFFFF) == 0x0010000000000000));
    }
    return bad;
}

/* Denormal lanes as zeros of their sign, as FZ reads them, for the operations whose result is not
   computed: FMAX and FMIN return an operand, which DAZ leaves as it was, and Clang may turn a
   compare into a test of the bits, as if denormals were not flushed. */
static inline __m128 sem_fast_flush_ps(__m128 x) {
    const SemI32x4 bits = (SemI32x4)x;
    const SemI32x4 denormal = (bits & 0x7F800000) == 0;
    return (__m128)((denormal & (bits & (int32_t)0x80000000)) | (~denormal & bits));
}
static inline __m128d sem_fast_flush_pd(__m128d x) {
    const SemI64x2 bits = (SemI64x2)x;
    const SemI64x2 denormal = (bits & 0x7FF0000000000000) == 0;
    return (__m128d)((denormal & (bits & INT64_MIN)) | (~denormal & bits));
}

static inline bool sem_fast_selects_or_compares(unsigned op) {
    return op == SEM_VF_MAX || op == SEM_VF_MIN || op == SEM_VF_MAXNM || op == SEM_VF_MINNM || op == SEM_VF_CMEQ ||
           op == SEM_VF_CMGE || op == SEM_VF_CMGT || op == SEM_VF_ACGE || op == SEM_VF_ACGT;
}

/* One of the FP three-same operations on the lanes of x and y (acc: Vd, for FMLA and FMLS), into
   *r, with the lanes it may have got wrong in *bad; false for the ones with no fast path (FMULX,
   FRECPS, FRSQRTS, and the fused ones without FMA3). FMAX and FMIN select an operand as x86 does
   (the second one unless the first is greater, or less) in both orders: a NaN or zeros of both
   signs make the two differ. The compares give ARM's masks: false for a NaN; with FZ their
   operands are flushed first, as for FMAX. */
static inline bool sem_fast_fp3_ps(unsigned op, bool fz, __m128 x, __m128 y, __m128 acc, __m128* r, unsigned* bad) {
    const SemI32x4 sign = {INT32_MIN, INT32_MIN, INT32_MIN, INT32_MIN};
    if (fz && sem_fast_selects_or_compares(op)) {
        x = sem_fast_flush_ps(x);
        y = sem_fast_flush_ps(y);
    }
    switch (op) {
        case SEM_VF_ADD:
            *r = x + y;
            break;
        case SEM_VF_SUB:
            *r = x - y;
            break;
        case SEM_VF_MUL:
            *r = x * y;
            break;
        case SEM_VF_DIV:
            *r = x / y;
            break;
#if defined(__FMA__)
        case SEM_VF_MLA:
            *r = _mm_fmadd_ps(x, y, acc);
            break;
        case SEM_VF_MLS:
            *r = _mm_fnmadd_ps(x, y, acc);
            break;
#endif
        case SEM_VF_ABD: {
            const __m128 difference = x - y;
            *r = (__m128)((SemI32x4)difference & ~sign);
            *bad = sem_fast_bad_ps(fz, *r) | sem_fast_bad_ps(false, difference);
            return true;
        }
        case SEM_VF_MAX:
        case SEM_VF_MIN:
        case SEM_VF_MAXNM:
        case SEM_VF_MINNM: {
            const bool max = op == SEM_VF_MAX || op == SEM_VF_MAXNM;
            const SemI32x4 first = max ? x > y : x < y;
            const SemI32x4 second = max ? y > x : y < x;
            const SemI32x4 xy = (first & (SemI32x4)x) | (~first & (SemI32x4)y);
            const SemI32x4 yx = (second & (SemI32x4)y) | (~second & (SemI32x4)x);
            *r = (__m128)xy;
            *bad = (unsigned)_mm_movemask_ps((__m128)(xy != yx)) | sem_fast_bad_ps(false, *r);
            return true;
        }
        case SEM_VF_CMEQ:
            *r = (__m128)(x == y);
            *bad = 0;
            return true;
        case SEM_VF_CMGE:
            *r = (__m128)(x >= y);
            *bad = 0;
            return true;
        case SEM_VF_CMGT:
            *r = (__m128)(x > y);
            *bad = 0;
            return true;
        case SEM_VF_ACGE:
        case SEM_VF_ACGT: {
            const __m128 ax = (__m128)((SemI32x4)x & ~sign);
            const __m128 ay = (__m128)((SemI32x4)y & ~sign);
            *r = (__m128)(op == SEM_VF_ACGE ? ax >= ay : ax > ay);
            *bad = 0;
            return true;
        }
        default:
            return false;
    }
    *bad = sem_fast_bad_ps(fz, *r);
    return true;
}

static inline bool sem_fast_fp3_pd(unsigned op, bool fz, __m128d x, __m128d y, __m128d acc, __m128d* r, unsigned* bad) {
    const SemI64x2 sign = {INT64_MIN, INT64_MIN};
    if (fz && sem_fast_selects_or_compares(op)) {
        x = sem_fast_flush_pd(x);
        y = sem_fast_flush_pd(y);
    }
    switch (op) {
        case SEM_VF_ADD:
            *r = x + y;
            break;
        case SEM_VF_SUB:
            *r = x - y;
            break;
        case SEM_VF_MUL:
            *r = x * y;
            break;
        case SEM_VF_DIV:
            *r = x / y;
            break;
#if defined(__FMA__)
        case SEM_VF_MLA:
            *r = _mm_fmadd_pd(x, y, acc);
            break;
        case SEM_VF_MLS:
            *r = _mm_fnmadd_pd(x, y, acc);
            break;
#endif
        case SEM_VF_ABD: {
            const __m128d difference = x - y;
            *r = (__m128d)((SemI64x2)difference & ~sign);
            *bad = sem_fast_bad_pd(fz, *r) | sem_fast_bad_pd(false, difference);
            return true;
        }
        case SEM_VF_MAX:
        case SEM_VF_MIN:
        case SEM_VF_MAXNM:
        case SEM_VF_MINNM: {
            const bool max = op == SEM_VF_MAX || op == SEM_VF_MAXNM;
            const SemI64x2 first = max ? x > y : x < y;
            const SemI64x2 second = max ? y > x : y < x;
            const SemI64x2 xy = (first & (SemI64x2)x) | (~first & (SemI64x2)y);
            const SemI64x2 yx = (second & (SemI64x2)y) | (~second & (SemI64x2)x);
            *r = (__m128d)xy;
            *bad = (unsigned)_mm_movemask_pd((__m128d)(xy != yx)) | sem_fast_bad_pd(false, *r);
            return true;
        }
        case SEM_VF_CMEQ:
            *r = (__m128d)(x == y);
            *bad = 0;
            return true;
        case SEM_VF_CMGE:
            *r = (__m128d)(x >= y);
            *bad = 0;
            return true;
        case SEM_VF_CMGT:
            *r = (__m128d)(x > y);
            *bad = 0;
            return true;
        case SEM_VF_ACGE:
        case SEM_VF_ACGT: {
            const __m128d ax = (__m128d)((SemI64x2)x & ~sign);
            const __m128d ay = (__m128d)((SemI64x2)y & ~sign);
            *r = (__m128d)(op == SEM_VF_ACGE ? ax >= ay : ax > ay);
            *bad = 0;
            return true;
        }
        default:
            return false;
    }
    *bad = sem_fast_bad_pd(fz, *r);
    return true;
}

/* The FP three-same forms: true with Vd's value in *out when the host's lanes are ARM's. The
   pairwise ones (FADDP, FMAXP, ...) take the even lanes of b:a against the odd ones. */
static inline bool sem_fast_try_simd_fp3(const BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool pairwise, bool dbl,
                                         SemVec a, SemVec b, SemVec acc, SemVec* out) {
    const unsigned esize = dbl ? 8 : 4;
    const unsigned lanes = scalar ? 1 : (q ? 16 : 8) / esize;
    const unsigned active = (1u << lanes) - 1;
    const bool fz = (cpu->fpcr & SEM_FPCR_FZ) != 0;
    unsigned bad = 0;
    if (dbl) {
        __m128d x = sem_fast_pd(a);
        __m128d y = sem_fast_pd(b);
        if (pairwise) {
            const __m128d even = __builtin_shufflevector(x, y, 0, 2);
            y = __builtin_shufflevector(x, y, 1, 3);
            x = even;
        }
        __m128d r;
        if (!sem_fast_fp3_pd(op, fz, x, y, sem_fast_pd(acc), &r, &bad) || (bad & active) != 0) {
            return false;
        }
        *out = sem_fast_result((__m128i)r, lanes * esize);
        return true;
    }
    __m128 x = sem_fast_ps(a);
    __m128 y = sem_fast_ps(b);
    if (pairwise) {  // 4S: a0 a2 b0 b2 against a1 a3 b1 b3; 2S: a0 b0 against a1 b1
        const __m128 even = q ? __builtin_shufflevector(x, y, 0, 2, 4, 6) : __builtin_shufflevector(x, y, 0, 4, 2, 6);
        y = q ? __builtin_shufflevector(x, y, 1, 3, 5, 7) : __builtin_shufflevector(x, y, 1, 5, 3, 7);
        x = even;
    }
    __m128 r;
    if (!sem_fast_fp3_ps(op, fz, x, y, sem_fast_ps(acc), &r, &bad) || (bad & active) != 0) {
        return false;
    }
    *out = sem_fast_result((__m128i)r, lanes * esize);
    return true;
}

static inline SemVec sem_fast_simd_fp3(BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool pairwise, bool dbl,
                                       SemVec a, SemVec b, SemVec acc) {
    SemVec out;
    if (sem_fast_try_simd_fp3(cpu, op, q, scalar, pairwise, dbl, a, b, acc, &out)) {
        return out;
    }
    return sem_fast_slow_simd_fp3(cpu, op, q, scalar, pairwise, dbl, a, b, acc);
}

/* FADDP (scalar): the two lanes added. The other reductions (FMAXP, FMAXV, ...) are only the slow
   path. */
static inline SemVec sem_fast_simd_fp_reduce(BiwaCpu* cpu, unsigned op, bool dbl, unsigned lanes, SemVec a) {
    if (op == SEM_VF_ADD && lanes == 2) {
        const uint64_t sum = sem_fast_fp_binary(cpu, dbl, SEM_FP_ADD, dbl ? sem_lane(&a, 0, 8) : sem_lane(&a, 0, 4),
                                                dbl ? sem_lane(&a, 1, 8) : sem_lane(&a, 1, 4));
        return sem_from_scalar(sum, dbl ? 8 : 4);
    }
    return sem_fast_slow_simd_fp_reduce(cpu, op, dbl, lanes, a);
}

/* ROUNDPS / ROUNDPD for ARM's rounding (not ties away), or FPCR's with the inexact flag (FRINTX). */
static inline __m128 sem_fast_round_ps(__m128 x, unsigned rounding, bool exact) {
    if (exact) {
        return _mm_round_ps(x, _MM_FROUND_CUR_DIRECTION);
    }
    switch (rounding) {
        case SEM_ROUND_UP:
            return _mm_round_ps(x, _MM_FROUND_TO_POS_INF | _MM_FROUND_NO_EXC);
        case SEM_ROUND_DOWN:
            return _mm_round_ps(x, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);
        case SEM_ROUND_ZERO:
            return _mm_round_ps(x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
        default:
            return _mm_round_ps(x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    }
}
static inline __m128d sem_fast_round_pd(__m128d x, unsigned rounding, bool exact) {
    if (exact) {
        return _mm_round_pd(x, _MM_FROUND_CUR_DIRECTION);
    }
    switch (rounding) {
        case SEM_ROUND_UP:
            return _mm_round_pd(x, _MM_FROUND_TO_POS_INF | _MM_FROUND_NO_EXC);
        case SEM_ROUND_DOWN:
            return _mm_round_pd(x, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);
        case SEM_ROUND_ZERO:
            return _mm_round_pd(x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
        default:
            return _mm_round_pd(x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
    }
}

/* The FP two-register forms: true with Vd's value in *out when the host's lanes are ARM's. FABS,
   FNEG and the compares with zero always are; FSQRT, FRINT* but FRINTA, and the conversions
   between single precision and 32-bit signed integers have checks; the scalar conversions use the
   scalar fast path; the estimates, FRINTA, FCVTA*, and the other conversions have none. */
static inline bool sem_fast_try_simd_fp1(BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool dbl, SemVec a,
                                         unsigned rounding, bool is_unsigned, unsigned fbits, bool exact, SemVec* out) {
    const unsigned esize = dbl ? 8 : 4;
    const unsigned lanes = scalar ? 1 : (q ? 16 : 8) / esize;
    const unsigned active = (1u << lanes) - 1;
    const bool fz = (cpu->fpcr & SEM_FPCR_FZ) != 0;
    if (scalar && (op == SEM_VF1_TO_INT || op == SEM_VF1_FROM_INT)) {
        const uint64_t x = sem_lane(&a, 0, esize);
        *out = sem_from_scalar(op == SEM_VF1_TO_INT
                                   ? sem_fast_fp_to_int(cpu, dbl, x, fbits, rounding, dbl ? 64 : 32, is_unsigned)
                                   : sem_fast_int_to_fp(dbl, x, dbl ? 64 : 32, is_unsigned, fbits),
                               esize);
        return true;
    }
    if (op == SEM_VF1_ABS || op == SEM_VF1_NEG) {  // the sign bit, NaNs included
        const int64_t sign_bits = dbl ? INT64_MIN : (int64_t)0x8000000080000000;
        const SemI64x2 sign = {sign_bits, sign_bits};
        __m128d bits = sem_fast_pd(a);
        bits = (__m128d)(op == SEM_VF1_ABS ? (SemI64x2)bits & ~sign : (SemI64x2)bits ^ sign);
        *out = sem_fast_result((__m128i)bits, lanes * esize);
        return true;
    }
    const bool compares =
        op == SEM_VF1_CMGT0 || op == SEM_VF1_CMGE0 || op == SEM_VF1_CMEQ0 || op == SEM_VF1_CMLE0 || op == SEM_VF1_CMLT0;
    if (dbl) {
        const __m128d x = fz && compares ? sem_fast_flush_pd(sem_fast_pd(a)) : sem_fast_pd(a);
        const __m128d zero = {0, 0};
        __m128d r;
        unsigned bad = 0;
        switch (op) {
            case SEM_VF1_SQRT:
                r = _mm_sqrt_pd(x);
                bad = sem_fast_bad_pd(fz, r);
                break;
            case SEM_VF1_ROUND:
                if (rounding == SEM_ROUND_AWAY) {
                    return false;
                }
                r = sem_fast_round_pd(x, rounding, exact);
                bad = sem_fast_bad_pd(false, r);
                break;
            case SEM_VF1_CMGT0:
                r = (__m128d)(x > zero);
                break;
            case SEM_VF1_CMGE0:
                r = (__m128d)(x >= zero);
                break;
            case SEM_VF1_CMEQ0:
                r = (__m128d)(x == zero);
                break;
            case SEM_VF1_CMLE0:
                r = (__m128d)(x <= zero);
                break;
            case SEM_VF1_CMLT0:
                r = (__m128d)(x < zero);
                break;
            default:
                return false;
        }
        if ((bad & active) != 0) {
            return false;
        }
        *out = sem_fast_result((__m128i)r, lanes * esize);
        return true;
    }
    __m128 x = fz && compares ? sem_fast_flush_ps(sem_fast_ps(a)) : sem_fast_ps(a);
    const __m128 zero = {0, 0, 0, 0};
    __m128 r;
    unsigned bad = 0;
    switch (op) {
        case SEM_VF1_SQRT:
            r = _mm_sqrt_ps(x);
            bad = sem_fast_bad_ps(fz, r);
            break;
        case SEM_VF1_ROUND:
            if (rounding == SEM_ROUND_AWAY) {
                return false;
            }
            r = sem_fast_round_ps(x, rounding, exact);
            bad = sem_fast_bad_ps(false, r);
            break;
        case SEM_VF1_TO_INT: {  // FCVT[NPMZ]S to 32 bits: CVTTPS2DQ gives INT32_MIN for a NaN or an overflow
            if (is_unsigned || rounding == SEM_ROUND_AWAY) {
                return false;
            }
            if (fbits != 0) {
                x *= sem_f32((uint32_t)(127 + fbits) << 23);
            }
            const SemI32x4 i =
                (SemI32x4)_mm_cvttps_epi32(rounding == SEM_ROUND_ZERO ? x : sem_fast_round_ps(x, rounding, false));
            r = (__m128)i;
            bad = (unsigned)_mm_movemask_ps((__m128)(i == INT32_MIN));
            break;
        }
        case SEM_VF1_FROM_INT:  // SCVTF from 32 bits: CVTDQ2PS rounds as MXCSR says, the scaling is exact
            if (is_unsigned) {
                return false;
            }
            r = _mm_cvtepi32_ps((__m128i)x);
            if (fbits != 0) {
                r *= sem_f32((uint32_t)(127 - fbits) << 23);
            }
            break;
        case SEM_VF1_CMGT0:
            r = (__m128)(x > zero);
            break;
        case SEM_VF1_CMGE0:
            r = (__m128)(x >= zero);
            break;
        case SEM_VF1_CMEQ0:
            r = (__m128)(x == zero);
            break;
        case SEM_VF1_CMLE0:
            r = (__m128)(x <= zero);
            break;
        case SEM_VF1_CMLT0:
            r = (__m128)(x < zero);
            break;
        default:
            return false;
    }
    if ((bad & active) != 0) {
        return false;
    }
    *out = sem_fast_result((__m128i)r, lanes * esize);
    return true;
}

static inline SemVec sem_fast_simd_fp1(BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool dbl, SemVec a,
                                       unsigned rounding, bool is_unsigned, unsigned fbits, bool exact) {
    SemVec out;
    if (sem_fast_try_simd_fp1(cpu, op, q, scalar, dbl, a, rounding, is_unsigned, fbits, exact, &out)) {
        return out;
    }
    return sem_fast_slow_simd_fp1(cpu, op, q, scalar, dbl, a, rounding, is_unsigned, fbits, exact);
}

/* FCVTL / FCVTL2 from single precision: CVTPS2PD of the low or upper two lanes, exact (NaNs to the
   exact core); from half precision only the slow path. */
static inline SemVec sem_fast_simd_fcvtl(BiwaCpu* cpu, bool q, bool dbl, SemVec a) {
    if (dbl) {
        const __m128 x = sem_fast_ps(a);
        const __m128d r = _mm_cvtps_pd(q ? __builtin_shufflevector(x, x, 2, 3, 2, 3) : x);
        if ((sem_fast_bad_pd(false, r) & 3) == 0) {
            return sem_fast_result((__m128i)r, 16);
        }
    }
    return sem_fast_slow_simd_fcvtl(cpu, q, dbl, a);
}

/* FCVTN / FCVTN2 from double precision: CVTPD2PS, with the checks of arithmetic, into the low half
   or (q) the upper half keeping the low one; to half precision and FCVTXN only the slow path. */
static inline SemVec sem_fast_simd_fcvtn(BiwaCpu* cpu, bool q, bool scalar, bool dbl, bool odd, SemVec a, SemVec old) {
    if (dbl && !odd && !scalar) {
        const __m128 r = _mm_cvtpd_ps(sem_fast_pd(a));
        if ((sem_fast_bad_ps((cpu->fpcr & SEM_FPCR_FZ) != 0, r) & 3) == 0) {
            SemVec out = q ? old : sem_vzero();
            _mm_storel_epi64((__m128i*)(out.b + (q ? 8 : 0)), (__m128i)r);
            return out;
        }
    }
    return sem_fast_slow_simd_fcvtn(cpu, q, scalar, dbl, odd, a, old);
}

#else /* no SSE: the exact cores, out of line */

static inline bool sem_fast_try_simd_fp3(const BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool pairwise, bool dbl,
                                         SemVec a, SemVec b, SemVec acc, SemVec* out) {
    (void)cpu, (void)op, (void)q, (void)scalar, (void)pairwise, (void)dbl, (void)a, (void)b, (void)acc, (void)out;
    return false;
}
static inline bool sem_fast_try_simd_fp1(BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool dbl, SemVec a,
                                         unsigned rounding, bool is_unsigned, unsigned fbits, bool exact, SemVec* out) {
    (void)cpu, (void)op, (void)q, (void)scalar, (void)dbl, (void)a, (void)rounding, (void)is_unsigned, (void)fbits,
        (void)exact, (void)out;
    return false;
}

static inline void sem_fast_fp_enter(const BiwaCpu* cpu) { sem_fp_enter(cpu); }
static inline void sem_fast_set_fpcr(BiwaCpu* cpu, uint64_t value) { sem_set_fpcr(cpu, value); }
static inline uint64_t sem_fast_fp_binary(BiwaCpu* cpu, bool dbl, unsigned op, uint64_t a, uint64_t b) {
    return sem_fast_slow_fp_binary(cpu, dbl, op, a, b);
}
static inline uint64_t sem_fast_fp_sqrt(BiwaCpu* cpu, bool dbl, uint64_t a) {
    return sem_fast_slow_fp_sqrt(cpu, dbl, a);
}
static inline uint64_t sem_fast_fp_muladd(BiwaCpu* cpu, bool dbl, uint64_t addend, uint64_t a, uint64_t b) {
    return sem_fast_slow_fp_muladd(cpu, dbl, addend, a, b);
}
static inline uint64_t sem_fast_fp_convert(BiwaCpu* cpu, bool from_dbl, uint64_t x) {
    return sem_fast_slow_fp_convert(cpu, from_dbl, x);
}
static inline uint64_t sem_fast_fp_round_int(BiwaCpu* cpu, bool dbl, uint64_t x, unsigned rounding, bool exact) {
    return sem_fast_slow_fp_round_int(cpu, dbl, x, rounding, exact);
}
static inline uint64_t sem_fast_fp_to_int(BiwaCpu* cpu, bool dbl, uint64_t x, unsigned fbits, unsigned rounding,
                                          unsigned bits, bool is_unsigned) {
    return sem_fast_slow_fp_to_int(cpu, dbl, x, fbits, rounding, bits, is_unsigned);
}
static inline uint64_t sem_fast_int_to_fp(bool dbl, uint64_t value, unsigned bits, bool is_unsigned, unsigned fbits) {
    return sem_int_to_fp(dbl, value, bits, is_unsigned, fbits);
}
static inline SemVec sem_fast_simd_fp3(BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool pairwise, bool dbl,
                                       SemVec a, SemVec b, SemVec acc) {
    return sem_fast_slow_simd_fp3(cpu, op, q, scalar, pairwise, dbl, a, b, acc);
}
static inline SemVec sem_fast_simd_fp_reduce(BiwaCpu* cpu, unsigned op, bool dbl, unsigned lanes, SemVec a) {
    return sem_fast_slow_simd_fp_reduce(cpu, op, dbl, lanes, a);
}
static inline SemVec sem_fast_simd_fp1(BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool dbl, SemVec a,
                                       unsigned rounding, bool is_unsigned, unsigned fbits, bool exact) {
    return sem_fast_slow_simd_fp1(cpu, op, q, scalar, dbl, a, rounding, is_unsigned, fbits, exact);
}
static inline SemVec sem_fast_simd_fcvtl(BiwaCpu* cpu, bool q, bool dbl, SemVec a) {
    return sem_fast_slow_simd_fcvtl(cpu, q, dbl, a);
}
static inline SemVec sem_fast_simd_fcvtn(BiwaCpu* cpu, bool q, bool scalar, bool dbl, bool odd, SemVec a, SemVec old) {
    return sem_fast_slow_simd_fcvtn(cpu, q, scalar, dbl, odd, a, old);
}

#endif

#ifdef __cplusplus
}
#pragma clang diagnostic pop
#endif

#endif /* BIWA_A64_FAST_H */
