# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 Biwa contributors

# What the reports of guest.stops.<case> (stops_main.c) must show, as CMake regular expressions
# (check_stop.cmake): every report has the registers, a backtrace and the thread's last SVCs; on the
# main thread, the backtrace goes through main's Level1 and Level2 (stop_deep: at least four
# frames, the stop, Stop, Level2 and Level1).
set(stop_common
    "registers"
    "\n  x0  [0-9a-f]+  x1  [0-9a-f]+"
    "\n  sp  [0-9a-f]+  pc  [0-9a-f]+  nzcv "
    "backtrace:\n  #0  [0-9a-f]+ main\\+0x"
    "last SVCs on this thread, oldest first:")
set(stop_deep "\n  #3  [0-9a-f]+ main\\+0x")
set(stop_lent
    "biwa: thread 1: guest data abort: read of 0x[0-9a-f]+ \\(Normal ---, locked \\(lent with svcMapMemory or svcCreateTransferMemory\\), block "
    "SVC 0x4 MapMemory\\(0x[0-9a-f]+, 0x[0-9a-f]+, 0x10000, [^)]*\\) -> 0x0 at main\\+0x")
set(stop_no_access
    "biwa: thread 1: guest data abort: read of 0x[0-9a-f]+ \\(Normal ---, block "
    "SVC 0x2 SetMemoryPermission\\(0x[0-9a-f]+, 0x1000, 0x0, ")
set(stop_read_only
    "biwa: thread 1: guest data abort: write to 0x[0-9a-f]+8 \\(Normal r--, block ")
set(stop_break
    "biwa: thread 1: guest breakpoint BRK #0x1234 at main\\+0x[0-9a-f]+ \\(in main\\+0x")
set(stop_svc
    "biwa: thread 1: SVC 0x7f CallSecureMonitor is not implemented at main\\+0x"
    "SVC 0x7f CallSecureMonitor\\([^)]*\\) did not return at main\\+0x")
set(stop_info
    "biwa: thread 1: svcGetInfo type 9 \\(ResourceLimit\\) is not reported yet at main\\+0x"
    "SVC 0x29 GetInfo\\(0x[0-9a-f]+, 0x9, 0xffff8001, [^)]*\\) did not return")
set(stop_panic
    "biwa: thread 1: guest says: about to panic\n"
    "biwa: thread 1: svcBreak notification: PostLoadDll \\(0x80000004\\), address 0x[0-9a-f]+, size 0x8 at main\\+0x"
    "biwa: thread 1: svcBreak Panic \\(0x0\\), address 0x[0-9a-f]+, size 0x4: result 0x2a02 \\(module 2, description 21, error code 2002-0021\\) at main\\+0x"
    "SVC 0x27 OutputDebugString\\(0x[0-9a-f]+, 0xf, [^)]*\\) -> 0x0 at main\\+0x"
    "SVC 0x26 Break\\(0x80000004, 0x[0-9a-f]+, 0x8, [^)]*\\) -> 0x80000004 at main\\+0x"
    "SVC 0x26 Break\\(0x0, 0x[0-9a-f]+, 0x4, [^)]*\\) did not return at main\\+0x")
set(stop_thread
    "biwa: thread 2: guest data abort: read of 0x[0-9a-f]+ \\(Free ---, block ")
set(stop_port
    "biwa: thread 1: named port \"nope:\" is not implemented at main\\+0x"
    "SVC 0x1f ConnectToNamedPort\\(0x[0-9a-f]+, [^)]*\\) did not return at main\\+0x")
set(stop_service
    "biwa: thread 1: service \"biwanope\" \\(TIPC sm: GetServiceHandle\\) is not implemented at main\\+0x"
    "SVC 0x21 SendSyncRequest\\(0x[0-9a-f]+, [^)]*\\) -> 0x0 at main\\+0x"
    "SVC 0x21 SendSyncRequest\\(0x[0-9a-f]+, [^)]*\\) did not return at main\\+0x")
set(stop_command
    "biwa: thread 1: CMIF command 99 of biwatest is not implemented at main\\+0x"
    "SVC 0x21 SendSyncRequest\\(0x[0-9a-f]+, [^)]*\\) did not return at main\\+0x")
set(stop_shared_twice
    "biwa: thread 1: svcMapSharedMemory: shared memory mapped at 0x1100000000 mapped again at 0x1100010000 \\(Biwa maps each at one address at a time\\) at main\\+0x"
    "SVC 0x13 MapSharedMemory\\(0x[0-9a-f]+, 0x1100000000, 0x1000, 0x1, [^)]*\\) -> 0x0 at main\\+0x"
    "SVC 0x13 MapSharedMemory\\(0x[0-9a-f]+, 0x1100010000, 0x1000, 0x1, [^)]*\\) did not return at main\\+0x")
set(stop_transferred
    "biwa: thread 1: guest data abort: read of 0x[0-9a-f]+ \\(Normal ---, locked \\(lent with svcMapMemory or svcCreateTransferMemory\\), block "
    "SVC 0x15 CreateTransferMemory\\(0x[0-9a-f]+, 0x[0-9a-f]+, 0x1000, 0x0, [^)]*\\) -> 0x0 at main\\+0x")
set(stop_in_object
    "biwa: thread 1: in-object 99 of a request to a biwatest domain, which has no such object at main\\+0x"
    "SVC 0x21 SendSyncRequest\\(0x[0-9a-f]+, [^)]*\\) did not return at main\\+0x")
set(stop_shared_write
    "biwa: thread 1: guest data abort: write to 0x1100009a00 \\(Shared r--, block 0x1100000000-0x1100040000\\)"
    "SVC 0x21 SendSyncRequest\\(0x[0-9a-f]+, [^)]*\\) -> 0x0 at main\\+0x")
set(stop_nvn_unimplemented
    "biwa: thread 1: \\[nvn\\] nvnNoSuchFunction is not implemented at main\\+0x")
set(stop_nvn_uninitialized
    "biwa: thread 1: \\[nvn\\] nvnQueueInitialize: 0x[0-9a-f]+ is not an initialized NVNdevice at main\\+0x")
set(stop_vi_transact
    "biwa: thread 1: vi: binder 1: transaction 1 \\(TransactParcel\\) is not implemented at main\\+0x")
set(stop_vi_binder
    "biwa: thread 1: vi: binder 99 is no open layer's \\(1\\) at main\\+0x")
