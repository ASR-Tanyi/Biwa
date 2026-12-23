// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// fsp-srv as an application uses it: SetCurrentProcess and the access log mode; its RomFS through
// OpenDataStorageByCurrentProcess (the size, a read across the service's 1 MiB pieces straight into
// the guest's buffer, the refusals); its add-on content, listed by aoc:u and opened by data ID; its save
// data through OpenSaveDataFileSystem (acc:u0's user's,
// one mount at a time), with paths checked, directories and files made, written, read, resized and
// listed in their open modes, Commit refused while a file is open for writing, and what a file
// system closed without Commit loses. Returns 0 when all is as Horizon does it, else the number of
// the check that failed.

#include "ipc.h"

enum { kSuccess = 0, kMiB = 0x100000, kRomfsSize = 0x180000, kEntrySize = 0x310 };
enum {
    kPathNotFound = 0x202,
    kPathAlreadyExists = 0x402,
    kTargetLocked = 0xE02,
    kOutOfRange = 0x177A02,
    kTooLongPath = 0x2EE602,
    kInvalidCharacter = 0x2EE802,
    kInvalidPathFormat = 0x2EEA02,
    kDirectoryUnobtainable = 0x2EEC02,
    kInvalidOffset = 0x2F5A02,
    kInvalidSize = 0x2F5C02,
    kInvalidOpenMode = 0x2F7002,
    kFileExtensionWithoutOpenModeAllowAppend = 0x307202,
    kReadNotPermitted = 0x307402,
    kWriteNotPermitted = 0x307602,
    kWriteModeFileNotClosed = 0x327202,
};
enum { kTargetNotFound = 0x7D402 };
enum { kRead = 1, kWrite = 2, kAppend = 4, kDirectories = 1, kFiles = 2, kNoFileSize = 0x80000000u };

#define CHECK(number, condition) \
    do {                         \
        if (!(condition)) {      \
            return number;       \
        }                        \
    } while (0)

static const Req kPlain = {.type = kCmifRequest};
static char path[0x301];  // fssrv::sf::Path

// The romfs.bin guest_pack writes: byte i.
static uint8_t RomfsByte(uint64_t i) { return (uint8_t)(i ^ (i >> 8) ^ (i >> 16)); }

static uint64_t Heap(uint64_t size) {
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1") = size;
    __asm__ volatile("svc #0x1" : "=r"(x0), "+r"(x1) : : "memory");
    return x1;
}

static int64_t S64(const Reply* reply) {
    int64_t value;
    __builtin_memcpy(&value, reply->out, 8);
    return value;
}

// A request of `command` with `text` as its path.
static Reply WithPath(uint32_t session, uint32_t command, const char* text, const void* in, uint32_t size,
                      uint32_t out_size) {
    __builtin_memset(path, 0, sizeof path);
    for (uint32_t i = 0; text[i] != 0 && i < sizeof path - 1; ++i) path[i] = text[i];
    Req r = {.type = kCmifRequest, .nx = 1};
    r.x[0] = (Buf){(uint64_t)path, sizeof path};
    return CallCmif(session, &r, command, in, size, out_size);
}

static uint32_t PathCall(uint32_t fs, uint32_t command, const char* text) {
    return WithPath(fs, command, text, 0, 0, 0).result;
}

// OpenFile (8) or OpenDirectory (9): the object's session, or 0 with the result in *result.
static uint32_t Open(uint32_t fs, uint32_t command, const char* text, uint32_t mode, uint32_t* result) {
    const Reply reply = WithPath(fs, command, text, &mode, 4, 0);
    *result = reply.result;
    return reply.result == kSuccess && reply.nmoves == 1 ? reply.moves[0] : 0;
}

static uint32_t CreateFile(uint32_t fs, const char* text, int64_t size) {
    const struct {
        uint32_t option;
        uint32_t pad;
        int64_t size;
    } in = {0, 0, size};
    return WithPath(fs, 0, text, &in, sizeof in, 0).result;
}

