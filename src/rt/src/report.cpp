// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/report.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <optional>
#include <thread>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/rt/address_space.h"
#include "biwa/rt/kernel.h"
#include "biwa/rt/memory_map.h"

// The bounds of lifted code's section (BIWA_LIFTED_CODE). ELF: the linker's __start_ and __stop_
// symbols (absent, so null, when nothing is lifted). COFF: two functions in sections the linker
// sorts around it by their names after the '$'.
#ifdef _WIN32
extern "C" {
__attribute__((section(".text$biwa_lifted_a"), used, noinline)) int biwa_lifted_code_begin() { return 1; }
__attribute__((section(".text$biwa_lifted_z"), used, noinline)) int biwa_lifted_code_end() { return 2; }
}
#else
extern "C" {
extern const char __start_biwa_lifted[] __attribute__((weak));  // NOLINT(bugprone-reserved-identifier)
extern const char __stop_biwa_lifted[] __attribute__((weak));   // NOLINT(bugprone-reserved-identifier)
}
#endif

namespace biwa::rt {
namespace {

constexpr int kExitStopped = 3;  // as RunGame's
constexpr std::size_t kMaxFrames = 64;

// Horizon's SVCs by number (Atmosphère's svc definitions); gaps have none.
constexpr std::array<const char*, 0x80> kSvcNames = {
    nullptr,
    "SetHeapSize",
    "SetMemoryPermission",
    "SetMemoryAttribute",
    "MapMemory",
    "UnmapMemory",
    "QueryMemory",
    "ExitProcess",
    "CreateThread",
    "StartThread",
    "ExitThread",
    "SleepThread",
    "GetThreadPriority",
    "SetThreadPriority",
    "GetThreadCoreMask",
    "SetThreadCoreMask",
    "GetCurrentProcessorNumber",  // 0x10
    "SignalEvent",
    "ClearEvent",
    "MapSharedMemory",
    "UnmapSharedMemory",
    "CreateTransferMemory",
    "CloseHandle",
    "ResetSignal",
    "WaitSynchronization",
    "CancelSynchronization",
    "ArbitrateLock",
    "ArbitrateUnlock",
    "WaitProcessWideKeyAtomic",
    "SignalProcessWideKey",
    "GetSystemTick",
    "ConnectToNamedPort",
    "SendSyncRequestLight",  // 0x20
    "SendSyncRequest",
    "SendSyncRequestWithUserBuffer",
    "SendAsyncRequestWithUserBuffer",
    "GetProcessId",
    "GetThreadId",
    "Break",
    "OutputDebugString",
    "ReturnFromException",
    "GetInfo",
    "FlushEntireDataCache",
    "FlushDataCache",
    "MapPhysicalMemory",
    "UnmapPhysicalMemory",
    "GetDebugFutureThreadInfo",
    "GetLastThreadInfo",
    "GetResourceLimitLimitValue",  // 0x30
    "GetResourceLimitCurrentValue",
    "SetThreadActivity",
    "GetThreadContext3",
    "WaitForAddress",
    "SignalToAddress",
    "SynchronizePreemptionState",
    "GetResourceLimitPeakValue",
    nullptr,
    "CreateIoPool",
    "CreateIoRegion",
    nullptr,
    "KernelDebug",
    "ChangeKernelTraceState",
    nullptr,
    nullptr,
    "CreateSession",  // 0x40
    "AcceptSession",
    "ReplyAndReceiveLight",
    "ReplyAndReceive",
    "ReplyAndReceiveWithUserBuffer",
    "CreateEvent",
    "MapIoRegion",
    "UnmapIoRegion",
    "MapPhysicalMemoryUnsafe",
    "UnmapPhysicalMemoryUnsafe",
    "SetUnsafeLimit",
    "CreateCodeMemory",
    "ControlCodeMemory",
    "SleepSystem",
    "ReadWriteRegister",
    "SetProcessActivity",
    "CreateSharedMemory",  // 0x50
    "MapTransferMemory",
    "UnmapTransferMemory",
    "CreateInterruptEvent",
    "QueryPhysicalAddress",
    "QueryIoMapping",
    "CreateDeviceAddressSpace",
    "AttachDeviceAddressSpace",
    "DetachDeviceAddressSpace",
    "MapDeviceAddressSpaceByForce",
    "MapDeviceAddressSpaceAligned",
    nullptr,
    "UnmapDeviceAddressSpace",
    "InvalidateProcessDataCache",
    "StoreProcessDataCache",
    "FlushProcessDataCache",
    "DebugActiveProcess",  // 0x60
    "BreakDebugProcess",
    "TerminateDebugProcess",
    "GetDebugEvent",
    "ContinueDebugEvent",
    "GetProcessList",
    "GetThreadList",
    "GetDebugThreadContext",
    "SetDebugThreadContext",
    "QueryDebugProcessMemory",
    "ReadDebugProcessMemory",
    "WriteDebugProcessMemory",
    "SetHardwareBreakPoint",
    "GetDebugThreadParam",
    nullptr,
    "GetSystemInfo",
    "CreatePort",  // 0x70
    "ManageNamedPort",
    "ConnectToPort",
    "SetProcessMemoryPermission",
    "MapProcessMemory",
    "UnmapProcessMemory",
    "QueryProcessMemory",
    "MapProcessCodeMemory",
    "UnmapProcessCodeMemory",
    "CreateProcess",
    "StartProcess",
    "TerminateProcess",
    "GetProcessInfo",
    "CreateResourceLimit",
    "SetResourceLimitLimitValue",
    "CallSecureMonitor",
};

// svc::InfoType names, by number.
constexpr std::array<const char*, 39> kInfoNames = {
    "CoreMask",
    "PriorityMask",
    "AliasRegionAddress",
    "AliasRegionSize",
    "HeapRegionAddress",
    "HeapRegionSize",
    "TotalMemorySize",
    "UsedMemorySize",
    "DebuggerAttached",
    "ResourceLimit",
    "IdleTickCount",
    "RandomEntropy",
    "AslrRegionAddress",
    "AslrRegionSize",
    "StackRegionAddress",
    "StackRegionSize",
    "SystemResourceSizeTotal",
    "SystemResourceSizeUsed",
    "ProgramId",
    "InitialProcessIdRange",
    "UserExceptionContextAddress",
    "TotalNonSystemMemorySize",
    "UsedNonSystemMemorySize",
    "IsApplication",
    "FreeThreadCount",
    "ThreadTickCount",
    "IsSvcPermitted",
    "IoRegionHint",
    "AliasRegionExtraSize",
    "RemoteRegionAddress",
    "RemoteRegionSize",
    "RemoteMemorySize",
    "RemoteMemoryUsageMax",
    "AllocateAlignment",
    "TransferMemoryHint",
    nullptr,
    "AddressSpaceSize",
    "ShadowStackRegionAddress",
    "ShadowStackRegionSize",
};

// svc::BreakReason without the notification flag.
constexpr std::array<const char*, 8> kBreakReasons = {
    "Panic", "Assert", "User", "PreLoadDll", "PostLoadDll", "PreUnloadDll", "PostUnloadDll", "CppException",
};
constexpr std::uint64_t kDebugStringMax = 4096;  // what svcOutputDebugString's log line shows of the text

constexpr std::array<const char*, 0x18> kStateNames = {
    "Free",         "Io",         "Static",           "Code",          "CodeData",     "Normal",
    "Shared",       "Alias",      "AliasCode",        "AliasCodeData", "Ipc",          "Stack",
    "ThreadLocal",  "Transfered", "SharedTransfered", "SharedCode",    "Inaccessible", "NonSecureIpc",
    "NonDeviceIpc", "Kernel",     "GeneratedCode",    "CodeOut",       "Coverage",     "Insecure",
};

struct SvcRing {
    std::array<SvcRecord, kRecentSvcs> records{};
    std::uint64_t count = 0;
};
thread_local SvcRing t_svcs;
thread_local BiwaCpu* t_running = nullptr;

// The game, set before guest code runs and only read afterwards.
struct HostFunction {
    std::uintptr_t host = 0;
    std::uint64_t guest = 0;
};
std::span<const BiwaModule> g_modules;
std::span<const BiwaLiftedFunction> g_functions;  // by guest address
std::span<const BiwaSymbol> g_symbols;            // by guest address
std::vector<HostFunction> g_by_host;              // those in lifted code's section, by host address
std::uintptr_t g_lifted_begin = 0;
std::uintptr_t g_lifted_end = 0;
std::atomic<bool> g_reporting{false};   // a fault report is being written: other threads wait
thread_local bool t_reporting = false;  // ... by this thread, which faulted again
ReportText g_fault_text;                // the report, while g_reporting is set

void LiftedSection() {
#ifdef _WIN32
    g_lifted_begin = reinterpret_cast<std::uintptr_t>(&biwa_lifted_code_begin);
    g_lifted_end = reinterpret_cast<std::uintptr_t>(&biwa_lifted_code_end);
#else
    g_lifted_begin = reinterpret_cast<std::uintptr_t>(__start_biwa_lifted);
    g_lifted_end = reinterpret_cast<std::uintptr_t>(__stop_biwa_lifted);
#endif
}

// The entry of the lifted function at or below guest `address`, or 0.
std::uint64_t GuestFunctionAt(std::uint64_t address) {
    const auto above = std::ranges::upper_bound(g_functions, address, {}, &BiwaLiftedFunction::address);
    return above == g_functions.begin() ? 0 : std::prev(above)->address;
}

// The block holding `address`, without waiting long for the map's lock: a fault handler's thread
// may hold it already.
std::optional<MemoryInfo> TryQuery(const Kernel& kernel, std::uint64_t address) {
    for (int attempt = 0; attempt < 100; ++attempt) {
        if (std::optional<MemoryInfo> info = kernel.memory().TryQuery(address)) {
            return info;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return std::nullopt;
}

// Whether the guest may read [address, address + size): every page mapped with R.
bool GuestMayRead(std::uint64_t address, std::uint64_t size) {
    const Kernel* const kernel = InstalledKernel();
    if (kernel == nullptr || address + size < address) {
        return false;
    }
    for (std::uint64_t at = address; at < address + size;) {
        const std::optional<MemoryInfo> info = TryQuery(*kernel, at);
        if (!info || info->size == 0 || info->properties.state == MemoryState::kFree ||
            info->properties.state == MemoryState::kInaccessible ||
            (info->properties.permission & kPermissionRead) == 0) {
            return false;
        }
        at = info->base + info->size;
    }
    return true;
}

void AddPermission(ReportText& text, std::uint32_t permission) {
    text.Add((permission & kPermissionRead) != 0 ? "r" : "-")
        .Add((permission & kPermissionWrite) != 0 ? "w" : "-")
        .Add((permission & kPermissionExecute) != 0 ? "x" : "-");
}

// "Normal ---, locked (lent with svcMapMemory or svcCreateTransferMemory), block 0x...-0x..." for
// the block holding `address`.
void AddBlock(ReportText& text, std::uint64_t address) {
    const Kernel* const kernel = InstalledKernel();
    const std::optional<MemoryInfo> info = kernel != nullptr ? TryQuery(*kernel, address) : std::nullopt;
    if (!info) {
        text.Add("no memory map");
        return;
    }
    const MemoryProperties& properties = info->properties;
    const auto state = static_cast<std::size_t>(properties.state);
    if (state < kStateNames.size()) {
        text.Add(kStateNames[state]);
    } else {
        text.Add("state ").Hex(state);
    }
    text.Add(" ");
    AddPermission(text, properties.permission);
    if ((properties.attribute & kAttributeLocked) != 0) {
        text.Add(", locked (lent with svcMapMemory or svcCreateTransferMemory)");
    }
    if ((properties.attribute & kAttributeUncached) != 0) {
        text.Add(", uncached");
    }
    if ((properties.attribute & kAttributePermissionLocked) != 0) {
        text.Add(", permission-locked");
    }
    text.Add(", block ").Hex(info->base).Add("-").Hex(info->base + info->size);
}

void AddSvc(ReportText& text, std::uint32_t imm) {
    text.Add("SVC ").Hex(imm);
    if (const char* name = SvcName(imm)) {
        text.Add(" ").Add(name);
    }
}

void AddRegisters(ReportText& text, const BiwaCpu& c) {
    static constexpr std::array<std::string_view, 31> kNames = {
        "x0 ", "x1 ", "x2 ", "x3 ", "x4 ", "x5 ", "x6 ", "x7 ", "x8 ", "x9 ", "x10", "x11", "x12", "x13", "x14", "x15",
        "x16", "x17", "x18", "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28", "fp ", "lr "};
    for (std::size_t i = 0; i < kNames.size(); ++i) {
        text.Add("  ").Add(kNames[i]).Add(" ").Hex(c.x[i], 16).Add(i % 4 == 3 || i + 1 == kNames.size() ? "\n" : "");
    }
    text.Add("  sp  ").Hex(c.sp, 16).Add("  pc  ").Hex(c.pc, 16).Add("  nzcv ").Hex(c.nzcv >> 28, 1);
    text.Add("  tpidrro_el0 ").Hex(c.tpidrro_el0, 16).Add("\n");
}

// AddWhere, then the lifted function holding the address when no symbol names it.
void AddWhereAndFunction(ReportText& text, std::uint64_t address) {
    if (AddWhere(text, address)) {
        return;
    }
    if (const std::uint64_t function = GuestFunctionAt(address); function != 0 && function != address) {
        text.Add(" (in ");
        AddWhere(text, function);
        text.Add(")");
    }
}

void AddFrame(ReportText& text, std::uint64_t address) {
    text.Hex(address, 16);
    if (address >= kAddressSpace.end()) {
        text.Add(" (host: where the thread started)");
        return;
    }
    text.Add(" ");
    AddWhereAndFunction(text, address);
}

// The registers, backtrace and recent SVCs, after a report's first lines. `exact`: whether `pc` is
// the instruction (else the entry of the lifted function the host was in) and the registers are
// those of that moment (lifted code keeps some in host registers between its calls).
void AddGuestContext(ReportText& text, const BiwaCpu& c, std::uint64_t pc, bool exact) {
    text.Add(exact ? "registers:\n" : "registers, as lifted code last stored them:\n");
    AddRegisters(text, c);
    std::array<std::uint64_t, kMaxFrames> frames{};
    const std::size_t count = Backtrace(c, pc, frames);
    text.Add("backtrace:\n");
    for (std::size_t i = 0; i < count; ++i) {
        text.Add("  #").Decimal(i).Add(i < 10 ? "  " : " ");
        AddFrame(text, frames[i]);
        text.Add(i == 0 && !exact ? " (the function: the instruction is not known)\n" : "\n");
    }
    std::array<SvcRecord, kRecentSvcs> svcs{};
    const std::size_t made = RecentSvcs(svcs);
    text.Add("last SVCs on this thread, oldest first:");
    text.Add(made == 0 ? " none\n" : "\n");
    for (std::size_t i = 0; i < made; ++i) {
        const SvcRecord& svc = svcs[i];
        text.Add("  ");
        AddSvc(text, svc.imm);
        text.Add("(");
        for (std::size_t j = 0; j < svc.arguments.size(); ++j) {
            text.Add(j == 0 ? "" : ", ").Hex(svc.arguments[j]);
        }
        text.Add(")");
        if (svc.returned) {
            text.Add(" -> ").Hex(svc.result & 0xFFFF'FFFF);
        } else {
            text.Add(" did not return");
        }
        text.Add(" at ");
        AddWhere(text, svc.pc - 4);
        text.Add("\n");
    }
}

// "Panic (0x0), address 0x..., size 0x4": svcBreak's arguments.
void AddBreak(ReportText& text, std::uint32_t reason, std::uint64_t address, std::uint64_t size) {
    if (const char* name = BreakReasonName(reason & ~kBreakNotificationOnly)) {
        text.Add(name).Add(" (").Hex(reason).Add(")");
    } else {
        text.Add("reason ").Hex(reason);
    }
    text.Add(", address ").Hex(address).Add(", size ").Hex(size);
}

// What a break's buffer holds: an nn::Result (module, description and the error code the console
// shows) when it is 4 bytes, else its first bytes.
void AddBreakData(ReportText& text, std::uint64_t address, std::uint64_t size) {
    if (size == 0 || !GuestMayRead(address, std::min<std::uint64_t>(size, 32))) {
        return;
    }
    if (size == 4) {
        const auto result = static_cast<std::uint32_t>(sem_read(address, 4));
        const std::uint32_t module = result & 0x1FF;
        const std::uint32_t description = (result >> 9) & 0x1FFF;
        text.Add(": result ").Hex(result).Add(" (module ").Decimal(module).Add(", description ").Decimal(description);
        text.Add(", error code ").Decimal(2000 + module, 4).Add("-").Decimal(description, 4).Add(")");
        return;
    }
    text.Add(": ");
    for (std::uint64_t i = 0; i < std::min<std::uint64_t>(size, 32); ++i) {
        text.Add(i == 0 ? "" : " ").Hex(sem_read(address + i, 1), 2);
    }
    if (size > 32) {
        text.Add(" ...");
    }
}

void AddThread(ReportText& text, std::uint64_t thread) {
    text.Add("biwa: ");
    if (thread != 0) {
        text.Add("thread ").Decimal(thread).Add(": ");
    }
}

const char* FaultName(const platform::Fault& fault) {
    switch (fault.kind) {
        case platform::Fault::Kind::kAccess:
            return "access violation";
        case platform::Fault::Kind::kIllegalInstruction:
            return "illegal instruction";
        case platform::Fault::Kind::kIntegerDivideByZero:
            return "integer division by zero";
        case platform::Fault::Kind::kStackOverflow:
            return "host stack overflow";
        case platform::Fault::Kind::kOther:
            break;
    }
    return "fault";
}

const char* AccessName(platform::Fault::Access access) {
    switch (access) {
        case platform::Fault::Access::kRead:
            return "read of ";
        case platform::Fault::Access::kWrite:
            return "write to ";
        case platform::Fault::Access::kExecute:
            return "execution at ";
        case platform::Fault::Access::kUnknown:
            break;
    }
    return "access to ";
}

}  // namespace

const char* SvcName(std::uint32_t imm) { return imm < kSvcNames.size() ? kSvcNames[imm] : nullptr; }

const char* BreakReasonName(std::uint32_t reason) {
    return reason < kBreakReasons.size() ? kBreakReasons[reason] : nullptr;
}

void WriteBreakNotification(ReportText& text, const BiwaCpu& c, std::uint64_t thread) {
    AddThread(text, thread);
    text.Add("svcBreak notification: ");
    AddBreak(text, static_cast<std::uint32_t>(c.x[0]), c.x[1], c.x[2]);
    text.Add(" at ");
    AddWhere(text, c.pc - 4);
    text.Add("\n");
}

void WriteDebugString(ReportText& text, const BiwaCpu& c, std::uint64_t thread) {
    AddThread(text, thread);
    const std::uint64_t address = c.x[0];
    const std::uint64_t size = c.x[1];
    const std::uint64_t shown = std::min(size, kDebugStringMax);
    if (!GuestMayRead(address, shown)) {
        text.Add("svcOutputDebugString of ")
            .Hex(size)
            .Add(" bytes at ")
            .Hex(address)
            .Add(", which the guest may not read\n");
        return;
    }
    text.Add("guest says: ");
    std::uint64_t end = shown;
    while (end > 0 && sem_read(address + end - 1, 1) == '\n') {
        --end;
    }
    for (std::uint64_t i = 0; i < end; ++i) {
        const auto byte = static_cast<std::uint8_t>(sem_read(address + i, 1));
        if (byte < 0x20 && byte != '\n' && byte != '\t') {
            text.Add("\\x").Hex(byte, 2);
        } else {
            const char character = static_cast<char>(byte);
            text.Add({&character, 1});
        }
    }
    if (size > shown) {
        text.Add(" ... (").Hex(size).Add(" bytes)");
    }
    text.Add("\n");
}

void RecordSvcStart(const BiwaCpu& c, std::uint32_t imm) {
    SvcRing& ring = t_svcs;
    SvcRecord& record = ring.records[ring.count % kRecentSvcs];
    record.pc = c.pc;
    std::copy_n(c.x, record.arguments.size(), record.arguments.begin());
    record.result = 0;
    record.imm = imm;
    record.returned = false;
    ++ring.count;
}

void RecordSvcEnd(const BiwaCpu& c) {
    SvcRing& ring = t_svcs;
    if (ring.count != 0) {
        SvcRecord& record = ring.records[(ring.count - 1) % kRecentSvcs];
        record.result = c.x[0];
        record.returned = true;
    }
}

std::size_t RecentSvcs(std::span<SvcRecord, kRecentSvcs> out) {
    const SvcRing& ring = t_svcs;
    const std::size_t count = std::min<std::uint64_t>(ring.count, kRecentSvcs);
    for (std::size_t i = 0; i < count; ++i) {
        out[i] = ring.records[(ring.count - count + i) % kRecentSvcs];
    }
    return count;
}

void ForgetRecentSvcs() { t_svcs.count = 0; }

RunningGuest::RunningGuest(BiwaCpu& c) : outer_(t_running) { t_running = &c; }
RunningGuest::~RunningGuest() { t_running = outer_; }
BiwaCpu* RunningCpu() { return t_running; }

ReportText& ReportText::Add(std::string_view text) {
    const std::size_t count = std::min(text.size(), buffer_.size() - size_);
    std::ranges::copy(text.substr(0, count), buffer_.begin() + static_cast<std::ptrdiff_t>(size_));
    size_ += count;
    return *this;
}

ReportText& ReportText::Hex(std::uint64_t value) {
    std::array<char, 18> digits{'0', 'x'};
    const auto end = std::to_chars(digits.data() + 2, digits.data() + digits.size(), value, 16).ptr;
    return Add({digits.data(), static_cast<std::size_t>(end - digits.data())});
}

ReportText& ReportText::Hex(std::uint64_t value, int digits) {
    std::array<char, 16> text{};
    const auto end = std::to_chars(text.data(), text.data() + text.size(), value, 16).ptr;
    const auto length = static_cast<int>(end - text.data());
    for (int i = length; i < digits; ++i) {
        Add("0");
    }
    return Add({text.data(), static_cast<std::size_t>(length)});
}

ReportText& ReportText::Decimal(std::uint64_t value, int digits) {
    std::array<char, 20> text{};
    const auto end = std::to_chars(text.data(), text.data() + text.size(), value).ptr;
    const auto length = static_cast<int>(end - text.data());
    for (int i = length; i < digits; ++i) {
        Add("0");
    }
    return Add({text.data(), static_cast<std::size_t>(length)});
}

void SetReportGame(std::span<const BiwaModule> modules, std::span<const BiwaLiftedFunction> functions,
                   std::span<const BiwaSymbol> symbols) {
    g_modules = modules;
    g_functions = functions;
    g_symbols = symbols;
    LiftedSection();
    g_by_host.clear();
    for (const BiwaLiftedFunction& function : functions) {
        const auto host = reinterpret_cast<std::uintptr_t>(function.function);
        if (host >= g_lifted_begin && host < g_lifted_end) {
            g_by_host.push_back({.host = host, .guest = function.address});
        }
    }
    std::ranges::sort(g_by_host, {}, &HostFunction::host);
}

std::uint64_t FunctionSymbol(std::string_view name) {
    const auto found = std::ranges::find_if(
        g_symbols, [&](const BiwaSymbol& symbol) { return symbol.name != nullptr && symbol.name == name; });
    return found == g_symbols.end() ? 0 : found->address;
}

std::uint64_t LiftedFunctionAt(std::uintptr_t pc) {
    if (pc < g_lifted_begin || pc >= g_lifted_end) {
        return 0;
    }
    const auto above = std::ranges::upper_bound(g_by_host, pc, {}, &HostFunction::host);
    return above == g_by_host.begin() ? 0 : std::prev(above)->guest;
}

bool AddWhere(ReportText& text, std::uint64_t address) {
    const auto module = std::ranges::find_if(
        g_modules, [&](const BiwaModule& m) { return address >= m.base && address - m.base < m.size; });
    if (module == g_modules.end()) {
        text.Hex(address);
        return false;
    }
    text.Add(module->name).Add("+").Hex(address - module->base);
    const auto above = std::ranges::upper_bound(g_symbols, address, {}, &BiwaSymbol::address);
    if (above != g_symbols.begin()) {
        const BiwaSymbol& symbol = *std::prev(above);
        const std::uint64_t offset = address - symbol.address;
        if (symbol.name != nullptr && (offset < symbol.size || offset == 0)) {
            text.Add(" [").Add(symbol.name);
            if (offset != 0) {
                text.Add("+").Hex(offset);
            }
            text.Add("]");
            return true;
        }
    }
    return false;
}

std::size_t Backtrace(const BiwaCpu& c, std::uint64_t pc, std::span<std::uint64_t> out) {
    std::size_t count = 0;
    if (out.empty()) {
        return 0;
    }
    out[count++] = pc;
    std::uint64_t fp = c.x[29];
    bool record = fp != 0 && fp % 8 == 0 && GuestMayRead(fp, 16);
    const std::uint64_t lr = c.x[30];
    const std::uint64_t saved = record ? sem_read(fp + 8, 8) : 0;
    const std::uint64_t function = GuestFunctionAt(pc);
    if (lr != 0 && lr != saved && count < out.size() && (function == 0 || GuestFunctionAt(lr) != function)) {
        out[count++] = lr;  // not saved yet: a leaf, or before the function's frame record
    }
    while (record && count < out.size()) {
        const std::uint64_t next = sem_read(fp, 8);
        const std::uint64_t ret = sem_read(fp + 8, 8);
        if (ret == 0) {
            break;
        }
        out[count++] = ret;
        record = next > fp && next % 8 == 0 && GuestMayRead(next, 16);
        fp = next;
    }
    return count;
}

void WriteStopReport(ReportText& text, const GuestStop& stop, const BiwaCpu& c, std::uint64_t thread) {
    AddThread(text, thread);
    std::uint64_t at = stop.pc;
    switch (stop.kind) {
        case GuestStop::Kind::kTrap: {
            const bool readable = GuestMayRead(stop.pc, 4);
            const auto word = readable ? static_cast<std::uint32_t>(sem_read(stop.pc, 4)) : 0;
            switch (stop.detail) {
                case BIWA_TRAP_BREAKPOINT:
                    text.Add("guest breakpoint");
                    if (readable) {
                        text.Add(" BRK #").Hex((word >> 5) & 0xFFFF);
                    }
                    break;
                case BIWA_TRAP_UNDEFINED:
                    text.Add("undefined instruction");
                    if (readable) {
                        text.Add(" ").Hex(word, 8);
                    }
                    break;
                case BIWA_TRAP_ALIGNMENT:
                    text.Add("alignment fault: an exclusive or ordered access that is not naturally aligned");
                    break;
                case BIWA_TRAP_PC_ALIGNMENT:
                    text.Add("branch to an address that is not a multiple of 4");
                    break;
                default:
                    text.Add("guest trap ").Decimal(stop.detail);
                    break;
            }
            break;
        }
        case GuestStop::Kind::kSupervisorCall:
            AddSvc(text, stop.detail);
            text.Add(" is not implemented");
            at = stop.pc - 4;
            break;
        case GuestStop::Kind::kResume:
            text.Add("resume at a landing pad or setjmp return with no call of its SP (").Hex(c.sp).Add(") to take it");
            break;
        case GuestStop::Kind::kInfo:
            text.Add("svcGetInfo type ").Decimal(stop.detail);
            if (stop.detail < kInfoNames.size() && kInfoNames[stop.detail] != nullptr) {
                text.Add(" (").Add(kInfoNames[stop.detail]).Add(")");
            }
            text.Add(" is not reported yet");
            at = stop.pc - 4;
            break;
        case GuestStop::Kind::kIpc:
        case GuestStop::Kind::kUnsupported:
        case GuestStop::Kind::kNvn:
            text.Add(stop.subject);
            at = stop.pc - 4;
            break;
        case GuestStop::Kind::kBreak:
            text.Add("svcBreak ");
            AddBreak(text, stop.detail, c.x[1], c.x[2]);
            AddBreakData(text, c.x[1], c.x[2]);
            at = stop.pc - 4;
            break;
        case GuestStop::Kind::kExit:
        case GuestStop::Kind::kExitThread:
            text.Add(stop.what());
            break;
    }
    text.Add(" at ");
    AddWhereAndFunction(text, at);
    text.Add("\n");
    AddGuestContext(text, c, at, true);
}

platform::FaultAction ReportFault(const platform::Fault& fault, bool first_chance, int& exit_code) {
    BiwaCpu* const c = RunningCpu();
    const std::uint64_t lifted = LiftedFunctionAt(fault.host_pc);
    const std::uint64_t guest_address = fault.address - SEM_GUEST_OFFSET;
    const bool guest_access =
        fault.kind == platform::Fault::Kind::kAccess && fault.address_known && guest_address < kAddressSpace.end();
    const bool guest = c != nullptr && (lifted != 0 || guest_access);
    if (!guest && (first_chance || c == nullptr)) {
        return platform::FaultAction::kPass;  // a frame's handler may take it; or no guest is involved
    }
    if (t_reporting) {
        platform::WriteError("biwa: the fault report faulted\n");
        exit_code = kExitStopped;
        return platform::FaultAction::kEnd;
    }
    // One report at a time: another thread faulting meanwhile waits for the process to end.
    while (g_reporting.exchange(true)) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    t_reporting = true;
    ReportText& text = g_fault_text;
    text.Clear();
    AddThread(text, CurrentThreadId());
    if (guest_access) {
        text.Add("guest data abort: ").Add(AccessName(fault.access)).Hex(guest_address).Add(" (");
        AddBlock(text, guest_address);
        text.Add(")");
    } else {
        text.Add("host ").Add(FaultName(fault));
        if (fault.kind == platform::Fault::Kind::kAccess) {
            text.Add(fault.address_known ? ", host address " : ", a non-canonical address");
            if (fault.address_known) {
                text.Hex(fault.address);
            }
        }
    }
    text.Add("\n  ");
    if (lifted != 0) {
        text.Add("in lifted code of ");
        AddWhere(text, lifted);
        text.Add(" (host pc ").Hex(fault.host_pc).Add("); lifted code does not track the guest pc\n");
    } else {
        text.Add("at ");
        AddWhere(text, c->pc);
        text.Add(" (host pc ").Hex(fault.host_pc).Add(guest ? ", the interpreter or the runtime)\n" : ")\n");
    }
    AddGuestContext(text, *c, lifted != 0 ? lifted : c->pc, lifted == 0);
    platform::WriteError(text.view());
    if (guest) {
        exit_code = kExitStopped;
        return platform::FaultAction::kEnd;
    }
    t_reporting = false;
    g_reporting.store(false);
    return platform::FaultAction::kPass;  // a host crash outside guest code: the host's report follows
}

void InstallFaultReports() { platform::InstallFaultHandler(ReportFault); }

}  // namespace biwa::rt
