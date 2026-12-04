# 05 — Runtime OS

The runtime library, linked into each game executable, plays the part of Horizon for one game process: it maps the modules, owns the guest address space and threads, answers SVCs, and serves IPC.

## Level: SVCs and IPC, with NVN at its API

| Option | For Biwa |
|---|---|
| Re-implement SDK functions (`nn::fs::…`, `nn::os::…`) | Rejected as the main level: tens of thousands of SDK functions, and their symbols and versions differ per game. Used selectively instead, as takeovers |
| **Kernel SVCs + IPC services** | **Chosen.** About 50 SVCs and a documented, stable IPC surface shared by every game. The game's own SDK code runs recompiled, IPC marshalling included |
| Emulate the GPU (nvdrv + Maxwell command streams) | Rejected: a full GPU emulator. NVN is replaced at its API instead ([06](06-gpu-nvn-vulkan.md)) |

SVCs and IPC are the backbone because the game's own SDK then runs unchanged. On top of it, **takeovers** (a guest function replaced by host code) are a normal tool of ports wherever they pay off: `nvnBootstrapLoader` in the core; in ports, hot library functions (`memcpy`, `memset`), middleware inside the game (movie and audio decoders, compression), and long-tail SDK calls whose services are not worth implementing for one game. A takeover names its function by dynamic symbol, or by module and offset for functions without one ([10](10-game-bring-up.md)).

## Guest address space

Guest addresses are host addresses, so generated code accesses memory with no translation ([04](04-cpu-recompiler.md)).

- At start-up, in the executable's first TLS callback (before its own threads start, and before most injected DLLs arrive), the runtime reserves one window of **64 GiB at `0x10_0000_0000`**. The callback sits in the same object as the function the runtime calls for the window, so the linker keeps it although the runtime is a static library; a test checks that it ran before `main`. It lies inside a 39-bit address space, as a Switch application's does, and away from where Windows places images and heaps, as long as the executable does without high-entropy ASLR: with it, Windows starts the process's first allocations (stack, heap) at a random place in its first TiB, now and then inside the window, before any code of the executable runs. Executables with the runtime are linked without it (`--disable-high-entropy-va`; the images themselves are still placed at random), and a test checks the flag. If the reservation fails, Biwa stops and says so.
- Linux test builds with AddressSanitizer cannot have that range (ASan reserves it), so they place the window elsewhere and the memory accessors add the difference ([04](04-cpu-recompiler.md)). Only tests do this.
- Inside it, pages are committed, decommitted and protected at 4 KiB granularity (`VirtualAlloc` with `MEM_COMMIT`, `VirtualFree` with `MEM_DECOMMIT`, `VirtualProtect`; never `MEM_RELEASE` on part of the reservation), matching Horizon's page size (`biwa/platform/virtual_memory.h`; `mmap` and `mprotect` on Linux, for tests).
- The kernel keeps what each page is in memory blocks, as Horizon does: state, permission, attribute, and the counts of IPC and device mappings (`biwa/rt/memory_map.h`). Neighbouring pages whose properties are all equal form one block, except where a mapping starts, so two mappings side by side stay two blocks. `svcQueryMemory` answers from them; the state it reports is the low byte of the kernel's state, as in Horizon. The blocks cover Horizon's whole 39-bit address space, from 0 to 2^39, as rtld's walk over it with `svcQueryMemory` expects: pages outside the window are `Free` (nothing maps them, since every region lies inside the window), and an address from 2^39 up is one `Inaccessible` block to the end of the 64-bit range, so the walk's next address wraps to 0.
- `svcGetInfo` reports Horizon's regions from the table below, so the SDK lays itself out inside the window: the ASLR region (`InfoType` 12 / 13) is the whole window, and the heap (4 / 5), alias (2 / 3) and stack (14 / 15) regions lie inside it without overlapping (`biwa/rt/address_space.h`).

| Region | Offset in the window | Size | Holds |
|---|---|---|---|
| Code | 0 | 4 GiB | `rtld`, `main`, `subsdk*`, `sdk`, in Horizon's load order, one after another on page boundaries as Horizon's loader places them |
| NRO | 4 GiB | 4 GiB | NROs, each at a fixed slot from its build ID (`nro/slots.json`) |
| Heap | 8 GiB | 8 GiB | `svcSetHeapSize` |
| Alias | 16 GiB | 16 GiB | `svcMapPhysicalMemory` |
| Stack | 32 GiB | 2 GiB | The main thread's stack; thread stacks the SDK maps with `svcMapMemory` |
| Kernel-owned | 34 GiB | rest | TLS pages, the runtime's own guest-visible data; shared memory where the process maps it |