// IFile Read (0) into, or Write (1) from, `size` bytes at `buffer`.
static Reply FileIo(uint32_t file, uint32_t command, int64_t offset, int64_t size, uint64_t buffer,
                    uint64_t buffer_size) {
    const struct {
        uint32_t option;
        uint32_t pad;
        int64_t offset;
        int64_t size;
    } in = {0, 0, offset, size};
    Req r = {.type = kCmifRequest};
    if (command == 0) {
        r.nb = 1;
        r.b[0] = (Buf){buffer, buffer_size};
    } else {
        r.na = 1;
        r.a[0] = (Buf){buffer, buffer_size};
    }
    return CallCmif(file, &r, command, &in, sizeof in, 8);
}

static uint32_t Write(uint32_t file, int64_t offset, const char* text, int64_t size) {
    return FileIo(file, 1, offset, size, (uint64_t)text, (uint64_t)size).result;
}

static uint64_t user[2];  // acc:u0's user

// The account save data of the user of this program.
static uint32_t OpenSave(uint32_t proxy, uint32_t* result) {
    uint8_t in[0x48] = {0};
    in[0] = 1;  // SaveDataSpaceId User
    __builtin_memcpy(in + 16, user, 16);
    in[40] = 1;  // SaveDataType Account
    const Reply reply = CallCmif(proxy, &kPlain, 51, in, sizeof in, 0);
    *result = reply.result;
    return reply.result == kSuccess && reply.nmoves == 1 ? reply.moves[0] : 0;
}

static int Same(const uint8_t* bytes, const char* expected, uint32_t size) {
    return __builtin_memcmp(bytes, expected, size) == 0;
}

static uint8_t data[0x40];
static uint8_t entries[2 * kEntrySize];

