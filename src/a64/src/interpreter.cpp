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

// The decoded fields of `word`, read with the positions of `form` (alias forms such as ASR or
// SXTB share them with their general form).
struct Fields {
    Op form;
    std::uint32_t word;
    [[nodiscard]] std::uint32_t operator()(char letter) const { return Field(form, word, letter); }
};

// ---- Advanced SIMD ----

// AES, SHA-1, SHA-256 (the A57 has the crypto extension).
StepResult Crypto(BiwaCpu& cpu, Op op, std::uint32_t word) {
    const std::uint32_t m = (word >> 16) & 31;
    const std::uint32_t n = (word >> 5) & 31;
    const std::uint32_t d = word & 31;
    switch (op) {
        case Op::AESE:
        case Op::AESD:
            sem_aes_round(&cpu, op == Op::AESD, d, n);
            break;
        case Op::AESMC:
        case Op::AESIMC:
            sem_aes_mix(&cpu, op == Op::AESIMC, d, n);
            break;
        case Op::SHA1C:
            sem_sha1_hash(&cpu, SEM_SHA1C, d, n, m);
            break;
        case Op::SHA1P:
            sem_sha1_hash(&cpu, SEM_SHA1P, d, n, m);
            break;
        case Op::SHA1M:
            sem_sha1_hash(&cpu, SEM_SHA1M, d, n, m);
            break;
        case Op::SHA1H:
            sem_sha1h(&cpu, d, n);
            break;
        case Op::SHA1SU0:
            sem_sha1su0(&cpu, d, n, m);
            break;
        case Op::SHA1SU1:
            sem_sha1su1(&cpu, d, n);
            break;
        case Op::SHA256H:
        case Op::SHA256H2:
            sem_sha256_hash(&cpu, op == Op::SHA256H, d, n, m);
            break;
        case Op::SHA256SU0:
            sem_sha256su0(&cpu, d, n);
            break;
        default:  // SHA256SU1
            sem_sha256su1(&cpu, d, n, m);
            break;
    }
    return StepResult::kOk;
}

StepResult Simd(BiwaCpu& cpu, Op op, std::uint32_t word) {
    switch (op) {
        case Op::AESE:
        case Op::AESD:
        case Op::AESMC:
        case Op::AESIMC:
        case Op::SHA1C:
        case Op::SHA1P:
        case Op::SHA1M:
        case Op::SHA1H:
        case Op::SHA1SU0:
        case Op::SHA1SU1:
        case Op::SHA256H:
        case Op::SHA256H2:
        case Op::SHA256SU0:
        case Op::SHA256SU1:
            return Crypto(cpu, op, word);
        case Op::FCMEQ_reg_1:
        case Op::FRECPS_1:
        case Op::FRSQRTS_1:
        case Op::FCMEQ_zero_1:
        case Op::FRECPE_1:
        case Op::FRECPX_1:
        case Op::FRSQRTE_1:
        case Op::FMLA_elt_1:
        case Op::FMLS_elt_1:
        case Op::FCMEQ_reg_3:
        case Op::FRECPS_3:
        case Op::FRSQRTS_3:
        case Op::FMLA_vec_1:
        case Op::FMLS_vec_1:
        case Op::FRINTN_1:
        case Op::FRINTM_1:
        case Op::FCMEQ_zero_3:
        case Op::FABS_1:
        case Op::FRINTP_1:
        case Op::FRINTZ_1:
        case Op::FRECPE_3:
        case Op::FRINTA_1:
        case Op::FRINTX_1:
        case Op::FNEG_1:
        case Op::FRINTI_1:
        case Op::FRSQRTE_3:
        case Op::FMLA_elt_3:
        case Op::FMLS_elt_3:
        case Op::FMOV_3:    // half precision (ARMv8.2), as the FP16 forms above
        case Op::SDOT_vec:  // ARMv8.2 and later: dot products, complex numbers, SHA-3, SHA-512, SM3, SM4
        case Op::UDOT_vec:
        case Op::SDOT_elt:
        case Op::UDOT_elt:
        case Op::FCMLA_vec:
        case Op::FCADD_vec:
        case Op::FCMLA_elt:
        case Op::EOR3:
        case Op::BCAX:
        case Op::RAX1:
        case Op::XAR:
        case Op::SHA512H:
        case Op::SHA512H2:
        case Op::SHA512SU0:
        case Op::SHA512SU1:
        case Op::SM3SS1:
        case Op::SM3TT1A:
        case Op::SM3TT1B:
        case Op::SM3TT2A:
        case Op::SM3TT2B:
        case Op::SM3PARTW1:
        case Op::SM3PARTW2:
        case Op::SM4E:
        case Op::SM4EKEY:
            return StepResult::kUndefined;
        default:
            return StepResult::kNotImplemented;
    }
}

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
    return Simd(cpu, op, word);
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