The memory SVCs follow Horizon's `KPageTableBase` (Atmosphère's kernel as the reference), with its checks in its order and the results it gives; what each state allows (reprotecting, aliasing, attribute changes, permission locking) is the kernel's own state value (`KernelState` in `biwa/rt/memory_map.h`):

- `svcSetHeapSize` takes 2 MiB steps below 8 GiB (`InvalidSize`) and grows the heap from the heap region's start up to what the code and the main thread's stack leave of the process's memory (`OutOfMemory`); growing past what the process has left after its physical memory is `LimitReached`. New pages are zeroed `Normal` read-write; shrinking takes back only plain heap pages (`Normal`, read-write, no attribute; otherwise `InvalidCurrentMemory`).
- `svcSetMemoryPermission` sets None, R or RW (`InvalidNewMemoryPermission` for anything else) on pages whose state may be reprotected and that carry no attribute, and the host pages get the same protection.
- `svcSetMemoryAttribute` sets and clears `Uncached` and only sets `PermissionLocked` (`InvalidCombination` otherwise), where the state allows each; the blocks of the range may differ in those attributes but in nothing else. Pages permission-locked cannot be reprotected.
- `svcMapPhysicalMemory` / `svcUnmapPhysicalMemory` work in the alias region (`InvalidMemoryRegion` elsewhere) and only for a process with a system resource in its NPDM (`InvalidState`). Mapping fills the free pages of the range with zeroed `Normal` read-write pages and counts only those against the process's memory; unmapping frees the `Normal` pages and refuses a range holding anything else.
- `svcGetInfo`'s used memory (7) is the code, the `Normal` pages (heap and physical memory), the main thread's stack and the system resource the NPDM reserves, as Horizon counts it (`GetUsedUserPhysicalMemorySize`); the heap's and physical memory's limit counts the same. The system resource's size (16) is reported, and the non-system sizes leave it out: the total (21) is the process's memory less the resource, the used (22) all but the resource. The alias region's extra size (28) is 0: Horizon gives one only to processes made for its address sanitizer. What the resource holds (17) is not reported yet.

Mapping without page aliasing:

