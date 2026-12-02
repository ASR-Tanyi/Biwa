// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/a64/interpreter.h"

#include <cfenv>
#include <chrono>
#include <optional>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/decoder.h"
#include "biwa/a64/lowering.h"

namespace biwa::a64 {
namespace {

StepResult Execute(BiwaCpu& cpu, Op op, std::uint32_t word, bool& branched) {
    CpuBackend backend{&cpu};
    switch (Lower(backend, op, word, cpu.pc)) {
        case Lowered::kDone:
            if (backend.trapped) {  // pc stays at the instruction
                return backend.trap == Trap::kBreakpoint ? StepResult::kBreakpoint : StepResult::kAlignmentFault;
            }
            if (backend.supervisor) {
                cpu.pc += 4;  // the kernel returns to the next instruction
                return StepResult::kSupervisorCall;
            }
            branched = backend.branched;
            return StepResult::kOk;
        case Lowered::kUndefined:
            return StepResult::kUndefined;
        case Lowered::kOther:
            break;
    }
    return StepResult::kNotImplemented;
}

// The host's FP environment, saved while guest code runs on this thread and restored after.
class HostFpEnvironment {
   public:
    HostFpEnvironment() { std::fegetenv(&saved_); }
    ~HostFpEnvironment() { std::fesetenv(&saved_); }
    HostFpEnvironment(const HostFpEnvironment&) = delete;
    HostFpEnvironment& operator=(const HostFpEnvironment&) = delete;

   private:
    std::fenv_t saved_{};
};

}  // namespace

std::uint64_t HostCounter() {
    // 19.2 MHz is 12 ticks every 625 ns.
    const auto ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch());
    return static_cast<std::uint64_t>(static_cast<unsigned __int128>(ns.count()) * 12 / 625);
}

StepResult Step(BiwaCpu& cpu, std::uint32_t word) {
    const std::optional<Op> op = Decode(word);
    if (!op) {
        return StepResult::kUndefined;
    }
    bool branched = false;
    const StepResult result = Execute(cpu, *op, word, branched);
    if (result == StepResult::kOk && !branched) {
        cpu.pc += 4;
    }
    return result;
}

RunResult Run(BiwaCpu& cpu, const RunOptions& options) {
    const HostFpEnvironment host;
    sem_fp_enter(&cpu);
    RunResult result;
    for (;;) {
        if ((cpu.pc & 3) != 0) {
            result.reason = StopReason::kPcAlignment;
            break;
        }
        if (cpu.pc == options.stop_address) {
            result.reason = StopReason::kStopAddress;
            break;
        }
        if (result.steps == options.max_steps) {
            result.reason = StopReason::kStepLimit;
            break;
        }
        result.step = Step(cpu, static_cast<std::uint32_t>(sem_read(cpu.pc, 4)));
        if (result.step == StepResult::kOk || result.step == StepResult::kSupervisorCall) {
            ++result.steps;
        }
        if (result.step != StepResult::kOk) {
            result.reason = StopReason::kStep;
            break;
        }
    }
    sem_fp_fold(&cpu);
    return result;
}

}  // namespace biwa::a64
