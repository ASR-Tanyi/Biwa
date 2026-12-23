// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// fsp-srv, the file systems an application uses (docs/design/05-runtime-os.md, "Services"): its
// RomFS as a storage over the work folder's romfs.bin, and its save data as file systems over host
// folders under save/, with Horizon's commit semantics. Requests and results as Atmosphère's
// fssrv and libnx's fs client have them.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/core/file.h"
#include "biwa/rt/kernel.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

namespace fs = std::filesystem;

// fs's results (module 2).
constexpr std::uint32_t kResultPathNotFound = MakeResult(2, 1);
constexpr std::uint32_t kResultPathAlreadyExists = MakeResult(2, 2);
constexpr std::uint32_t kResultTargetLocked = MakeResult(2, 7);
constexpr std::uint32_t kResultOutOfRange = MakeResult(2, 3005);
constexpr std::uint32_t kResultTooLongPath = MakeResult(2, 6003);
constexpr std::uint32_t kResultInvalidCharacter = MakeResult(2, 6004);
constexpr std::uint32_t kResultInvalidPathFormat = MakeResult(2, 6005);
constexpr std::uint32_t kResultDirectoryUnobtainable = MakeResult(2, 6006);
constexpr std::uint32_t kResultDirectoryNotDeletable = MakeResult(2, 6031);
constexpr std::uint32_t kResultInvalidOffset = MakeResult(2, 6061);
constexpr std::uint32_t kResultInvalidSize = MakeResult(2, 6062);
constexpr std::uint32_t kResultInvalidOpenMode = MakeResult(2, 6072);
constexpr std::uint32_t kResultFileExtensionWithoutOpenModeAllowAppend = MakeResult(2, 6201);
constexpr std::uint32_t kResultReadNotPermitted = MakeResult(2, 6202);
constexpr std::uint32_t kResultWriteNotPermitted = MakeResult(2, 6203);
constexpr std::uint32_t kResultWriteModeFileNotClosed = MakeResult(2, 6457);

constexpr std::size_t kPathSize = 0x301;         // fssrv::sf::Path, NUL included
constexpr std::uint64_t kReadPiece = 0x10'0000;  // a storage's reads go to the guest this much at a time

// OpenMode and OpenDirectoryMode bits.
constexpr std::uint32_t kOpenRead = 1;
constexpr std::uint32_t kOpenWrite = 2;
constexpr std::uint32_t kOpenAppend = 4;
constexpr std::uint32_t kOpenDirectories = 1;
constexpr std::uint32_t kOpenFiles = 2;
constexpr std::uint32_t kOpenNoFileSize = 1U << 31;

// DirectoryEntryType, and fs::DirectoryEntry's layout.
constexpr std::uint8_t kEntryDirectory = 0;
constexpr std::uint8_t kEntryFile = 1;
constexpr std::size_t kEntrySize = 0x310;
constexpr std::size_t kEntryTypeOffset = 0x304;
constexpr std::size_t kEntryFileSizeOffset = 0x308;

// Guest memory a buffer names, to read into or write from directly.
std::span<std::byte> GuestBytes(const GuestBuffer& buffer) {
    return {static_cast<std::byte*>(sem_host(buffer.address)), buffer.size};
}

[[noreturn]] void HostFailure(std::string_view what, const fs::path& path, const std::error_code& error) {
    StopRequest(std::format("fsp-srv: {} {}: {}", what, path.string(), error.message()));
}