- `svcMapMemory` lends pages that may be aliased (read-write, no attribute) to a free range of the stack region, as the SDK does for thread stacks: the source stays in its state with no permission and the `Locked` attribute, and the destination is `Stack` read-write. The source cannot be reached while it is lent, so Biwa **moves** the bytes (commit destination, copy, decommit source) and moves them back on `svcUnmapMemory`. No shared views are needed, which also avoids Windows' 64 KiB view granularity. Unmapping wants the pages that were lent, page for page (part of them is fine), and is `InvalidMemoryRegion` for any other; lent pages stay apart from the block before them until they are returned, as Horizon's blocks do.
- Shared memory (a service's `KSharedMemory`, such as `time:u`'s clocks, `hid`'s and the fonts') is mapped with `svcMapSharedMemory` where Horizon allows it: Free pages of the memory's size in the ASLR region outside the heap and alias regions, with the permission the memory allows (R for an application, or RW); its pages are then `Shared`. Biwa keeps one copy of the bytes, so it does not need Windows' file views (which cannot go inside the window's reservation): the guest's pages are committed in place with the bytes, and go back to the memory when they are unmapped. Closing a memory's handles leaves it mapped. A memory is mapped at one address at a time; a second mapping stops with a report. A service that changes its memory while it is mapped will write the guest's pages; none does yet.
- Transfer memory (`svcCreateTransferMemory`) stays where the process has it: pages that may be transferred (`Normal`, `CodeData`, `AliasCodeData`), read-write with no attribute, are `Locked` with the permission the process keeps (None, R or RW; the host pages get the same protection) until the memory's last reference goes, the process's handles and any a service keeps; then they are read-write again. While locked they cannot be reprotected, lent again or given back by shrinking the heap.
- Host services read and write shared and transfer memory directly at their guest addresses. Transfer memory the process keeps no access to, or reads only, is protected on the host too, so a service that must use those pages will lift the protection for that under the kernel's lock; none does yet.
- For the GPU, pages the guest writes in memory pools Biwa mirrors are tracked ([06](06-gpu-nvn-vulkan.md)): with `MEM_WRITE_WATCH` (`GetWriteWatch`) or with page protection and the exception handler, whichever does not lose a write that races with the reset.

## Loader and boot

1. Read `manifest.json`, `npdm.json` and the port's runtime settings (built into the executable).
2. Map each module from `modules/<name>.bin` at its address. The build IDs must match the ones the executable was lifted from; otherwise Biwa stops and says which module changed. The port's patches are then written into the image, as they were before lifting, so the interpreter, `--interp` and `--compare` run the words the lifted code was made from. Only then do the segments get Horizon's permissions, which svcQueryMemory reports and rtld looks at: `.text` code memory R-X, `.rodata` code memory R--, `.data` and `.bss` code data RW-; host pages of `.text` and `.rodata` become read-only. Guest code is never executed from these pages; they exist for data reads, the interpreter and the unwinder (`biwa/rt/loader.h`).
3. Register the executable's function table with dispatch. Code it does not cover runs on the interpreter.
4. Start the process as Horizon's `KProcess::Run` does (`Kernel::StartMainThread`): the process-local region (the first 0x200 bytes of a thread-local page in the kernel-owned region), the main thread's stack of the NPDM's size in the stack region between four guard pages on each side, then the main thread with the NPDM's priority and ideal core, its zeroed thread-local region (the page's next 0x200 bytes) and its handle, the first in the table, also written at 0x110 of that region. `x0` = 0, `x1` = that handle, `sp` = the stack's top, `TPIDRRO_EL0` = the region; entry = `rtld`'s entry, the start of its `.text`. `rtld` (recompiled) walks the address space with `svcQueryMemory` from address 0, relocates every module it finds and starts the SDK and `main`. `svcExitProcess` ends the run.

## Threads

- Each guest thread is a host thread with a large reserved host stack (256 MiB, `CreateThread` with `STACK_SIZE_PARAM_IS_A_RESERVATION`, committed on use), because recompiled calls nest on the host stack as well as the guest one. Address space is plentiful; committed memory is not.
- Each thread gets Horizon's 0x200-byte thread-local region in the kernel-owned region, and `TPIDRRO_EL0` points at it from the thread's first instruction. The IPC message uses its first 0x100 bytes; the SDK keeps its own thread data at the end.
- `svcCreateThread` checks the core and priority against the NPDM's (`InvalidCoreId`, `InvalidPriority`; core -2 is the process's ideal core) and makes the thread with its own thread-local region holding its handle at 0x110, as Horizon writes it; the thread waits, created, until `svcStartThread`, then runs from its entry with `x0` = its argument and `sp` = its stack top (`InvalidState` for a second start). `svcExitThread` ends it, as does its entry returning. The process ends with `svcExitProcess`, or when the main thread has exited and every other thread after it. Thread handles take the current thread's pseudo-handle wherever Horizon does; `svcGetCurrentProcessorNumber` reports the thread's ideal core, since Windows places threads where it likes (`biwa/rt/kernel.h`).
- Horizon priorities 0–63 map onto Windows thread priorities in bands. Core masks and ideal cores are stored and reported; Windows schedules freely.
- Optional **core model** for games that depend on Horizon's same-core behaviour: one lock per guest core, so only one guest thread per core runs at a time, handed over by priority. Off by default; a port's profile turns it on.
- `svcSleepThread`: 0 / −1 / −2 yield (`SwitchToThread`); otherwise a high-resolution waitable timer.
- `SetThreadActivity` (pause) and `GetThreadContext3` need a stopped thread whose registers and pc are all in `BiwaCpu`. Lifted code cannot be stopped at any instruction, so a port that needs them (garbage collectors that stop the world do) turns on **safepoints**: lifted code checks a per-thread flag at function entries and loop back edges, writes its state back and parks there. Off by default, since it costs a check on every loop; without it these SVCs stop with a report.

## Synchronisation

Implemented to Horizon's exact rules (Atmosphère's kernel is the reference for behaviour):

