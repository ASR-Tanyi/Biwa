// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The runner of a homebrew test program (tests/guest/): linked with the program's lifted code
// (`biwa build` with ports/test), it maps the program at the code region's start, relocates it as
// rtld would, and runs it from its entry twice: through the runtime's dispatch with the lifted
// code, and on the interpreter alone. Both runs must end alike; the exit code is the program's.
//
//   guest_<name> [--interpreted N] [--most-guards G] [--coverage <dir>]
//     N: how many times the lifted run may start the interpreter (0 by default)
//     G: how many guarded calls may be in progress at once (no limit by default): a resume that
//        left them behind would show here
//     <dir>: where the lifted run's coverage goes (coverage/<module>.tsv, biwa/rt/coverage.h)

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <format>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/a64/lifted.h"
#include "biwa/lift/link.h"
#include "biwa/lift/module.h"
#include "biwa/nx/nso.h"
#include "biwa/nx/storage.h"
#include "biwa/rt/coverage.h"
#include "biwa/rt/dispatch.h"

namespace {

constexpr std::uint64_t kBase = biwa::lift::kCodeBase;
constexpr std::uint64_t kWindowSize = 0x100'0000;  // the program, then its stack at the top
constexpr std::uint64_t kStop = 0x7FFF'FFF0;       // where main returns to: never fetched

biwa::lift::Module LoadProgram() {
    biwa::Result<biwa::nx::StoragePtr> file = biwa::nx::OpenFileStorage(BIWA_GUEST_NSO);
    if (!file) {
        throw std::runtime_error(file.error().message());
    }
    biwa::Result<biwa::nx::Nso> nso = biwa::nx::ReadNso(**file);
    if (!nso) {
        throw std::runtime_error(nso.error().message());
    }
    biwa::Result<biwa::lift::Module> module = biwa::lift::LoadModule(std::move(*nso));
    if (!module) {
        throw std::runtime_error(module.error().message());
    }
    return std::move(*module);
}

// Memory for the guest at `at` (null: anywhere), or null.
void* MapMemory(void* at) {
#ifdef _WIN32
    return VirtualAlloc(at, kWindowSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void* p = mmap(at, kWindowSize, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | (at != nullptr ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    return p == MAP_FAILED ? nullptr : p;
#endif
}

void UnmapMemory(void* p) {
#ifdef _WIN32
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, kWindowSize);
#endif
}

// The guest window's first 16 MiB: at the code region's start, or anywhere in builds that reach
// guest memory at an offset.
class Window {
   public:
    Window() {
#ifdef BIWA_GUEST_OFFSET
        void* const at = nullptr;
#else
        void* const at = reinterpret_cast<void*>(kBase);  // NOLINT(performance-no-int-to-ptr): its address
#endif
        void* p = MapMemory(at);
        if (p == nullptr || (at != nullptr && p != at)) {
            if (p != nullptr) {
                UnmapMemory(p);
            }
            throw std::runtime_error("cannot map guest memory");
        }
        data_ = static_cast<std::uint8_t*>(p);
#ifdef BIWA_GUEST_OFFSET
        biwa_guest_offset = reinterpret_cast<std::uintptr_t>(p) - kBase;
#endif
    }
    ~Window() { UnmapMemory(data_); }
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;
    Window(Window&&) = delete;
    Window& operator=(Window&&) = delete;

    // The program's image and zeroed .bss, with its relative relocations applied.
    void Load(const biwa::lift::Module& module, std::uint64_t size) {
        std::memset(data_, 0, size);
        std::memcpy(data_, module.image.data(), module.image.size());
        for (const biwa::lift::Relocation& relocation : module.relocations) {
            if (relocation.type != biwa::lift::kRelocRelative) {
                throw std::runtime_error(
                    std::format("relocation type {} at {:#x}: a test program has only relative ones", relocation.type,
                                relocation.offset));
            }
            const std::uint64_t value = kBase + static_cast<std::uint64_t>(relocation.addend);
            std::memcpy(data_ + relocation.offset, &value, 8);
        }
    }
    [[nodiscard]] std::span<const std::uint8_t> Bytes(std::uint64_t offset, std::uint64_t size) const {
        return {data_ + offset, size};
    }

   private:
    std::uint8_t* data_ = nullptr;
};

struct Outcome {
    BiwaCpu cpu{};
    std::optional<biwa::rt::GuestStop> stop;
    std::vector<std::uint8_t> memory;  // the program's image and .bss afterwards
    biwa::rt::Stats stats;
};

// Runs the program from its entry: with the lifted code and its resume sites, or on the interpreter
// alone (no functions, so no guarded calls to resume to either).
Outcome Run(Window& window, const biwa::lift::Module& module, std::uint64_t size, bool lifted) {
    window.Load(module, size);
    biwa::rt::SetCode(
        {.functions = lifted ? std::span(biwa_functions, biwa_functions_count) : std::span<const BiwaLiftedFunction>(),
         .hooks = std::span(biwa_hooks, biwa_hooks_count),
         .strict_fp = biwa_strict_fp != 0,
         .resume_sites =
             lifted ? std::span(biwa_resume_sites, biwa_resume_sites_count) : std::span<const BiwaResumeSite>()});
    biwa::rt::ResetThreadStats();
    Outcome run;
    run.cpu.sp = kBase + kWindowSize;
    run.cpu.x[30] = kStop;
    run.cpu.pc = kBase;
    try {
        biwa::rt::Run(run.cpu, kStop);
    } catch (const biwa::rt::GuestStop& stop) {
        run.stop = stop;
    }
    run.stats = biwa::rt::ThreadStats();
    const std::span<const std::uint8_t> memory = window.Bytes(0, size);
    run.memory.assign(memory.begin(), memory.end());
    return run;
}

std::string Differences(const Outcome& lifted, const Outcome& interpreted) {
    std::string out;
    const auto field = [&](std::string_view name, std::uint64_t a, std::uint64_t b) {
        if (a != b) {
            out += std::format("  {}: {:#x} lifted, {:#x} interpreted\n", name, a, b);
        }
    };
    for (unsigned i = 0; i < 31; ++i) {
        field(std::format("x{}", i), lifted.cpu.x[i], interpreted.cpu.x[i]);
    }
    field("sp", lifted.cpu.sp, interpreted.cpu.sp);
    field("pc", lifted.cpu.pc, interpreted.cpu.pc);
    field("nzcv", lifted.cpu.nzcv, interpreted.cpu.nzcv);
    field("fpcr", lifted.cpu.fpcr, interpreted.cpu.fpcr);
    const std::uint32_t flags = biwa_strict_fp != 0 ? ~std::uint32_t{0} : ~std::uint32_t{0x9F};  // best effort
    field("fpsr", lifted.cpu.fpsr & flags, interpreted.cpu.fpsr & flags);
    for (unsigned i = 0; i < 32; ++i) {
        if (std::memcmp(lifted.cpu.v[i], interpreted.cpu.v[i], 16) != 0) {
            out += std::format("  v{} differs\n", i);
        }
    }
    field("stopped", lifted.stop ? 1 : 0, interpreted.stop ? 1 : 0);
    if (lifted.stop && interpreted.stop) {
        field("stop detail", lifted.stop->detail, interpreted.stop->detail);
        field("stop pc", lifted.stop->pc, interpreted.stop->pc);
    }
    for (std::size_t i = 0; i < lifted.memory.size(); ++i) {
        if (lifted.memory[i] != interpreted.memory[i]) {
            out += std::format("  memory differs from {:#x} on\n", kBase + i);
            break;
        }
    }
    return out;
}

int Main(std::span<char*> args) {
    std::uint64_t expected_interpreted = 0;
    std::optional<std::uint64_t> most_guards;
    std::optional<std::string> coverage;
    for (std::size_t i = 1; i < args.size(); i += 2) {
        const std::string_view option = args[i];
        if (i + 1 < args.size() && option == "--interpreted") {
            expected_interpreted = std::stoull(args[i + 1]);
        } else if (i + 1 < args.size() && option == "--most-guards") {
            most_guards = std::stoull(args[i + 1]);
        } else if (i + 1 < args.size() && option == "--coverage") {
            coverage = args[i + 1];
        } else {
            std::fputs("usage: guest_<name> [--interpreted N] [--most-guards G] [--coverage <dir>]\n", stderr);
            return 2;
        }
    }
    const biwa::lift::Module module = LoadProgram();
    if (biwa_modules_count != 1 || biwa_modules[0].base != kBase ||
        std::memcmp(biwa_modules[0].build_id, module.build_id.data(), module.build_id.size()) != 0) {
        std::fputs("the lifted code is not for this program at the code region's start\n", stderr);
        return 2;
    }
    const std::uint64_t size = biwa_modules[0].size;
    Window window;
    biwa::rt::ClearInterpreterStarts();
    const Outcome lifted = Run(window, module, size, true);
    if (coverage) {
        if (const biwa::Status written =
                biwa::rt::WriteCoverage(*coverage, std::span(biwa_modules, biwa_modules_count));
            !written) {
            throw std::runtime_error(written.error().message());
        }
    }
    const Outcome interpreted = Run(window, module, size, false);
    std::printf(
        "lifted: %llu dispatch lookups, %llu interpreter starts, %llu instructions interpreted, %llu resumes, "
        "at most %llu guarded calls at once\n",
        static_cast<unsigned long long>(lifted.stats.lookups),
        static_cast<unsigned long long>(lifted.stats.interpreted), static_cast<unsigned long long>(lifted.stats.steps),
        static_cast<unsigned long long>(lifted.stats.resumes),
        static_cast<unsigned long long>(lifted.stats.deepest_guards));
    std::printf("interpreted: %llu instructions\n", static_cast<unsigned long long>(interpreted.stats.steps));
    const std::string differences = Differences(lifted, interpreted);
    if (!differences.empty()) {
        std::fprintf(stderr, "the lifted run differs from the interpreted one:\n%s", differences.c_str());
        return 100;
    }
    if (lifted.stats.interpreted != expected_interpreted) {
        std::fprintf(stderr, "the lifted run started the interpreter %llu times, not %llu\n",
                     static_cast<unsigned long long>(lifted.stats.interpreted),
                     static_cast<unsigned long long>(expected_interpreted));
        return 101;
    }
    if (most_guards && lifted.stats.deepest_guards > *most_guards) {
        std::fprintf(stderr, "the lifted run had %llu guarded calls in progress at once, more than %llu\n",
                     static_cast<unsigned long long>(lifted.stats.deepest_guards),
                     static_cast<unsigned long long>(*most_guards));
        return 103;
    }
    if (lifted.stop) {
        std::fprintf(stderr, "the program stopped at %#llx: %s (%u)\n",
                     static_cast<unsigned long long>(lifted.stop->pc), lifted.stop->what(), lifted.stop->detail);
        return 102;
    }
    return static_cast<int>(lifted.cpu.x[0] & 0xFF);
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return Main(std::span(argv, static_cast<std::size_t>(argc)));
    } catch (const std::exception& error) {
        std::fprintf(stderr, "guest runner: %s\n", error.what());
        return 2;
    }
}
