// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/platform/fault.h"

#include <algorithm>
#include <atomic>
#include <cstddef>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <csignal>
#endif

namespace biwa::platform {
namespace {

std::atomic<FaultHandler> g_handler{nullptr};
std::atomic<bool> g_installed{false};
constexpr int kDefaultExitCode = 3;

#ifdef _WIN32

constexpr ULONG kStackGuarantee = 64 * 1024;  // left for the handler when the stack overflows
LPTOP_LEVEL_EXCEPTION_FILTER g_previous_filter = nullptr;

bool IsFault(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_IN_PAGE_ERROR:
        case EXCEPTION_DATATYPE_MISALIGNMENT:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION:
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
        case EXCEPTION_INT_OVERFLOW:
        case EXCEPTION_STACK_OVERFLOW:
            return true;
        default:  // C++ exceptions, breakpoints, debug output, guard pages, FP exceptions: not ours
            return false;
    }
}

Fault Describe(const EXCEPTION_POINTERS& info) {
    const EXCEPTION_RECORD& record = *info.ExceptionRecord;
    Fault fault;
    fault.code = record.ExceptionCode;
#if defined(_M_X64) || defined(__x86_64__)
    fault.host_pc = static_cast<std::uintptr_t>(info.ContextRecord->Rip);
#elif defined(_M_ARM64) || defined(__aarch64__)
    fault.host_pc = static_cast<std::uintptr_t>(info.ContextRecord->Pc);
#endif
    switch (record.ExceptionCode) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_IN_PAGE_ERROR:
            fault.kind = Fault::Kind::kAccess;
            if (record.NumberParameters >= 2) {
                const ULONG_PTR how = record.ExceptionInformation[0];
                fault.access = how == 0   ? Fault::Access::kRead
                               : how == 1 ? Fault::Access::kWrite
                               : how == 8 ? Fault::Access::kExecute
                                          : Fault::Access::kUnknown;
                fault.address = record.ExceptionInformation[1];
                fault.address_known = fault.address != ~std::uintptr_t{0};  // -1: a non-canonical one
            }
            break;
        case EXCEPTION_DATATYPE_MISALIGNMENT:
            fault.kind = Fault::Kind::kAccess;
            break;
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION:
            fault.kind = Fault::Kind::kIllegalInstruction;
            break;
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
        case EXCEPTION_INT_OVERFLOW:
            fault.kind = Fault::Kind::kIntegerDivideByZero;
            break;
        case EXCEPTION_STACK_OVERFLOW:
            fault.kind = Fault::Kind::kStackOverflow;
            break;
        default:
            break;
    }
    return fault;
}