// The host path a client's path (fssrv::sf::Path: NUL-terminated, in the request's pointer
// buffer) names under `root`: "/" and below, "." and ".." resolved. 0 when it is one, else
// the result: TooLongPath with no NUL in its 0x301 bytes, InvalidPathFormat when it does not
// start with '/', DirectoryUnobtainable when ".." climbs above the root, InvalidCharacter for a
// character a host folder cannot hold. `parts` says how deep it goes (0 for the root).
std::uint32_t HostPath(const fs::path& root, std::span<const std::byte> bytes, fs::path& out, std::size_t& parts) {
    const std::span<const std::byte> path = bytes.first(std::min(bytes.size(), kPathSize));
    const auto nul = std::ranges::find(path, std::byte{0});
    if (nul == path.end()) {
        return kResultTooLongPath;
    }
    const std::string text(reinterpret_cast<const char*>(path.data()), static_cast<std::size_t>(nul - path.begin()));
    if (!text.starts_with('/')) {
        return kResultInvalidPathFormat;
    }
    std::vector<std::string> components;
    std::size_t start = 1;
    while (start <= text.size()) {
        const std::size_t end = std::min(text.find('/', start), text.size());
        const std::string component = text.substr(start, end - start);
        start = end + 1;
        if (component.empty() || component == ".") {
            continue;
        }
        if (component == "..") {
            if (components.empty()) {
                return kResultDirectoryUnobtainable;
            }
            components.pop_back();
            continue;
        }
        if (component.find_first_of(":*?<>|\\\"") != std::string::npos ||
            std::ranges::any_of(component, [](char c) { return static_cast<unsigned char>(c) < 0x20; })) {
            return kResultInvalidCharacter;
        }
        components.push_back(component);
    }
    out = root;
    for (const std::string& component : components) {
        out /= fs::path(std::u8string(component.begin(), component.end()));
    }
    parts = components.size();
    return 0;
}

// The romfs.bin of the work folder, read straight into the guest's buffer.
class RomfsStorage final : public ServiceObject {
   public:
    explicit RomfsStorage(InputFile file) : file_(std::move(file)) {}
    [[nodiscard]] std::string_view Name() const override { return "fssrv::sf::IStorage"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0: {  // Read(s64 offset, s64 size), B buffer
                const auto offset = ctx.In<std::int64_t>(0);
                const auto size = ctx.In<std::int64_t>(8);
                const GuestBuffer buffer = ctx.Receive(0);
                if (offset < 0) {
                    return ctx.SetResult(kResultInvalidOffset);
                }
                if (size < 0 || buffer.size < static_cast<std::uint64_t>(size)) {
                    return ctx.SetResult(kResultInvalidSize);
                }
                const auto from = static_cast<std::uint64_t>(offset);
                const auto length = static_cast<std::uint64_t>(size);
                if (from + length < from || from + length > file_.Size()) {
                    return ctx.SetResult(kResultOutOfRange);
                }
                const std::span<std::byte> guest = GuestBytes(buffer);
                for (std::uint64_t done = 0; done < length; done += kReadPiece) {
                    const std::uint64_t piece = std::min(kReadPiece, length - done);
                    if (const Status read = file_.ReadAt(from + done, guest.subspan(done, piece)); !read) {
                        StopRequest(std::format("fsp-srv: reading romfs.bin: {}", read.error().message()));
                    }
                }
                return;
            }
            case 4:  // GetSize -> s64
                ctx.Out(0, static_cast<std::int64_t>(file_.Size()));
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    InputFile file_;
};

// A save data file system's host folder (Atmosphère's DirectorySaveDataFileSystem): the committed
// contents in 0/, the copy the client changes in 1/; Commit replaces 0/ with a copy of 1/ made in
// _/ first, so that a commit cut short leaves one whole copy. Its folder stays the system's while
// the file system or one of its files is open.
class SaveData {
   public:
    SaveData(SystemState& system, fs::path root) : system_(system), root_(std::move(root)) {}
    ~SaveData() {
        const std::scoped_lock lock(system_.save_mutex);
        system_.open_saves.erase(root_);
    }
    SaveData(const SaveData&) = delete;
    SaveData& operator=(const SaveData&) = delete;
    SaveData(SaveData&&) = delete;
    SaveData& operator=(SaveData&&) = delete;

    [[nodiscard]] fs::path working() const { return root_ / "1"; }

