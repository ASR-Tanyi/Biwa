/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Biwa contributors */

/* The a64 library's side of biwa/a64/lifted.h. */

#include "biwa/a64/lifted.h"

#include "biwa/a64/a64_fast.h"

#ifdef BIWA_GUEST_OFFSET
uint64_t biwa_guest_offset = 0;
#endif

void biwa_write_fpcr(BiwaCpu* BIWA_RESTRICT c, uint64_t value) { sem_set_fpcr(c, value); }

void biwa_write_fpcr_fast(BiwaCpu* BIWA_RESTRICT c, uint64_t value) { sem_fast_set_fpcr(c, value); }
