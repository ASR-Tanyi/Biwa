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

/* The slow paths, sem_fast_slow_X for each core here: the exact core with DAZ and FTZ off around it
   (the flags it raises stay), out of line in fast.c, compiled once and never inlined into lifted
   code. X(type, name, parameters, arguments). */
#define SEM_FAST_SLOW_CORES(X)                                                                                    \
    X(uint64_t, fp_binary, (BiwaCpu * cpu, bool dbl, unsigned op, uint64_t a, uint64_t b), (cpu, dbl, op, a, b))  \
    X(uint64_t, fp_sqrt, (BiwaCpu * cpu, bool dbl, uint64_t a), (cpu, dbl, a))                                    \
    X(uint64_t, fp_muladd, (BiwaCpu * cpu, bool dbl, uint64_t addend, uint64_t a, uint64_t b),                    \
      (cpu, dbl, addend, a, b))                                                                                   \
    X(uint64_t, fp_convert, (BiwaCpu * cpu, bool from_dbl, uint64_t x), (cpu, from_dbl, x))                       \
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

/* The cores with only a slow path for now. */
static inline uint64_t sem_fast_fp_convert(BiwaCpu* cpu, bool from_dbl, uint64_t x) {
    return sem_fast_slow_fp_convert(cpu, from_dbl, x);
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

#else /* no SSE: the exact cores */

static inline void sem_fast_fp_enter(const BiwaCpu* cpu) { sem_fp_enter(cpu); }
static inline void sem_fast_set_fpcr(BiwaCpu* cpu, uint64_t value) { sem_set_fpcr(cpu, value); }
static inline uint64_t sem_fast_fp_binary(BiwaCpu* cpu, bool dbl, unsigned op, uint64_t a, uint64_t b) {
    return sem_fp_binary(cpu, dbl, op, a, b);
}
static inline uint64_t sem_fast_fp_sqrt(BiwaCpu* cpu, bool dbl, uint64_t a) { return sem_fp_sqrt(cpu, dbl, a); }
static inline uint64_t sem_fast_fp_muladd(BiwaCpu* cpu, bool dbl, uint64_t addend, uint64_t a, uint64_t b) {
    return sem_fp_muladd(cpu, dbl, addend, a, b);
}
static inline uint64_t sem_fast_fp_convert(BiwaCpu* cpu, bool from_dbl, uint64_t x) {
    return sem_fp_convert(cpu, from_dbl, x);
}
static inline SemVec sem_fast_simd_fp3(BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool pairwise, bool dbl,
                                       SemVec a, SemVec b, SemVec acc) {
    return sem_simd_fp3(cpu, op, q, scalar, pairwise, dbl, a, b, acc);
}
static inline SemVec sem_fast_simd_fp_reduce(BiwaCpu* cpu, unsigned op, bool dbl, unsigned lanes, SemVec a) {
    return sem_simd_fp_reduce(cpu, op, dbl, lanes, a);
}
static inline SemVec sem_fast_simd_fp1(BiwaCpu* cpu, unsigned op, bool q, bool scalar, bool dbl, SemVec a,
                                       unsigned rounding, bool is_unsigned, unsigned fbits, bool exact) {
    return sem_simd_fp1(cpu, op, q, scalar, dbl, a, rounding, is_unsigned, fbits, exact);
}
static inline SemVec sem_fast_simd_fcvtl(BiwaCpu* cpu, bool q, bool dbl, SemVec a) {
    return sem_simd_fcvtl(cpu, q, dbl, a);
}
static inline SemVec sem_fast_simd_fcvtn(BiwaCpu* cpu, bool q, bool scalar, bool dbl, bool odd, SemVec a, SemVec old) {
    return sem_simd_fcvtn(cpu, q, scalar, dbl, odd, a, old);
}

#endif

#ifdef __cplusplus
}
#pragma clang diagnostic pop
#endif

#endif /* BIWA_A64_FAST_H */