- Mutexes in guest memory: owner handle plus the waiters bit `0x40000000`; `svcArbitrateLock` / `svcArbitrateUnlock`. The guest takes and gives the word with exclusives and calls the kernel only when others wait, so the kernel reads and writes it with host atomics. `svcArbitrateLock` waits only if the word still holds the owner with the waiters bit; otherwise it returns at once and the guest tries again. Unlocking hands the mutex straight to the highest-priority waiter (first come among equals): the word gets its tag, with the waiters bit if others still wait, and they now wait on it; `0` only when none waits. A mutex's owner inherits the highest priority among its waiters, as `svcGetThreadPriority` reports.
- Condition variables: `svcWaitProcessWideKeyAtomic` / `svcSignalProcessWideKey`. The wait releases the mutex as an unlock does and sets the variable's word to 1 (waiters) under the kernel's lock, so no signal is lost in between. A signal wakes waiters by priority (all for a count of 0 or less) and gives each the mutex: it takes it when free, or else becomes its waiter, so it returns holding it. A timeout (a zero one included, after the mutex is released) returns `TimedOut` without the mutex, as in Horizon; the SDK takes it back. The word goes back to 0 when no waiter is left.
- Address arbiter: `svcWaitForAddress` (wait if less than, decrement and wait if less than, wait if equal, wait if equal on 64 bits) and `svcSignalToAddress` (signal, signal and increment if equal, signal and modify by waiting count if equal), as Horizon's `KAddressArbiter`: words compared as signed 32-bit values; a comparison that does not hold is `InvalidState` and leaves the word; the decrement happens with the comparison, before a zero timeout returns `TimedOut`; increments and decrements wrap. The modify signal writes value − 1 when it wakes every waiter there is, the value when some stay, value + 1 when none waits. Waiters wake by priority, first come among equals, on a queue of their own (no priority inheritance).
- One host wait table keyed by guest address, with priority-ordered wake-ups as Horizon does them.
- `svcWaitSynchronization` over events, threads and sessions, with timeouts and `svcCancelSynchronization`; with no handles it is a sleep that cancellation can end. Its checks come in Horizon's order: an object already signaled (the lowest index; duplicates are allowed), then a zero timeout (`TimedOut`), then a cancellation that came while the thread was not waiting (`Cancelled`, and it is spent). Otherwise the index is that of the first object to signal. The objects are held for the wait, so a handle closed meanwhile does not end what it named. Events are manual-reset: the writable handle signals and clears, the readable one is waited on, `svcClearEvent` takes either and always succeeds, `svcResetSignal` takes the readable one and fails with `InvalidState` when it was not signaled. A thread is signaled once it exits.

## Handles and objects

Per-process handle table with generation bits; pseudo-handles `0xFFFF8000` (current thread) and `0xFFFF8001` (current process). Handles have Horizon's values, since the SDK keeps them (a thread's handle tags the mutexes it owns): the entry's index in bits 0–14 and a serial number from 1 in bits 15–29, entries taken from the top of the table down, the table's size from the NPDM (`biwa/rt/handles.h`). Objects: thread, process, readable / writable event, client session, shared memory, transfer memory, and the few device objects nvdrv needs.

## SVCs

| Group | SVCs (id) |
|---|---|
| Memory | SetHeapSize (0x01), SetMemoryPermission (0x02), SetMemoryAttribute (0x03), MapMemory (0x04), UnmapMemory (0x05), QueryMemory (0x06), MapSharedMemory (0x13), UnmapSharedMemory (0x14), CreateTransferMemory (0x15), MapPhysicalMemory (0x2C), UnmapPhysicalMemory (0x2D) |
| Threads | CreateThread (0x08), StartThread (0x09), ExitThread (0x0A), SleepThread (0x0B), Get/SetThreadPriority (0x0C / 0x0D), Get/SetThreadCoreMask (0x0E / 0x0F), GetCurrentProcessorNumber (0x10), GetThreadId (0x25), SetThreadActivity (0x32), GetThreadContext3 (0x33) |
| Sync | SignalEvent (0x11), ClearEvent (0x12), ResetSignal (0x17), WaitSynchronization (0x18), CancelSynchronization (0x19), ArbitrateLock / Unlock (0x1A / 0x1B), WaitProcessWideKeyAtomic (0x1C), SignalProcessWideKey (0x1D), WaitForAddress (0x34), SignalToAddress (0x35), CreateEvent (0x45) |
| IPC | ConnectToNamedPort (0x1F), SendSyncRequest (0x21), SendSyncRequestWithUserBuffer (0x22), CloseHandle (0x16) |
| Info, debug | ExitProcess (0x07), GetSystemTick (0x1E), GetProcessId (0x24), Break (0x26), OutputDebugString (0x27), GetInfo (0x29) |

