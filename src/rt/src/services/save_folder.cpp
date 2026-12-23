// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "save_folder.h"

#include <chrono>
#include <filesystem>
#include <format>
#include <string_view>
#include <system_error>
#include <thread>

#include "biwa/core/error.h"
#include "biwa/core/file.h"

namespace biwa::rt::services {
namespace {

namespace fs = std::filesystem;

Status Failed(std::string_view what, const fs::path& path, const std::error_code& error) {
    return Fail(Errc::kIo, std::format("{} {}: {}", what, path.string(), error.message()));
}

Status Remove(const fs::path& path) {
    std::error_code error;
    fs::remove_all(path, error);
    return error ? Failed("removing", path, error) : Status{};
}

Status Copy(const fs::path& from, const fs::path& to) {
    std::error_code error;
    fs::copy(from, to, fs::copy_options::recursive, error);
    return error ? Failed("copying", from, error) : Status{};
}

// Renames a folder. Windows refuses while anything has a file in it open, as a virus scanner has for
// a moment those just written: tried again for a second.
Status Rename(const fs::path& from, const fs::path& to) {
    constexpr int kTries = 20;
    constexpr std::chrono::milliseconds kBetween{50};
    std::error_code error;
    for (int i = 0; i < kTries; ++i) {
        fs::rename(from, to, error);
        if (!error) {
            return {};
        }
        std::this_thread::sleep_for(kBetween);
    }
    return Failed("renaming", from, error);
}

// Every file of a folder on the disk, not only in the system's cache, so that a power cut after the
// renames does not find them empty.
Status Sync(const fs::path& folder) {
    std::error_code error;
    for (fs::recursive_directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error)) {
        if (entry->is_regular_file()) {
            BIWA_RETURN_IF_ERROR(SyncFile(entry->path()));
        }
    }
    return error ? Failed("listing", folder, error) : Status{};
}

struct Folders {
    explicit Folders(const fs::path& root)
        : committed(root / "0"), working(root / "1"), next(root / "_"), old(root / "old") {}
    fs::path committed;
    fs::path working;
    fs::path next;
    fs::path old;
};

}  // namespace

fs::path SaveWorkingFolder(const fs::path& root) { return Folders(root).working; }

Status PrepareSave(const fs::path& root) {
    const Folders folders(root);
    if (!fs::exists(folders.committed) && fs::exists(folders.next)) {
        BIWA_RETURN_IF_ERROR(Rename(folders.next, folders.committed));  // cut short between the two renames
    }
    BIWA_RETURN_IF_ERROR(Remove(folders.next));  // cut short while it was copied to
    BIWA_RETURN_IF_ERROR(Remove(folders.old));   // or this removed
    std::error_code error;
    if (fs::create_directories(folders.committed, error); error) {
        return Failed("making", folders.committed, error);
    }
    BIWA_RETURN_IF_ERROR(Remove(folders.working));
    return Copy(folders.committed, folders.working);
}

Status CommitSave(const fs::path& root) {
    const Folders folders(root);
    BIWA_RETURN_IF_ERROR(Copy(folders.working, folders.next));
    BIWA_RETURN_IF_ERROR(Sync(folders.next));
    BIWA_RETURN_IF_ERROR(Rename(folders.committed, folders.old));
    BIWA_RETURN_IF_ERROR(Rename(folders.next, folders.committed));
    return Remove(folders.old);
}

}  // namespace biwa::rt::services
