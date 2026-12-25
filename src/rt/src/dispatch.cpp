// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/dispatch.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfenv>
#include <cstddef>
#include <exception>
#include <iterator>
#include <span>
#include <vector>

#include "biwa/a64/a64_fast.h"
#include "biwa/a64/interpreter.h"
#include "biwa/a64/lowering.h"
#include "biwa/rt/coverage.h"
#include "biwa/rt/host_fp.h"
#include "biwa/rt/report.h"
#include "call_times.h"

namespace biwa::rt {
namespace {

Code g_code;
std::uint64_t g_host_base = 0;
std::span<const std::atomic<BiwaLifted*>> g_host_slots;
std::atomic<std::uint64_t> g_generation{1};  // changes with the code, so caches start again
std::atomic<SupervisorCall> g_supervisor_call{nullptr};

// A direct-mapped cache of lookups (misses too), by address bits: 4,096 entries, 64 KiB a thread.
constexpr std::size_t kCacheSize = 4096;

struct CacheEntry {
    std::uint64_t address = 1;  // never an instruction's address
    BiwaLifted* function = nullptr;
};

// A guarded call in progress: the guest SP at the call and the function that made it.
struct Guard {
    std::uint64_t sp = 0;
    std::uint64_t owner = 0;
};

struct ThreadState {
    std::array<CacheEntry, kCacheSize> cache{};
    std::uint64_t generation = 0;
    Stats stats;
    std::vector<Guard> guards;  // innermost last
};

// Thrown to the guarded call at `depth` in the thread's guards: resume at `pc`.
struct GuestResume : std::exception {
    GuestResume(std::size_t resume_depth, std::uint64_t resume_pc) : depth(resume_depth), pc(resume_pc) {}
    [[nodiscard]] const char* what() const noexcept override { return "a non-local resume in guest code"; }
    std::size_t depth;
    std::uint64_t pc;
};

thread_local ThreadState t_state;

BiwaLifted* Search(std::uint64_t address) {
    const std::uint64_t slot = (address - g_host_base) / 4;
    if (address >= g_host_base && slot < g_host_slots.size() && address % 4 == 0) {
        return g_host_slots[slot].load(std::memory_order_acquire);
    }
    const auto found = std::ranges::lower_bound(g_code.functions, address, {}, &BiwaLiftedFunction::address);
    return found != g_code.functions.end() && found->address == address ? found->function : nullptr;
}

BiwaHook* HookAt(std::uint64_t address) {
    const auto found = std::ranges::lower_bound(g_code.hooks, address, {}, &BiwaHookEntry::address);
    return found != g_code.hooks.end() && found->address == address ? found->hook : nullptr;
}

// A branch to `c.pc`: when that is a resume site, the unwinder or longjmp has restored a frame of
// the function it belongs to. The innermost guarded call of that function and SP takes it (the
// host frames since unwind); with none, the code stops.
void CheckResume(const BiwaCpu& c) {
    const std::span<const BiwaResumeSite> sites = g_code.resume_sites;
    const auto site = std::ranges::lower_bound(sites, c.pc, {}, &BiwaResumeSite::address);
    if (site == sites.end() || site->address != c.pc) {
        return;
    }
    const std::vector<Guard>& guards = t_state.guards;
    for (std::size_t i = guards.size(); i-- > 0;) {
        if (guards[i].owner == site->function && guards[i].sp == c.sp) {
            throw GuestResume(i, c.pc);
        }
    }
    throw GuestStop(GuestStop::Kind::kResume, 0, c.pc);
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

// How interpreted code came to c.pc.
enum class Came : std::uint8_t {
    kNext,    // past an instruction that did not branch, or back from a lifted function it called
    kCall,    // BL, BLR
    kJump,    // any other branch to an immediate, or the kernel moved pc
    kBranch,  // BR, which may return, or back from a lifted function it branched to
    kReturn,  // RET, or BR X30 as longjmp ends
};

Came CameBy(std::uint32_t word) {
    if ((word & 0xFC00'0000) == 0x9400'0000 || (word & 0xFFFF'FC1F) == 0xD63F'0000) {
        return Came::kCall;
    }
    if ((word & 0xFFFF'FC1F) == 0xD65F'0000 || word == 0xD61F'03C0) {
        return Came::kReturn;
    }
    return (word & 0xFFFF'FC1F) == 0xD61F'0000 ? Came::kBranch : Came::kJump;
}

// Where the functions the interpreter is in return: the one it was started in, then each it called
// that has no lifted one, with SP at the call, which is SP again once the call returns.
class Returns {
   public:
    explicit Returns(std::uint64_t start) : start_(start) {}

    [[nodiscard]] std::uint64_t Innermost() const { return calls_.empty() ? start_ : calls_.back().to; }
    void Call(std::uint64_t to, std::uint64_t sp) { calls_.push_back({.to = to, .sp = sp}); }
    // The interpreter came to `pc` by a branch that may return; whether that ends the function it
    // was started in. A longjmp leaves calls without returning from them: those below SP, and,
    // where a return goes to no call's end, those of the frame it goes back to.
    bool Reach(std::uint64_t pc, std::uint64_t sp, bool returns) {
        while (!calls_.empty() && calls_.back().sp < sp) {
            calls_.pop_back();
        }
        for (std::size_t i = calls_.size(); i > 0 && calls_[i - 1].sp == sp; --i) {
            if (calls_[i - 1].to == pc) {
                calls_.resize(i - 1);
                return false;
            }
        }
        if (pc == start_) {
            return true;
        }
        while (returns && !calls_.empty() && calls_.back().sp == sp) {
            calls_.pop_back();
        }
        return false;
    }

   private:
    struct Frame {
        std::uint64_t to = 0;
        std::uint64_t sp = 0;
    };
    std::uint64_t start_;
    std::vector<Frame> calls_;
};

// Runs guest code from c.pc, which has no function, until it returns to `ret`. A call of a lifted
// function runs it with X30 as its return address, and the interpreter continues there. A branch to
// one runs it in place of the function the interpreter is in, so it returns where that one does:
// X30 does not say where (in the middle of a function, which coverage makes an entry too, it is
// what an earlier call left).
void Interpret(BiwaCpu& c, std::uint64_t ret) {
    Stats& stats = t_state.stats;
    ++stats.interpreted;
    RecordInterpreterStart(c.pc);
    SwitchToInterpreter(c);
    Returns returns(ret);
    Came came = c.pc == ret ? Came::kBranch : Came::kNext;
    while (true) {
        if ((came == Came::kBranch || came == Came::kReturn) && returns.Reach(c.pc, c.sp, came == Came::kReturn)) {
            break;
        }
        if (came != Came::kNext) {
            CheckResume(c);
            if (BiwaLifted* function = Lookup(c.pc)) {
                const bool call = came == Came::kCall;
                const std::uint64_t back = call ? c.x[30] : returns.Innermost();
                SwitchToLifted(c);
                function(&c, back);
                SwitchToInterpreter(c);
                c.pc = back;
                came = call ? Came::kNext : Came::kBranch;
                continue;
            }
            if (came == Came::kCall) {
                returns.Call(c.x[30], c.sp);
            }
        }
        if (c.pc % 4 != 0) {
            rt_trap(&c, BIWA_TRAP_PC_ALIGNMENT);
            return;
        }
        if (!g_code.hooks.empty()) {
            if (BiwaHook* hook = HookAt(c.pc)) {
                const HostFp host(c);
                hook(&c);
            }
        }
        const std::uint64_t pc = c.pc;
        const auto word = static_cast<std::uint32_t>(sem_read(pc, 4));
        ++stats.steps;
        switch (a64::Step(c, word)) {
            case a64::StepResult::kOk:
                came = c.pc != pc + 4 ? CameBy(word) : Came::kNext;
                break;
            case a64::StepResult::kSupervisorCall:
                rt_svc(&c, (word >> 5) & 0xFFFF);
                came = Came::kJump;  // the kernel may have moved pc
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

void SetHostFunctions(std::uint64_t base, std::span<const std::atomic<BiwaLifted*>> slots) {
    g_host_base = base;
    g_host_slots = slots;
    g_generation.fetch_add(1, std::memory_order_relaxed);
}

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
    const RunningGuest running(c);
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

std::uint64_t CallGuest(BiwaCpu& c, std::uint64_t function, std::span<const std::uint64_t> arguments) {
    constexpr std::uint64_t kHostReturn = 0xFFFF'FFFF'FFFF'E000;  // never fetched: Run stops there
    const BiwaCpu saved = c;
    std::ranges::copy(arguments.first(std::min<std::size_t>(arguments.size(), 8)), std::begin(c.x));
    c.pc = function;
    c.x[30] = kHostReturn;
    try {
        Run(c, kHostReturn);
    } catch (...) {
        c = saved;
        throw;
    }
    const std::uint64_t result = c.x[0];
    c = saved;
    return result;
}

void SetSupervisorCall(SupervisorCall handler) { g_supervisor_call.store(handler, std::memory_order_relaxed); }

Stats ThreadStats() { return t_state.stats; }

void ResetThreadStats() { t_state.stats = {}; }

}  // namespace biwa::rt

extern "C" {

void rt_jump(BiwaCpu* BIWA_RESTRICT c, uint64_t ret) {
    biwa::rt::CheckResume(*c);
    if (BiwaLifted* function = biwa::rt::Lookup(c->pc)) {
        [[clang::musttail]] return function(c, ret);
    }
    biwa::rt::Interpret(*c, ret);
}

void rt_call(BiwaCpu* BIWA_RESTRICT c, uint64_t target, uint64_t ret) {
    c->pc = target;
    rt_jump(c, ret);
}

uint64_t rt_guarded_call(BiwaCpu* BIWA_RESTRICT c, BiwaLifted* function, uint64_t target, uint64_t ret,
                         uint64_t owner) {
    biwa::rt::ThreadState& state = biwa::rt::t_state;
    const std::size_t depth = state.guards.size();
    state.guards.push_back({.sp = c->sp, .owner = owner});
    state.stats.deepest_guards = std::max<std::uint64_t>(state.stats.deepest_guards, depth + 1);
    try {
        if (function != nullptr) {
            function(c, ret);
        } else {
            c->pc = target;
            rt_jump(c, ret);
        }
    } catch (const biwa::rt::GuestResume& resume) {
        state.guards.resize(depth);
        if (resume.depth != depth) {
            throw;  // for a guarded call further out
        }
        ++state.stats.resumes;
        biwa::rt::SwitchToLifted(*c);  // it may come from the interpreter
        return resume.pc;
    } catch (...) {
        state.guards.resize(depth);
        throw;
    }
    state.guards.resize(depth);
    return 0;
}

uint32_t rt_host_enter(BiwaCpu* BIWA_RESTRICT c) {
    sem_fp_fold(c);
#if defined(__x86_64__)
    const uint32_t guest = _mm_getcsr();
    _mm_setcsr(SEM_MXCSR_MASKS);  // round to nearest, no DAZ or FTZ, no flags
    return guest;
#else
    std::fesetround(FE_TONEAREST);
    return 0;
#endif
}

void rt_host_leave(BiwaCpu* BIWA_RESTRICT c, uint32_t guest) {
#if defined(__x86_64__)
    (void)c;
    _mm_setcsr(guest);
#else
    (void)guest;
    std::feclearexcept(FE_ALL_EXCEPT);
    sem_host_set_rounding(c->fpcr);
#endif
}

void rt_svc(BiwaCpu* BIWA_RESTRICT c, uint32_t imm) {
    biwa::rt::RecordSvcStart(*c, imm);
    if (const biwa::rt::SupervisorCall handler = biwa::rt::g_supervisor_call.load(std::memory_order_relaxed)) {
        const biwa::rt::HostFp host(*c);
        {
            const char* const name = biwa::rt::SvcName(imm);
            const biwa::rt::CallTimer timer(name != nullptr ? name : "an SVC without a name");
            handler(*c, imm);
        }
        biwa::rt::RecordSvcEnd(*c);
        return;
    }
    throw biwa::rt::GuestStop(biwa::rt::GuestStop::Kind::kSupervisorCall, imm, c->pc);
}

void rt_trap(BiwaCpu* BIWA_RESTRICT c, unsigned kind) {
    throw biwa::rt::GuestStop(biwa::rt::GuestStop::Kind::kTrap, kind, c->pc);
}

uint64_t rt_counter(void) { return biwa::a64::HostCounter(); }

}  // extern "C"