int main(void) {
    const Pair sm = ConnectToNamedPort("sm:");
    const uint32_t proxy = GetService(sm.value, "fsp-srv");
    const uint32_t acc = GetService(sm.value, "acc:u0");
    CHECK(1, proxy != 0 && acc != 0);
    const Reply last = CallCmif(acc, &kPlain, 4, 0, 0, 16);  // GetLastOpenedUser
    __builtin_memcpy(user, last.out, 16);
    const Req with_pid = {.type = kCmifRequest, .send_pid = 1};
    const uint64_t zero = 0;
    CHECK(2, CallCmif(proxy, &with_pid, 1, &zero, 8, 0).result == kSuccess);
    Reply reply = CallCmif(proxy, &kPlain, 1005, 0, 0, 4);
    CHECK(3, reply.result == kSuccess && Get32(reply.out) == 0);

    // The RomFS: its size, a read across the service's pieces, and the refusals.
    reply = CallCmif(proxy, &kPlain, 200, 0, 0, 0);
    CHECK(10, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t storage = reply.moves[0];
    reply = CallCmif(storage, &kPlain, 4, 0, 0, 8);
    CHECK(11, reply.result == kSuccess && S64(&reply) == kRomfsSize);
    const uint64_t buffer = Heap(2 * kMiB);
    int64_t range[2] = {0x7FFE8, kMiB + 0x10};
    Req read = {.type = kCmifRequest, .nb = 1};
    read.b[0] = (Buf){buffer, kMiB + 0x10};
    CHECK(12, CallCmif(storage, &read, 0, range, sizeof range, 0).result == kSuccess);
    int same = 1;
    for (uint64_t i = 0; i < kMiB + 0x10; ++i) same &= ((const uint8_t*)buffer)[i] == RomfsByte(0x7FFE8 + i);
    CHECK(13, same);
    range[0] = kRomfsSize - 16;
    range[1] = 16;
    CHECK(14, CallCmif(storage, &read, 0, range, sizeof range, 0).result == kSuccess &&
                  ((const uint8_t*)buffer)[15] == RomfsByte(kRomfsSize - 1));
    range[0] = kRomfsSize - 15;
    CHECK(15, CallCmif(storage, &read, 0, range, sizeof range, 0).result == kOutOfRange);
    range[0] = -1;
    CHECK(16, CallCmif(storage, &read, 0, range, sizeof range, 0).result == kInvalidOffset);
    range[0] = 0;
    range[1] = kMiB + 0x11;  // more than the buffer
    CHECK(17, CallCmif(storage, &read, 0, range, sizeof range, 0).result == kInvalidSize);
    CHECK(18, CloseHandle(storage) == kSuccess);

    // Add-on content: how many there are, their indices in order, from an offset and as many as fit;
    // the RomFS of one by its data ID, and of one that is not there.
    const uint32_t aoc = GetService(sm.value, "aoc:u");
    CHECK(80, aoc != 0);
    reply = CallCmif(aoc, &with_pid, 2, &zero, 8, 4);
    CHECK(81, reply.result == kSuccess && Get32(reply.out) == 2);
    uint32_t indices[3] = {0, 0, 0};
    uint32_t some_in[4] = {0, 3, 0, 0};  // from the first, up to 3
    Req some = {.type = kCmifRequest, .send_pid = 1, .nb = 1};
    some.b[0] = (Buf){(uint64_t)indices, sizeof indices};
    reply = CallCmif(aoc, &some, 3, some_in, sizeof some_in, 4);
    CHECK(82, reply.result == kSuccess && Get32(reply.out) == 2 && indices[0] == 2 && indices[1] == 10);
    some_in[0] = 1;
    some_in[1] = 1;
    reply = CallCmif(aoc, &some, 3, some_in, sizeof some_in, 4);
    CHECK(83, reply.result == kSuccess && Get32(reply.out) == 1 && indices[0] == 10);
    some_in[0] = 5;
    reply = CallCmif(aoc, &some, 3, some_in, sizeof some_in, 4);
    CHECK(84, reply.result == kSuccess && Get32(reply.out) == 0);
    reply = CallCmif(aoc, &with_pid, 5, &zero, 8, 8);
    CHECK(85, reply.result == kSuccess);
    uint64_t data_in[2] = {0, (uint64_t)S64(&reply) + 2};  // the storage (none: wherever it is), the ID
    const uint64_t prepare[2] = {2, 0};
    CHECK(86, CallCmif(aoc, &with_pid, 7, prepare, sizeof prepare, 0).result == kSuccess);
    reply = CallCmif(proxy, &kPlain, 202, data_in, sizeof data_in, 0);
    CHECK(87, reply.result == kSuccess && reply.nmoves == 1);
    const uint32_t content = reply.moves[0];
    reply = CallCmif(content, &kPlain, 4, 0, 0, 8);
    CHECK(88, reply.result == kSuccess && S64(&reply) == 0x2000);
    range[0] = 0x1234;
    range[1] = 0x20;
    CHECK(89, CallCmif(content, &read, 0, range, sizeof range, 0).result == kSuccess &&
                  ((const uint8_t*)buffer)[0] == RomfsByte(0x1234) &&
                  ((const uint8_t*)buffer)[0x1F] == RomfsByte(0x1253));
    data_in[1] += 1;
    CHECK(90, CallCmif(proxy, &kPlain, 202, data_in, sizeof data_in, 0).result == kTargetNotFound);
    reply = CallCmif(aoc, &kPlain, 8, 0, 0, 0);
    CHECK(91, reply.result == kSuccess && reply.ncopies == 1 && CloseHandle(reply.copies[0]) == kSuccess);
    CHECK(92, CloseHandle(content) == kSuccess && CloseHandle(aoc) == kSuccess);

    // Save data: one mount at a time; what an earlier run left is cleaned away and committed.
    uint32_t result = 0;
    uint32_t fs = OpenSave(proxy, &result);
    CHECK(20, fs != 0);
    CHECK(21, OpenSave(proxy, &result) == 0 && result == kTargetLocked);
    const uint32_t cleaned = PathCall(fs, 4, "/dir");
    CHECK(22,
          (cleaned == kSuccess || cleaned == kPathNotFound) && CallCmif(fs, &kPlain, 10, 0, 0, 0).result == kSuccess);
    const uint32_t top = PathCall(fs, 1, "/top.bin");
    CHECK(23, top == kSuccess || top == kPathNotFound);

    // Paths, directories and files.
    CHECK(30, PathCall(fs, 2, "/dir") == kSuccess && PathCall(fs, 2, "/dir/") == kPathAlreadyExists);
    CHECK(31, CreateFile(fs, "/dir/a.bin", 4) == kSuccess && CreateFile(fs, "/dir/./a.bin", 0) == kPathAlreadyExists);
    CHECK(32, CreateFile(fs, "/nope/b.bin", 0) == kPathNotFound && CreateFile(fs, "/top.bin", 3) == kSuccess);
    reply = WithPath(fs, 7, "/dir", 0, 0, 4);
    CHECK(33, reply.result == kSuccess && Get32(reply.out) == 0);
    reply = WithPath(fs, 7, "/dir/../dir/a.bin", 0, 0, 4);
    CHECK(34, reply.result == kSuccess && Get32(reply.out) == 1);
    CHECK(35, PathCall(fs, 7, "/x") == kPathNotFound && PathCall(fs, 7, "dir") == kInvalidPathFormat);
    CHECK(36, PathCall(fs, 7, "/..") == kDirectoryUnobtainable && PathCall(fs, 7, "/a:b") == kInvalidCharacter);
    CHECK(37, PathCall(fs, 4, "/") != kSuccess && PathCall(fs, 1, "/dir") == kPathNotFound);
    __builtin_memset(path, 'a', sizeof path);  // no NUL in the path's 0x301 bytes
    path[0] = '/';
    Req unterminated = {.type = kCmifRequest, .nx = 1};
    unterminated.x[0] = (Buf){(uint64_t)path, sizeof path};
    CHECK(38, CallCmif(fs, &unterminated, 7, 0, 0, 0).result == kTooLongPath);

    // A file in its open modes.
    uint32_t file = Open(fs, 8, "/dir/a.bin", 0, &result);
    CHECK(40, file == 0 && result == kInvalidOpenMode);
    CHECK(41, Open(fs, 8, "/dir", kRead, &result) == 0 && result == kPathNotFound);
    file = Open(fs, 8, "/dir/a.bin", kRead | kWrite, &result);
    CHECK(42, file != 0);
    CHECK(43, Write(file, 0, "hello", 5) == kFileExtensionWithoutOpenModeAllowAppend);
    CHECK(44, Write(file, 0, "abcd", 4) == kSuccess);
    reply = FileIo(file, 0, 0, 8, (uint64_t)data, sizeof data);
    CHECK(45, reply.result == kSuccess && S64(&reply) == 4 && Same(data, "abcd", 4));
    CHECK(46, FileIo(file, 0, 5, 1, (uint64_t)data, sizeof data).result == kOutOfRange);
    CHECK(47, FileIo(file, 0, -1, 1, (uint64_t)data, sizeof data).result == kInvalidOffset);
    CHECK(48, CallCmif(fs, &kPlain, 10, 0, 0, 0).result == kWriteModeFileNotClosed);
    CHECK(49, CloseHandle(file) == kSuccess);
    file = Open(fs, 8, "/dir/a.bin", kWrite | kAppend, &result);
    CHECK(50, file != 0 && Write(file, 4, "ef", 2) == kSuccess);
    CHECK(51, FileIo(file, 0, 0, 1, (uint64_t)data, sizeof data).result == kReadNotPermitted);
    const int64_t eight = 8;
    CHECK(52, CallCmif(file, &kPlain, 3, &eight, 8, 0).result == kSuccess);
    reply = CallCmif(file, &kPlain, 4, 0, 0, 8);
    CHECK(53, reply.result == kSuccess && S64(&reply) == 8 && CloseHandle(file) == kSuccess);
    file = Open(fs, 8, "/dir/a.bin", kRead, &result);
    CHECK(54, file != 0 && Write(file, 0, "x", 1) == kWriteNotPermitted);
    CHECK(55, CallCmif(file, &kPlain, 3, &eight, 8, 0).result == kWriteNotPermitted);
    __builtin_memset(data, 0xFF, sizeof data);
    reply = FileIo(file, 0, 0, 16, (uint64_t)data, sizeof data);
    CHECK(56, reply.result == kSuccess && S64(&reply) == 8 && Same(data, "abcdef\0\0", 8));
    CHECK(57, CallCmif(file, &kPlain, 2, 0, 0, 0).result == kSuccess && CloseHandle(file) == kSuccess);

    // A directory, its entries in name order as fs::DirectoryEntry, read in turn.
    uint32_t directory = Open(fs, 9, "/", kDirectories | kFiles, &result);
    CHECK(60, directory != 0);
    reply = CallCmif(directory, &kPlain, 1, 0, 0, 8);
    CHECK(61, reply.result == kSuccess && S64(&reply) == 2);
    Req list = {.type = kCmifRequest, .nb = 1};
    list.b[0] = (Buf){(uint64_t)entries, kEntrySize};
    reply = CallCmif(directory, &list, 0, 0, 0, 8);
    CHECK(62, reply.result == kSuccess && S64(&reply) == 1 && Same(entries, "dir", 4) && entries[0x304] == 0);
    reply = CallCmif(directory, &list, 0, 0, 0, 8);
    int64_t size = 0;
    __builtin_memcpy(&size, entries + 0x308, 8);
    CHECK(63, S64(&reply) == 1 && Same(entries, "top.bin", 8) && entries[0x304] == 1 && size == 3);
    reply = CallCmif(directory, &list, 0, 0, 0, 8);
    CHECK(64, reply.result == kSuccess && S64(&reply) == 0 && CloseHandle(directory) == kSuccess);
    directory = Open(fs, 9, "/", kFiles | kNoFileSize, &result);
    list.b[0] = (Buf){(uint64_t)entries, sizeof entries};
    reply = CallCmif(directory, &list, 0, 0, 0, 8);
    __builtin_memcpy(&size, entries + 0x308, 8);
    CHECK(65, S64(&reply) == 1 && Same(entries, "top.bin", 8) && size == 0 && CloseHandle(directory) == kSuccess);
    CHECK(66, Open(fs, 9, "/top.bin", kFiles, &result) == 0 && result == kPathNotFound);
    CHECK(67, Open(fs, 9, "/", 4, &result) == 0 && result == kInvalidOpenMode);

    // Committed, it outlives the file system; what comes after without a commit does not.
    CHECK(70, CallCmif(fs, &kPlain, 10, 0, 0, 0).result == kSuccess && CloseHandle(fs) == kSuccess);
    fs = OpenSave(proxy, &result);
    CHECK(71, fs != 0);
    file = Open(fs, 8, "/dir/a.bin", kRead, &result);
    reply = FileIo(file, 0, 0, 8, (uint64_t)data, sizeof data);
    CHECK(72, S64(&reply) == 8 && Same(data, "abcdef\0\0", 8) && CloseHandle(file) == kSuccess);
    CHECK(73, CreateFile(fs, "/lost.bin", 1) == kSuccess && CloseHandle(fs) == kSuccess);
    fs = OpenSave(proxy, &result);
    CHECK(74, fs != 0 && PathCall(fs, 7, "/lost.bin") == kPathNotFound && PathCall(fs, 7, "/top.bin") == kSuccess);
    // Cleaned, a directory stays and all that was in it goes, directories in it too.
    CHECK(76, PathCall(fs, 2, "/dir/inner") == kSuccess && CreateFile(fs, "/dir/inner/b.bin", 1) == kSuccess);
    CHECK(77, PathCall(fs, 13, "/top.bin") == kPathNotFound && PathCall(fs, 13, "/dir") == kSuccess);
    CHECK(78, PathCall(fs, 7, "/dir") == kSuccess && PathCall(fs, 7, "/dir/inner") == kPathNotFound &&
                  PathCall(fs, 7, "/dir/a.bin") == kPathNotFound && PathCall(fs, 7, "/top.bin") == kSuccess);
    CHECK(75, CloseHandle(fs) == kSuccess && CloseHandle(proxy) == kSuccess);
    return 0;
}
