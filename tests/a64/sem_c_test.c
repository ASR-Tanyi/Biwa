/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Biwa contributors */

/* biwa/a64/a64_sem.h and a64_fast.h compiled as C17, the way generated code uses them. */

#include "biwa/a64/a64_fast.h"

int biwa_test_sem_in_c(void);

/* 0 when a few semantics give the expected results in C. */
int biwa_test_sem_in_c(void) {
    if (sem_addsub(true, false, 5, 7) != 12 || sem_addsub_flags(false, true, 1, 2) != SEM_FLAG_N) {
        return 1;
    }
    uint64_t wmask = 0;
    uint64_t tmask = 0;
    if (!sem_decode_bit_masks(1, 7, 0, true, 64, &wmask, &tmask) || wmask != 0xFF) {
        return 2;
    }
    if (sem_movk(false, 0xFFFFFFFFFFFFFFFFu, 16, 0x1234) != 0x1234FFFFu) {
        return 3;
    }
    return 0;
}