LONG Handle(EXCEPTION_POINTERS* info, bool first_chance) {
    const FaultHandler handler = g_handler.load(std::memory_order_acquire);
    if (handler == nullptr || !IsFault(info->ExceptionRecord->ExceptionCode)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    int exit_code = kDefaultExitCode;
    if (handler(Describe(*info), first_chance, exit_code) == FaultAction::kEnd) {
        EndProcess(exit_code);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG CALLBACK OnFirstChance(EXCEPTION_POINTERS* info) { return Handle(info, true); }

LONG WINAPI OnUnhandled(EXCEPTION_POINTERS* info) {
    Handle(info, false);
    return g_previous_filter != nullptr ? g_previous_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}

#else

constexpr std::size_t kAltStackSize = std::size_t{256} * 1024;  // reports format on it, sanitizers too
constexpr std::array<int, 4> kSignals = {SIGSEGV, SIGBUS, SIGILL, SIGFPE};
std::array<struct sigaction, kSignals.size()> g_previous{};

// The calling thread's alternate signal stack, while it is ours.
struct AltStack {
    AltStack() = default;
    AltStack(const AltStack&) = delete;
    AltStack& operator=(const AltStack&) = delete;
    AltStack(AltStack&&) = delete;
    AltStack& operator=(AltStack&&) = delete;
    ~AltStack() {
        if (memory != nullptr) {
            stack_t off{};
            off.ss_flags = SS_DISABLE;
            sigaltstack(&off, nullptr);
            munmap(memory, kAltStackSize);
        }
    }
    void* memory = nullptr;
};
thread_local AltStack t_alt_stack;

Fault Describe(int signal, const siginfo_t& info, void* context) {
    Fault fault;
    fault.code = static_cast<std::uint32_t>(signal);
    [[maybe_unused]] const auto* const machine = static_cast<const ucontext_t*>(context);
#if defined(__x86_64__)
    fault.host_pc = static_cast<std::uintptr_t>(machine->uc_mcontext.gregs[REG_RIP]);
#elif defined(__aarch64__)
    fault.host_pc = static_cast<std::uintptr_t>(machine->uc_mcontext.pc);
#endif
    switch (signal) {
        case SIGSEGV:
        case SIGBUS:
            fault.kind = Fault::Kind::kAccess;
            fault.address = reinterpret_cast<std::uintptr_t>(info.si_addr);
            fault.address_known = info.si_code != SI_KERNEL;  // x86: a non-canonical address
#if defined(__x86_64__)
            if (signal == SIGSEGV) {
                const auto error = static_cast<std::uint64_t>(machine->uc_mcontext.gregs[REG_ERR]);
                fault.access = (error & 0x10) != 0 ? Fault::Access::kExecute
                               : (error & 2) != 0  ? Fault::Access::kWrite
                                                   : Fault::Access::kRead;
            }
#endif
            break;
        case SIGILL:
            fault.kind = Fault::Kind::kIllegalInstruction;
            break;
        case SIGFPE:
            fault.kind = info.si_code == FPE_INTDIV || info.si_code == FPE_INTOVF ? Fault::Kind::kIntegerDivideByZero
                                                                                  : Fault::Kind::kOther;
            break;
        default:
            break;
    }
    return fault;
}

// What was there before: a handler of its own (a sanitizer's) gets the signal; with the default
// action, the instruction runs again and the system ends the process, as without us.
void PassOn(int signal, siginfo_t* info, void* context, const struct sigaction& previous) {
    if ((previous.sa_flags & SA_SIGINFO) != 0 && previous.sa_sigaction != nullptr) {
        previous.sa_sigaction(signal, info, context);
        return;
    }
    if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN) {
        previous.sa_handler(signal);
        return;
    }
    struct sigaction fallback{};
    fallback.sa_handler = SIG_DFL;
    sigemptyset(&fallback.sa_mask);
    sigaction(signal, &fallback, nullptr);
    if (info->si_code <= 0) {  // sent by kill or raise: nothing runs again
        raise(signal);
    }
}

void OnSignal(int signal, siginfo_t* info, void* context) {
    const int saved_errno = errno;
    std::size_t index = 0;
    while (index < kSignals.size() && kSignals[index] != signal) {
        ++index;
    }
    if (const FaultHandler handler = g_handler.load(std::memory_order_acquire)) {
        int exit_code = kDefaultExitCode;
        if (handler(Describe(signal, *info, context), false, exit_code) == FaultAction::kEnd) {
            EndProcess(exit_code);
        }
    }
    if (index < kSignals.size()) {
        PassOn(signal, info, context, g_previous[index]);
    }
    errno = saved_errno;
}

#endif

}  // namespace

void InstallFaultHandler(FaultHandler handler) {
    g_handler.store(handler, std::memory_order_release);
    if (g_installed.exchange(true)) {
        return;
    }
#ifdef _WIN32
    AddVectoredExceptionHandler(1, OnFirstChance);
    g_previous_filter = SetUnhandledExceptionFilter(OnUnhandled);
#else
    struct sigaction action{};
    action.sa_sigaction = OnSignal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (std::size_t i = 0; i < kSignals.size(); ++i) {
        sigaction(kSignals[i], &action, &g_previous[i]);
    }
#endif
    PrepareThreadForFaults();
}

void PrepareThreadForFaults() {
#ifdef _WIN32
    ULONG guarantee = kStackGuarantee;
    SetThreadStackGuarantee(&guarantee);
#else
    if (t_alt_stack.memory != nullptr) {
        return;
    }
    stack_t current{};
    if (sigaltstack(nullptr, &current) == 0 && (current.ss_flags & SS_DISABLE) == 0 &&
        current.ss_size >= kAltStackSize) {
        return;  // someone's (a sanitizer's) that is large enough
    }
    void* const memory = mmap(nullptr, kAltStackSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) {
        return;
    }
    stack_t stack{};
    stack.ss_sp = memory;
    stack.ss_size = kAltStackSize;
    if (sigaltstack(&stack, nullptr) != 0) {
        munmap(memory, kAltStackSize);
        return;
    }
    t_alt_stack.memory = memory;
#endif
}

void WriteError(std::string_view text) {
#ifdef _WIN32
    HANDLE const error = GetStdHandle(STD_ERROR_HANDLE);
    while (!text.empty() && error != nullptr && error != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        const auto size = static_cast<DWORD>(std::min<std::size_t>(text.size(), 1U << 20));
        if (WriteFile(error, text.data(), size, &written, nullptr) == 0 || written == 0) {
            return;
        }
        text.remove_prefix(written);
    }
#else
    while (!text.empty()) {
        const ssize_t written = write(STDERR_FILENO, text.data(), text.size());
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            return;
        }
        text.remove_prefix(static_cast<std::size_t>(written));
    }
#endif
}

void EndProcess(int code) {
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
    for (;;) {
        Sleep(INFINITE);
    }
#else
    _exit(code);
#endif
}

}  // namespace biwa::platform
