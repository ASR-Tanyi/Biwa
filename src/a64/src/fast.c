/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Biwa contributors */

/* The FP fast path's slow paths (biwa/a64/a64_fast.h): each exact core, out of line and compiled
   once; on x86 with MXCSR's DAZ and FTZ off around it, the state the exact cores are verified in. */

#include "biwa/a64/a64_fast.h"

#if defined(__x86_64__)

/* DAZ and FTZ off (they are on only with FPCR.FZ), then back on; the flags raised meanwhile stay. */
static unsigned sem_fast_exact_begin(void) {
    const unsigned csr = _mm_getcsr();
    if ((csr & (SEM_MXCSR_DAZ | SEM_MXCSR_FTZ)) != 0) {
        _mm_setcsr(csr & ~(SEM_MXCSR_DAZ | SEM_MXCSR_FTZ));
    }
    return csr;
}

static void sem_fast_exact_end(unsigned csr) {
    if ((csr & (SEM_MXCSR_DAZ | SEM_MXCSR_FTZ)) != 0) {
        _mm_setcsr(_mm_getcsr() | (csr & (SEM_MXCSR_DAZ | SEM_MXCSR_FTZ)));
    }
}

#define SEM_FAST_DEFINE_SLOW(type, name, params, args) \
    type sem_fast_slow_##name params {                 \
        const unsigned csr = sem_fast_exact_begin();   \
        const type r = sem_##name args;                \
        sem_fast_exact_end(csr);                       \
        return r;                                      \
    }
SEM_FAST_SLOW_CORES(SEM_FAST_DEFINE_SLOW)

#else

#define SEM_FAST_DEFINE_SLOW(type, name, params, args) \
    type sem_fast_slow_##name params { return sem_##name args; }
SEM_FAST_SLOW_CORES(SEM_FAST_DEFINE_SLOW)

#endif
