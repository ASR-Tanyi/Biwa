/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Biwa contributors */

/* The instructions a64_lowered_gen writes as C (lowered_cases.c, built with the flags of lifted
   code) for the differential test. */

#ifndef BIWA_TESTS_A64_LOWERED_CASES_H
#define BIWA_TESTS_A64_LOWERED_CASES_H

#include <stdint.h>

#include "biwa/a64/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What a case's function returns: the instruction completed (pc set), or it stopped. */
enum {
    BIWA_CASE_OK = 0,
    BIWA_CASE_ALIGNMENT_FAULT = 1, /* pc unchanged */
    BIWA_CASE_SUPERVISOR_CALL = 2, /* pc past the SVC */
    BIWA_CASE_BREAKPOINT = 3,      /* pc unchanged */
};

/* The guest memory the cases expect: literal loads and pc-relative values are constants in their
   C, so the code lives at a fixed address. */
#define BIWA_CASE_MEMORY 0x60000000ull
#define BIWA_CASE_MEMORY_SIZE 0x400000ull

typedef struct BiwaLoweredCase {
    uint32_t word;
    uint64_t pc;
    int (*run)(BiwaCpu* c);
} BiwaLoweredCase;

extern const BiwaLoweredCase biwa_lowered_cases[];
extern const unsigned biwa_lowered_case_count;

/* A sequence of instructions that touch only registers and the FP control registers, written as
   one function the way a block is: from `pc`, each after the one before. */
#define BIWA_SEQUENCE_LENGTH 12

typedef struct BiwaLoweredSequence {
    uint32_t words[BIWA_SEQUENCE_LENGTH];
    uint64_t pc;
    int (*run)(BiwaCpu* c);
} BiwaLoweredSequence;

extern const BiwaLoweredSequence biwa_lowered_sequences[];
extern const unsigned biwa_lowered_sequence_count;

/* The same with the FP fast path (a64_fast.h), for the cases it changes, and sequences without
   MRS FPSR: their values must match the interpreter's, FPSR's flags are best effort. */
extern const BiwaLoweredCase biwa_lowered_fast_cases[];
extern const unsigned biwa_lowered_fast_case_count;
extern const BiwaLoweredSequence biwa_lowered_fast_sequences[];
extern const unsigned biwa_lowered_fast_sequence_count;

/* With the registers in C locals (phase 2): every case (exact, in two halves), and both kinds of
   sequences. */
extern const BiwaLoweredCase biwa_lowered_local_cases[];
extern const unsigned biwa_lowered_local_case_count;
extern const BiwaLoweredCase biwa_lowered_local_cases_2[];
extern const unsigned biwa_lowered_local_case_count_2;
extern const BiwaLoweredSequence biwa_lowered_local_sequences[];
extern const unsigned biwa_lowered_local_sequence_count;
extern const BiwaLoweredSequence biwa_lowered_local_fast_sequences[];
extern const unsigned biwa_lowered_local_fast_sequence_count;

#ifdef __cplusplus
}
#endif

#endif /* BIWA_TESTS_A64_LOWERED_CASES_H */
