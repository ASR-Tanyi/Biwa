/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 Biwa contributors */

/* What lifted code calls and the runtime provides (docs/design/04-cpu-recompiler.md, "Generated
   C"). Every lifted function, port takeover and rt_jump has one signature, so that a tail call
   between any two of them can be a musttail call: `ret` is the guest address the function returns
   to, passed on unchanged through tail calls. Plain C17. */

#ifndef BIWA_A64_LIFTED_H
#define BIWA_A64_LIFTED_H

#include <stdint.h>

#include "biwa/a64/cpu.h"

#ifdef __cplusplus
extern "C" {
#define BIWA_RESTRICT __restrict
#else
#define BIWA_RESTRICT restrict
#endif

/* A lifted function or a port's takeover of one. */
typedef void BiwaLifted(BiwaCpu* BIWA_RESTRICT c, uint64_t ret);

/* Lifted functions go into a section of their own, so that a crash report can tell a host pc in
   lifted code and find its guest function (biwa/rt/report.h). COFF sorts `.text$...` sections by
   the name after the '$', between the runtime's markers `$biwa_lifted_a` and `$biwa_lifted_z`; ELF
   linkers give the section __start_ and __stop_ symbols. */
#ifdef _WIN32
#define BIWA_LIFTED_CODE __attribute__((section(".text$biwa_lifted_m")))
#else
#define BIWA_LIFTED_CODE __attribute__((section("biwa_lifted")))
#endif

/* A port's hook: called with `c` (pc set to its address) before the instruction it is on. */
typedef void BiwaHook(BiwaCpu* BIWA_RESTRICT c);

/* The functions by guest address, sorted, for dispatch. */
typedef struct BiwaLiftedFunction {
    uint64_t address;
    BiwaLifted* function;
} BiwaLiftedFunction;

/* A port's hook and the guest address of the instruction it runs before, sorted by address. */
typedef struct BiwaHookEntry {
    uint64_t address;
    BiwaHook* hook;
} BiwaHookEntry;

/* A resume site (a landing pad, or where setjmp returns a second time) and the entry of the lifted
   function it belongs to, sorted by address. */
typedef struct BiwaResumeSite {
    uint64_t address;
    uint64_t function;
} BiwaResumeSite;

/* A module of the game: where it was lifted for, and its build ID. */
typedef struct BiwaModule {
    const char* name;
    uint64_t base;
    uint64_t size; /* whole pages, .bss included, as Horizon's loader counts them */
    uint8_t build_id[0x20];
} BiwaModule;

/* One of the port's patches: instruction words the loader writes over the module's at start, as
   biwa build wrote them before lifting, so the interpreter runs the words the lifted code was made
   from. Sorted by address. */
typedef struct BiwaPatch {
    uint64_t address;
    uint32_t count;
    const uint32_t* words;
} BiwaPatch;

/* A function the modules' symbols name (their defined STT_FUNC dynamic symbols), for reports: its
   address, its size (0: unknown) and its name as the module spells it (mangled), sorted by address. */
typedef struct BiwaSymbol {
    uint64_t address;
    uint64_t size;
    const char* name;
} BiwaSymbol;
/* The game executable's tables (biwa build writes them into gen/functions.c), for the runtime. */
extern const BiwaModule biwa_modules[];
extern const unsigned biwa_modules_count;
extern const BiwaLiftedFunction biwa_functions[];
extern const unsigned biwa_functions_count;
/* Of those, the takeovers: they replace guest code, so they run under --interp too. */
extern const BiwaLiftedFunction biwa_takeovers[];
extern const unsigned biwa_takeovers_count;
extern const BiwaHookEntry biwa_hooks[];
extern const unsigned biwa_hooks_count;
extern const BiwaResumeSite biwa_resume_sites[];
extern const unsigned biwa_resume_sites_count;
extern const BiwaPatch biwa_patches[];
extern const unsigned biwa_patches_count;
extern const int biwa_strict_fp; /* the port's strict_fp: lifted code uses the exact FP model */
extern const BiwaSymbol biwa_symbols[];
extern const unsigned biwa_symbols_count;

/* The tables together, as a game executable's main passes them to the runtime:
   `return biwa_run_game(argc, argv, &(const BiwaGame)BIWA_GAME, "<name>");` (biwa/rt/game.h). */
typedef struct BiwaGame {
    const BiwaModule* modules;
    unsigned modules_count;
    const BiwaLiftedFunction* functions;
    unsigned functions_count;
    const BiwaHookEntry* hooks;
    unsigned hooks_count;
    const BiwaResumeSite* resume_sites;
    unsigned resume_sites_count;
    const BiwaPatch* patches;
    unsigned patches_count;
    int strict_fp;
    const BiwaSymbol* symbols;
    unsigned symbols_count;
    const BiwaLiftedFunction* takeovers;
    unsigned takeovers_count;
} BiwaGame;
#define BIWA_GAME                                                                                             \
    {biwa_modules,     biwa_modules_count, biwa_functions,          biwa_functions_count, biwa_hooks,         \
     biwa_hooks_count, biwa_resume_sites,  biwa_resume_sites_count, biwa_patches,         biwa_patches_count, \
     biwa_strict_fp,   biwa_symbols,       biwa_symbols_count,      biwa_takeovers,       biwa_takeovers_count}

/* The runtime's start of a game (biwa/rt/game.h, RunGame), whose name (UTF-8, or "") its window
   shows: a game executable's main returns it. */
int biwa_run_game(int argc, char** argv, const BiwaGame* game, const char* name);

/* Why lifted code stops: rt_trap's `kind`. */
enum {
    BIWA_TRAP_BREAKPOINT = 1,   /* BRK */
    BIWA_TRAP_UNDEFINED = 2,    /* a word that is not an instruction the A57 runs */
    BIWA_TRAP_ALIGNMENT = 3,    /* an exclusive or ordered access that is not naturally aligned */
    BIWA_TRAP_PC_ALIGNMENT = 4, /* a branch to an address that is not a multiple of 4 (the runtime's) */
};

/* The runtime's side. */

/* The guest code at c->pc, through dispatch: a lifted function, a takeover or the interpreter. */
void rt_jump(BiwaCpu* BIWA_RESTRICT c, uint64_t ret);
/* BLR: the guest code at `target`, returning to `ret` (X30 already holds it). */
void rt_call(BiwaCpu* BIWA_RESTRICT c, uint64_t target, uint64_t ret);
/* A call from a function with resume sites (`owner`, its entry): `function` (a lifted function or
   takeover; null to dispatch to `target`) returning to `ret`, with the guest SP recorded. Returns 0
   when the call returns, or the address of one of owner's resume sites when an unwinder or
   longjmp branches there with that SP: the host frames in between are gone, and the caller goes to
   that site's label (docs/design/04-cpu-recompiler.md, "Leaving functions other than by RET"). */
uint64_t rt_guarded_call(BiwaCpu* BIWA_RESTRICT c, BiwaLifted* function, uint64_t target, uint64_t ret, uint64_t owner);
/* Around host code that guest code calls (a port's takeover or hook; inside the runtime, an SVC):
   rt_host_enter folds the FP flags guest code raised into FPSR and gives host code the host's
   default FP environment (round to nearest, no DAZ or FTZ, no flags), returning the guest's;
   rt_host_leave gives it back, without the flags host code raised. The executable's tables wrap
   every takeover in them (f_takeover_<name>), and lifted code every hook. */
uint32_t rt_host_enter(BiwaCpu* BIWA_RESTRICT c);
void rt_host_leave(BiwaCpu* BIWA_RESTRICT c, uint32_t guest);

/* The two as a scope that also ends when an exception unwinds through it (a guest stop, or a resume
   to a guarded call further out): Clang's cleanup attribute, which generated C, built with
   -fexceptions, runs then too. `BIWA_HOST_FP_SCOPE(c);` at the start of a block. */
typedef struct BiwaHostFpScope {
    BiwaCpu* cpu;
    uint32_t guest;
} BiwaHostFpScope;
static inline void biwa_host_fp_scope_end(BiwaHostFpScope* scope) { rt_host_leave(scope->cpu, scope->guest); }
#define BIWA_HOST_FP_SCOPE(c) \
    BiwaHostFpScope biwa_host_fp_scope __attribute__((cleanup(biwa_host_fp_scope_end))) = {(c), rt_host_enter(c)}
/* SVC #imm, with c->pc past it. */
void rt_svc(BiwaCpu* BIWA_RESTRICT c, uint32_t imm);
/* A guest exception at c->pc (the instruction), of `kind`. The lifted function returns right after,
   in case it returns. */
void rt_trap(BiwaCpu* BIWA_RESTRICT c, unsigned kind);
/* CNTPCT_EL0 / CNTVCT_EL0. */
uint64_t rt_counter(void);

/* The a64 library's side: MSR FPCR out of line, so that no FP operation moves across it, in the
   exact model (strict_fp) or the fast path's (MXCSR's DAZ and FTZ follow FZ too). */
void biwa_write_fpcr(BiwaCpu* BIWA_RESTRICT c, uint64_t value);
void biwa_write_fpcr_fast(BiwaCpu* BIWA_RESTRICT c, uint64_t value);

#ifdef __cplusplus
}
#endif

#endif /* BIWA_A64_LIFTED_H */
