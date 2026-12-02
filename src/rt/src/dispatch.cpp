// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/dispatch.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfenv>
#include <cstddef>

#include "biwa/a64/a64_fast.h"
#include "biwa/a64/interpreter.h"
#include "biwa/a64/lowering.h"
#include "biwa/rt/coverage.h"

namespace biwa::rt {
namespace {

Code g_code;
std::atomic<std::uint64_t> g_generation{1};  // changes with the code, so caches start again
std::atomic<SupervisorCall> g_supervisor_call{nullptr};

// A direct-mapped cache of lookups (misses too), by address bits: 4,096 entries, 64 KiB a thread.
constexpr std::size_t kCacheSize = 4096;

struct CacheEntry {
    std::uint64_t address = 1;  // never an instruction's address
    BiwaLifted* function = nullptr;
};

struct ThreadState {
    std::array<CacheEntry, kCacheSize> cache{};
    std::uint64_t generation = 0;
    Stats stats;
};

thread_local ThreadState t_state;

BiwaLifted* Search(std::uint64_t address) {
    const auto found = std::ranges::lower_bound(g_code.functions, address, {}, &BiwaLiftedFunction::address);
    return found != g_code.functions.end() && found->address == address ? found->function : nullptr;
}

BiwaHook* HookAt(std::uint64_t address) {
    const auto found = std::ranges::lower_bound(g_code.hooks, address, {}, &BiwaHookEntry::address);
    return found != g_code.hooks.end() && found->address == address ? found->hook : nullptr;
}

// Lifted code's FP environment (the exact model, or the fast path's) and the interpreter's (exact):
// the flags raised so far are folded into FPSR whenever one hands over to the other.
void EnterLifted(BiwaCpu& c) {
    if (g_code.strict_fp) {
        sem_fp_enter(&c);
    } else {
        sem_fast_fp_enter(&c);
    }
}

void SwitchToInterpreter(BiwaCpu& c) {
    sem_fp_fold(&c);
    sem_fp_enter(&c);
}

void SwitchToLifted(BiwaCpu& c) {
    sem_fp_fold(&c);
    EnterLifted(c);
}

// Runs guest code from c.pc, which has no function, until it returns to `ret`. A branch to a lifted
// function calls it with X30 as its return address, as a call would have: the function returns
// when its RET reaches that address, and the interpreter continues there.
void Interpret(BiwaCpu& c, std::uint64_t ret) {
    Stats& stats = t_state.stats;
    ++stats.interpreted;
    RecordInterpreterStart(c.pc);
    SwitchToInterpreter(c);
    bool branched = false;
    while (c.pc != ret) {
        if (branched) {
            if (BiwaLifted* function = Lookup(c.pc)) {
                const std::uint64_t back = c.x[30];
                SwitchToLifted(c);
                function(&c, back);
                SwitchToInterpreter(c);
                c.pc = back;
                branched = true;
                continue;
            }
        }
        if (c.pc % 4 != 0) {
            rt_trap(&c, BIWA_TRAP_PC_ALIGNMENT);
            return;
        }
        if (!g_code.hooks.empty()) {
            if (BiwaHook* hook = HookAt(c.pc)) {
                hook(&c);
            }
        }
        const std::uint64_t pc = c.pc;
        const auto word = static_cast<std::uint32_t>(sem_read(pc, 4));
        ++stats.steps;
        switch (a64::Step(c, word)) {
            case a64::StepResult::kOk:
                branched = c.pc != pc + 4;
                break;
            case a64::StepResult::kSupervisorCall:
                rt_svc(&c, (word >> 5) & 0xFFFF);
                branched = true;  // the kernel may have moved pc
                break;
            case a64::StepResult::kBreakpoint:
                rt_trap(&c, BIWA_TRAP_BREAKPOINT);
                return;
            case a64::StepResult::kAlignmentFault:
                rt_trap(&c, BIWA_TRAP_ALIGNMENT);
                return;
            default:  // undefined, or not implemented
                rt_trap(&c, BIWA_TRAP_UNDEFINED);
                return;
        }
    }
    SwitchToLifted(c);
}

// The host's FP environment, given back however guest code ends.
class HostFpEnvironment {
   public:
    HostFpEnvironment() { std::fegetenv(&saved_); }
    ~HostFpEnvironment() { std::fesetenv(&saved_); }
    HostFpEnvironment(const HostFpEnvironment&) = delete;
    HostFpEnvironment& operator=(const HostFpEnvironment&) = delete;
    HostFpEnvironment(HostFpEnvironment&&) = delete;
    HostFpEnvironment& operator=(HostFpEnvironment&&) = delete;

   private:
    std::fenv_t saved_{};
};

}  // namespace

void SetCode(const Code& code) {
    g_code = code;
    g_generation.fetch_add(1, std::memory_order_relaxed);
}

BiwaLifted* Lookup(std::uint64_t address) {
    ThreadState& state = t_state;
    ++state.stats.lookups;
    const std::uint64_t generation = g_generation.load(std::memory_order_relaxed);
    if (state.generation != generation) {
        state.cache.fill({});
        state.generation = generation;
    }
    CacheEntry& entry = state.cache[(address >> 2) % kCacheSize];
    if (entry.address != address) {
        ++state.stats.searches;
        entry = {.address = address, .function = Search(address)};
    }
    return entry.function;
}

void Run(BiwaCpu& c, std::uint64_t ret) {
    const HostFpEnvironment host;
    EnterLifted(c);
    try {
        if (BiwaLifted* function = Lookup(c.pc)) {
            function(&c, ret);
            c.pc = ret;  // its RET came back here (lifted code sets pc only where it dispatches)
        } else {
            Interpret(c, ret);
        }
    } catch (...) {
        sem_fp_fold(&c);
        throw;
    }
    sem_fp_fold(&c);
}

void SetSupervisorCall(SupervisorCall handler) { g_supervisor_call.store(handler, std::memory_order_relaxed); }

Stats ThreadStats() { return t_state.stats; }

void ResetThreadStats() { t_state.stats = {}; }

}  // namespace biwa::rt

extern "C" {

void rt_jump(BiwaCpu* BIWA_RESTRICT c, uint64_t ret) {
    if (BiwaLifted* function = biwa::rt::Lookup(c->pc)) {
        [[clang::musttail]] return function(c, ret);
    }
    biwa::rt::Interpret(*c, ret);
}

void rt_call(BiwaCpu* BIWA_RESTRICT c, uint64_t target, uint64_t ret) {
    c->pc = target;
    rt_jump(c, ret);
}

void rt_svc(BiwaCpu* BIWA_RESTRICT c, uint32_t imm) {
    if (const biwa::rt::SupervisorCall handler = biwa::rt::g_supervisor_call.load(std::memory_order_relaxed)) {
        handler(*c, imm);
        return;
    }
    throw biwa::rt::GuestStop(biwa::rt::GuestStop::Kind::kSupervisorCall, imm, c->pc);
}

void rt_trap(BiwaCpu* BIWA_RESTRICT c, unsigned kind) {
    throw biwa::rt::GuestStop(biwa::rt::GuestStop::Kind::kTrap, kind, c->pc);
}

uint64_t rt_counter(void) { return biwa::a64::HostCounter(); }

}  // extern "C"