    // The working copy, from what was last committed (finishing a commit that was cut short).
    void Prepare() const {
        const fs::path committed = root_ / "0";
        const fs::path synchronizing = root_ / "_";
        std::error_code error;
        if (fs::exists(synchronizing)) {
            if (fs::exists(committed)) {
                fs::remove_all(synchronizing, error);  // cut short while copying: 0/ is whole
            } else {
                fs::rename(synchronizing, committed, error);  // cut short after removing 0/
            }
            if (error) {
                HostFailure("finishing a commit in", root_, error);
            }
        }
        fs::create_directories(committed, error);
        fs::remove_all(working(), error);
        if (!error) {
            fs::copy(committed, working(), fs::copy_options::recursive, error);
        }
        if (error) {
            HostFailure("preparing", root_, error);
        }
    }

    [[nodiscard]] std::uint32_t Commit() const {
        if (writable_files > 0) {
            return kResultWriteModeFileNotClosed;
        }
        const fs::path committed = root_ / "0";
        const fs::path synchronizing = root_ / "_";
        std::error_code error;
        fs::remove_all(synchronizing, error);
        if (!error) {
            fs::copy(working(), synchronizing, fs::copy_options::recursive, error);
        }
        if (!error) {
            fs::remove_all(committed, error);
        }
        if (!error) {
            fs::rename(synchronizing, committed, error);
        }
        if (error) {
            HostFailure("committing", root_, error);
        }
        return 0;
    }

    std::atomic<int> writable_files{0};  // open with OpenMode Write: Commit waits for them

   private:
    SystemState& system_;
    fs::path root_;
};

class SaveFile final : public ServiceObject {
   public:
    SaveFile(std::shared_ptr<SaveData> save, const fs::path& path, std::uint32_t mode)
        : save_(std::move(save)),
          path_(path),
          mode_(mode),
          file_(path, std::ios::binary | std::ios::in | std::ios::out) {
        if ((mode_ & kOpenWrite) != 0) {
            ++save_->writable_files;
        }
    }
    ~SaveFile() override {
        if ((mode_ & kOpenWrite) != 0) {
            --save_->writable_files;
        }
    }
    SaveFile(const SaveFile&) = delete;
    SaveFile& operator=(const SaveFile&) = delete;
    SaveFile(SaveFile&&) = delete;
    SaveFile& operator=(SaveFile&&) = delete;