`svcBreak` that only notifies a debugger (reason bit 31: an NRO loaded or unloaded) is logged and returns, with the registers as they were, as Horizon's does when no debugger is attached; any other break ends the process, so it stops with a report of its reason, address and size, and the `nn::Result` there when the size is 4 (where the SDK's aborts put it: module, description and the console's error code `2xxx-yyyy`). `svcOutputDebugString` logs the guest's text (the first 4 KiB) and returns success, as a retail console does without logging anything. Any other SVC, or a `GetInfo` type Horizon answers that Biwa does not report yet, stops with a report; types Atmosphère's kernel does not answer either return `InvalidEnumValue`, as there. The NPDM's SVC mask is checked too: a game calling an SVC it was not granted is a Biwa bug.

## IPC

The transport (HIPC, `biwa/rt/hipc.h`) is kept apart from the two protocols on top of it (CMIF and TIPC, `biwa/rt/ipc.h`).

- **The message** lives in the first 0x100 bytes of the thread-local region (`svcSendSyncRequest`), or in the guest's own buffer (`svcSendSyncRequestWithUserBuffer`, checked as Horizon checks it: the address page-aligned or `InvalidAddress`, the size page-aligned and not 0 or `InvalidSize`, the pages read-write or `InvalidCurrentMemory`, then the handle).
- **HIPC:** two header words; the special header with the client's process ID (which the kernel fills in, `0x81`) and the handles copied and moved; the pointer (X), send (A), receive (B) and exchange (W) descriptors, each with the high bits of its address and size where it keeps them; the raw data; the receive list (C): none, the message buffer, one entry, or n − 2 entries for a type n above 2, at the header's offset when it gives one and right after the raw data otherwise. Before the server sees a request, the kernel checks every buffer against the client's memory (A and X readable, B and C writable, W both: `InvalidCurrentMemory` otherwise) and translates the handles: a copied one may be the current thread's or process's pseudo-handle, which the service gets as that thread or the process; a moved one may not, and leaves the client's table; handle 0 passes as no object; any other handle that names nothing makes the call `InvalidHandle`.
- **Sessions:** a session is the client's and the server's session in one, a kernel object holding the service object it was opened to. A request is served synchronously on the calling guest thread, one at a time per session; a service that must block (for example waiting for audio) blocks that thread, as the real call would. A close message (CMIF 2, TIPC 15) closes the session: that call and any later one on the handle return `SessionClosed`, and `svcCloseHandle` frees it.
- **CMIF:** requests are message type 4 (6 with a context token), control 5 (7), close 2. The payload starts at the message's first 16-byte boundary: `SFCI`, version, command ID and token, then the parameters; the reply has `SFCO`, version, result and token, then the outputs. The reply's handles are its copied ones, then the objects it gives out (each a new session, moved), then its moved ones. Once a session is a domain, each request starts with the domain's 16-byte header (send or close, the object ID, the data's size), each reply with the count of objects it gives out, whose IDs follow the outputs, and objects given out join the domain instead of becoming sessions. Control commands: ConvertCurrentObjectToDomain (the session's object becomes ID 1), CopyFromCurrentDomain, CloneCurrentObject and CloneCurrentObjectEx (to a session that is not a domain), QueryPointerBufferSize.
- **TIPC** (`sm:`, which the SDK of newer system versions speaks): the message type is the command ID + 16; the raw data is the parameters as they are; the reply keeps the request's message type and its raw data is the result, then the outputs. No header, no 16-byte alignment, no domains.
- **Services** are C++ classes (`ServiceObject`): `Invoke` switches on the command ID and gets the parameters, buffers (by kind, or auto-select: the send or receive buffer when the client gave it a size, else the pointer or receive-list one), handles and the client's process ID from an `IpcContext`, which collects the result, outputs, handles and objects of the reply. Pointer data for the client goes into its receive list entry, and the reply's pointer descriptor says where, as the kernel's copy does. The same class serves both protocols.
- **Fail fast:** an unknown named port, a service `sm:` does not have (Horizon's `sm:` would make the client wait for it to register; nothing registers later in Biwa), an unknown command or control command, and a message that does not hold together each stop with a report naming the port, service, protocol and command, and the guest caller.

## Services

Services are implemented on demand: command by command, as the games of ports reach them, each behaving as on the console so the next game can use it too. A command not implemented yet stops with a report; a port may list commands its game can safely have accepted (logged each time). The table is the set expected first: what games commonly use at boot and in play. "Real" means behaves as on the console; "offline" means answers the way a console without network or that hardware would.

| Service | Level | Notes |
|---|---|---|
| `sm:` | Real | CMIF and TIPC: RegisterClient, GetServiceHandle (the name checked as Horizon's `sm:` checks it; `InvalidClient` before RegisterClient; `NotAllowed` for a service the NPDM's service access control does not list, which the SDK relies on when it tries the privileged `pctl:*`), DetachClient |
| `fsp-srv` | Real | RomFS from `romfs.bin`; DLC by data ID from `aoc/`; save data as a host folder (`save/`), with commit semantics; no SD card |
| `hid` | Real | Shared memory layout, Pro Controller and handheld; [08](08-audio-input-media.md) |
| `appletOE` and its interfaces | Real | Operation mode (docked by default), focus, message queue, launch parameters, desired language, `EnsureSaveData`; software keyboard and error applet later. So far what the SDK's `nn::oe::Initialize` uses: the application proxy and its interfaces, the message event with the launch's first message (focus changed, in focus), the operation and performance modes, the applet resource user ID (the process ID), foreground rights, focus handling, and the never-signaled suspended-tick and GPU-error events; then, from an application's main, the mode change notifications, the restart message and `LockExit`, accepted with nothing to show (neither mode changes while the game runs, and nothing closes or restarts it from outside yet) |
| `apm` | Real | The performance mode follows the docked state (Boost docked, Normal handheld); the configuration a game sets for each mode is the system's, as on the console |
| `acc:u0` | Real | One user, named in the config |
| `set`, `set:sys` | Real | Language, region, reported system version |
| `time:u` | Real | System clock from the host's UTC, steady clock, time zone rules. So far GetTimeZoneService (with no command yet) and the shared memory the SDK reads the clocks from: the steady clock counting with the 19.2 MHz counter, the user and network clocks on the host's UTC, all on one random clock source ID, automatic correction off |
| `pl:u` | Real | Shared fonts: from the player's own system dump, or open replacement fonts whose licences are checked first |
| `audren:u`, `audout:u`, `hwopus` | Real | [08](08-audio-input-media.md) |
| `vi:u` / `vi:m` | Minimal | Displays, layers, the vsync event; presentation itself belongs to Biwa's NVN window. `IHOSBinderDriver` only as far as the SDK uses it before `nvnWindowInitialize` (`AdjustRefcount`, `GetNativeHandle`, and the parcels traces show); no buffer queue |
| `nvdrv` | Minimal | Only what the SDK's graphics initialisation calls before NVN takes over |
| `aoc:u` | Real | DLC count, list, prepare, change event (so far only the session, which the SDK's initialization gets) |
| `nifm`, `bsd:u`, `sfdnsres`, `ssl`, `friends`, `bcat` | Offline | No network |
| `nfp:user`, `irs`, `ldn` | Offline | No amiibo, IR camera or local wireless |
| `lm` | Real | OpenLogger; `ILogger::Log` writes each packet to Biwa's log as one line (severity, text, file, line, function); SetDestination accepted |
| `pctl` | Real | No parental controls set, so nothing is restricted. So far CreateServiceWithoutInitialize and the service's Initialize |
| `ectx:aw` | Accept | The SDK's error contexts, which no error report keeps. So far only the session (made a domain) |
| `prepo`, `caps:su`, `erpt`, `mm:u`, `psm` | Accept | Answer success |
| `fatal:u` | Real | Stop with the game's error code and a guest backtrace |

## Reported system

The system version Biwa reports is configurable and starts at the content meta's required system version or newer. It decides, among other things, which `sm:` protocol and HID shared memory layout the SDK uses, so services follow it.

What the console reports about itself is kept in one place, the kernel's system state (`biwa/rt/system.h`), so that the services answering from it agree: the console is docked by default, so `apm` reports the performance mode Boost and `appletOE` the operation mode docked and the same performance mode; `apm`'s performance configurations are kept there too.

## Open questions

- Which games need the core model; decided per game from traces.
- The shared font source: a system dump step in `biwa extract`, or replacement fonts (licence check first).
- Exact `nvdrv` surface the SDK touches before `nvnBootstrapLoader`.