    [[nodiscard]] std::string_view Name() const override { return "fssrv::sf::IFile"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // Read(u32 option, s64 offset, s64 size), B buffer -> s64 bytes read
                return Read(ctx, ctx.In<std::int64_t>(8), ctx.In<std::int64_t>(16), ctx.Receive(0));
            case 1:  // Write(u32 option (1: flush), s64 offset, s64 size), A buffer
                return Write(ctx, ctx.In<std::int64_t>(8), ctx.In<std::int64_t>(16), ctx.Send(0));
            case 2:  // Flush
                file_.flush();
                return;
            case 3: {  // SetSize(s64)
                const auto size = ctx.In<std::int64_t>(0);
                if ((mode_ & kOpenWrite) == 0) {
                    return ctx.SetResult(kResultWriteNotPermitted);
                }
                if (size < 0) {
                    return ctx.SetResult(kResultInvalidSize);
                }
                Resize(static_cast<std::uint64_t>(size));
                return;
            }
            case 4:  // GetSize -> s64
                ctx.Out(0, static_cast<std::int64_t>(Size()));
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    [[nodiscard]] std::uint64_t Size() {
        file_.flush();
        std::error_code error;
        const std::uint64_t size = fs::file_size(path_, error);
        if (error) {
            HostFailure("sizing", path_, error);
        }
        return size;
    }

    void Resize(std::uint64_t size) {
        file_.flush();
        std::error_code error;
        fs::resize_file(path_, size, error);
        if (error) {
            HostFailure("resizing", path_, error);
        }
    }

    void Read(IpcContext& ctx, std::int64_t offset, std::int64_t size, const GuestBuffer& buffer) {
        if (offset < 0) {
            return ctx.SetResult(kResultInvalidOffset);
        }
        if (size < 0 || buffer.size < static_cast<std::uint64_t>(size)) {
            return ctx.SetResult(kResultInvalidSize);
        }
        if ((mode_ & kOpenRead) == 0) {
            return ctx.SetResult(kResultReadNotPermitted);
        }
        const std::uint64_t file_size = Size();
        if (static_cast<std::uint64_t>(offset) > file_size) {
            return ctx.SetResult(kResultOutOfRange);
        }
        const std::uint64_t length =
            std::min(file_size - static_cast<std::uint64_t>(offset), static_cast<std::uint64_t>(size));
        file_.clear();
        file_.seekg(offset);
        file_.read(reinterpret_cast<char*>(GuestBytes(buffer).data()), static_cast<std::streamsize>(length));
        if (!file_) {
            HostFailure("reading", path_, std::make_error_code(std::errc::io_error));
        }
        ctx.Out(0, static_cast<std::int64_t>(length));
    }

    void Write(IpcContext& ctx, std::int64_t offset, std::int64_t size, const GuestBuffer& buffer) {
        if (offset < 0) {
            return ctx.SetResult(kResultInvalidOffset);
        }
        if (size < 0 || buffer.size < static_cast<std::uint64_t>(size)) {
            return ctx.SetResult(kResultInvalidSize);
        }
        if ((mode_ & kOpenWrite) == 0) {
            return ctx.SetResult(kResultWriteNotPermitted);
        }
        const auto end = static_cast<std::uint64_t>(offset) + static_cast<std::uint64_t>(size);
        if (end > Size()) {
            if ((mode_ & kOpenAppend) == 0) {
                return ctx.SetResult(kResultFileExtensionWithoutOpenModeAllowAppend);
            }
            Resize(end);
        }
        file_.clear();
        file_.seekp(offset);
        file_.write(reinterpret_cast<const char*>(GuestBytes(buffer).data()), static_cast<std::streamsize>(size));
        if ((ctx.In<std::uint32_t>(0) & 1) != 0) {
            file_.flush();
        }
        if (!file_) {
            HostFailure("writing", path_, std::make_error_code(std::errc::io_error));
        }
    }

    std::shared_ptr<SaveData> save_;
    fs::path path_;
    std::uint32_t mode_;
    std::fstream file_;
};

class SaveDirectory final : public ServiceObject {
   public:
    // `entries`: fs::DirectoryEntry each, in name order.
    explicit SaveDirectory(std::vector<std::vector<std::byte>> entries) : entries_(std::move(entries)) {}
    [[nodiscard]] std::string_view Name() const override { return "fssrv::sf::IDirectory"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0: {  // Read, B buffer -> s64 entries read (those after the last read)
                const GuestBuffer buffer = ctx.Receive(0);
                const std::span<std::byte> guest = GuestBytes(buffer);
                std::size_t count = 0;
                while (next_ < entries_.size() && (count + 1) * kEntrySize <= buffer.size) {
                    std::ranges::copy(entries_[next_++], guest.subspan(count++ * kEntrySize).begin());
                }
                ctx.Out(0, static_cast<std::int64_t>(count));
                return;
            }
            case 1:  // GetEntryCount -> s64
                ctx.Out(0, static_cast<std::int64_t>(entries_.size()));
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    std::vector<std::vector<std::byte>> entries_;
    std::size_t next_ = 0;
};

class SaveFileSystem final : public ServiceObject {
   public:
    explicit SaveFileSystem(std::shared_ptr<SaveData> save) : save_(std::move(save)) {}
    [[nodiscard]] std::string_view Name() const override { return "fssrv::sf::IFileSystem"; }

    void Invoke(IpcContext& ctx) override {
        fs::path path;
        std::size_t parts = 0;
        if (ctx.command() != 10) {  // every command here but Commit takes a path
            if (const std::uint32_t result = HostPath(save_->working(), ctx.Read(ctx.Pointer(0)), path, parts);
                result != 0) {
                return ctx.SetResult(result);
            }
        }
        std::error_code error;
        const fs::file_status status = fs::status(path, error);
        switch (ctx.command()) {
            case 0: {  // CreateFile(u32 option, s64 size), path
                const auto size = ctx.In<std::int64_t>(8);
                if (fs::exists(status)) {
                    return ctx.SetResult(kResultPathAlreadyExists);
                }
                if (!fs::is_directory(path.parent_path())) {
                    return ctx.SetResult(kResultPathNotFound);
                }
                if (size < 0) {
                    return ctx.SetResult(kResultInvalidSize);
                }
                std::ofstream(path, std::ios::binary).close();
                fs::resize_file(path, static_cast<std::uint64_t>(size), error);
                if (error) {
                    HostFailure("creating", path, error);
                }
                return;
            }
            case 1:  // DeleteFile, path
                if (!fs::is_regular_file(status)) {
                    return ctx.SetResult(kResultPathNotFound);
                }
                if (fs::remove(path, error); error) {
                    HostFailure("deleting", path, error);
                }
                return;
            case 2:  // CreateDirectory, path
                if (fs::exists(status)) {
                    return ctx.SetResult(kResultPathAlreadyExists);
                }
                if (!fs::is_directory(path.parent_path())) {
                    return ctx.SetResult(kResultPathNotFound);
                }
                if (fs::create_directory(path, error); error) {
                    HostFailure("creating", path, error);
                }
                return;
            case 4:  // DeleteDirectoryRecursively, path
                if (parts == 0) {
                    return ctx.SetResult(kResultDirectoryNotDeletable);
                }
                if (!fs::is_directory(status)) {
                    return ctx.SetResult(kResultPathNotFound);
                }
                if (fs::remove_all(path, error); error) {
                    HostFailure("deleting", path, error);
                }
                return;
            case 7:  // GetEntryType, path -> u32
                if (!fs::exists(status)) {
                    return ctx.SetResult(kResultPathNotFound);
                }
                ctx.Out(0, std::uint32_t{fs::is_directory(status) ? kEntryDirectory : kEntryFile});
                return;
            case 8: {  // OpenFile(u32 mode), path -> IFile
                const auto mode = ctx.In<std::uint32_t>(0);
                if ((mode & (kOpenRead | kOpenWrite)) == 0 || (mode & ~(kOpenRead | kOpenWrite | kOpenAppend)) != 0) {
                    return ctx.SetResult(kResultInvalidOpenMode);
                }
                if (!fs::is_regular_file(status)) {
                    return ctx.SetResult(kResultPathNotFound);
                }
                ctx.OutObject(std::make_shared<SaveFile>(save_, path, mode));
                return;
            }
            case 9: {  // OpenDirectory(u32 mode), path -> IDirectory
                const auto mode = ctx.In<std::uint32_t>(0);
                if ((mode & (kOpenDirectories | kOpenFiles)) == 0 ||
                    (mode & ~(kOpenDirectories | kOpenFiles | kOpenNoFileSize)) != 0) {
                    return ctx.SetResult(kResultInvalidOpenMode);
                }
                if (!fs::is_directory(status)) {
                    return ctx.SetResult(kResultPathNotFound);
                }
                ctx.OutObject(std::make_shared<SaveDirectory>(Entries(path, mode)));
                return;
            }
            case 13:  // CleanDirectoryRecursively, path: what is in it goes, it stays
                if (!fs::is_directory(status)) {
                    return ctx.SetResult(kResultPathNotFound);
                }
                for (const std::vector<fs::path> inside = Inside(path); const fs::path& entry : inside) {
                    if (fs::remove_all(entry, error); error) {
                        HostFailure("deleting", entry, error);
                    }
                }
                return;
            case 10:  // Commit
                ctx.SetResult(save_->Commit());
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    // What a directory holds, listed before any of it goes.
    static std::vector<fs::path> Inside(const fs::path& directory) {
        std::vector<fs::path> found;
        std::error_code error;
        for (const fs::directory_entry& entry : fs::directory_iterator(directory, error)) {
            found.push_back(entry.path());
        }
        if (error) {
            HostFailure("listing", directory, error);
        }
        return found;
    }
    // The entries `mode` asks for, in name order.
    static std::vector<std::vector<std::byte>> Entries(const fs::path& directory, std::uint32_t mode) {
        std::vector<std::pair<std::string, fs::directory_entry>> found;
        std::error_code error;
        for (const fs::directory_entry& entry : fs::directory_iterator(directory, error)) {
            const bool is_directory = entry.is_directory();
            if ((mode & (is_directory ? kOpenDirectories : kOpenFiles)) != 0) {
                const std::u8string name = entry.path().filename().u8string();
                found.emplace_back(std::string(name.begin(), name.end()), entry);
            }
        }
        if (error) {
            HostFailure("listing", directory, error);
        }
        std::ranges::sort(found, {}, &std::pair<std::string, fs::directory_entry>::first);
        std::vector<std::vector<std::byte>> entries;
        for (const auto& [name, entry] : found) {
            std::vector<std::byte> bytes(kEntrySize);
            std::ranges::copy(std::as_bytes(std::span(name)).first(std::min(name.size(), kPathSize - 1)),
                              bytes.begin());
            const bool is_directory = entry.is_directory();
            bytes[kEntryTypeOffset] = static_cast<std::byte>(is_directory ? kEntryDirectory : kEntryFile);
            const std::int64_t size =
                is_directory || (mode & kOpenNoFileSize) != 0 ? 0 : static_cast<std::int64_t>(entry.file_size());
            std::memcpy(bytes.data() + kEntryFileSizeOffset, &size, sizeof size);
            entries.push_back(std::move(bytes));
        }
        return entries;
    }

    std::shared_ptr<SaveData> save_;
};

// SaveDataType values.
constexpr std::uint8_t kSaveAccount = 1;
constexpr std::uint8_t kSaveDevice = 3;
constexpr std::uint8_t kSpaceUser = 1;  // SaveDataSpaceId the application's saves are in

class FileSystemProxy final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "fsp-srv"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 1:  // SetCurrentProcess(u64), the client's process ID
                return;
            case 51:  // OpenSaveDataFileSystem(u8 SaveDataSpaceId, SaveDataAttribute) -> IFileSystem
                return OpenSaveData(ctx);
            case 200: {  // OpenDataStorageByCurrentProcess -> IStorage
                const fs::path path = ctx.kernel().process().work / "romfs.bin";
                Result<InputFile> file = InputFile::Open(path);
                if (!file) {
                    StopRequest(std::format("fsp-srv: the game's RomFS: {}", file.error().message()));
                }
                ctx.OutObject(std::make_shared<RomfsStorage>(std::move(*file)));
                return;
            }
            case 1005:  // GetGlobalAccessLogMode -> u32: no access log
                ctx.Out(0, std::uint32_t{0});
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    // The save data the attribute names, at save/<program>/account/<user> or save/<program>/device
    // in the work folder, made the first time it is opened (am's EnsureSaveData would make it).
    static void OpenSaveData(IpcContext& ctx) {
        const auto space = ctx.In<std::uint8_t>(0);
        std::uint64_t program = ctx.In<std::uint64_t>(8);
        const auto user_low = ctx.In<std::uint64_t>(16);
        const auto user_high = ctx.In<std::uint64_t>(24);
        const auto type = ctx.In<std::uint8_t>(40);
        const auto rank = ctx.In<std::uint8_t>(41);
        const auto index = ctx.In<std::uint16_t>(42);
        if (space != kSpaceUser || (type != kSaveAccount && type != kSaveDevice) || rank != 0 || index != 0) {
            StopRequest(
                std::format("fsp-srv: save data in space {} of type {}, rank {}, index {}", space, type, rank, index));
        }
        if (program == 0) {  // the current program's
            program = ctx.kernel().process().program_id;
        }
        fs::path root = ctx.kernel().process().work / "save" / std::format("{:016x}", program);
        root /= type == kSaveAccount ? fs::path("account") / std::format("{:016x}{:016x}", user_high, user_low)
                                     : fs::path("device");
        SystemState& system = ctx.kernel().system();
        {
            const std::scoped_lock lock(system.save_mutex);
            if (!system.open_saves.insert(root).second) {
                return ctx.SetResult(kResultTargetLocked);
            }
        }
        const auto save = std::make_shared<SaveData>(system, root);
        save->Prepare();
        ctx.OutObject(std::make_shared<SaveFileSystem>(save));
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeFileSystemProxy() { return std::make_shared<FileSystemProxy>(); }

}  // namespace biwa::rt::services
