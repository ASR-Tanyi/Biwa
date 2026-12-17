// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/core/record_file.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/core/file.h"

namespace biwa {

namespace {

constexpr std::size_t kMaxRecord = std::size_t{256} << 20;

std::string PathText(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

std::uint32_t Check(std::span<const std::byte> bytes) {
    std::uint32_t hash = 0x811C9DC5U;
    for (const std::byte b : bytes) {
        hash = (hash ^ static_cast<std::uint32_t>(b)) * 0x01000193U;
    }
    return hash;
}

}  // namespace

std::vector<std::byte> RecordFile::Framed(std::span<const std::byte> record) {
    std::vector<std::byte> framed(4 + record.size() + 4);
    const auto size = static_cast<std::uint32_t>(record.size());
    const std::uint32_t check = Check(record);
    std::memcpy(framed.data(), &size, 4);
    std::ranges::copy(record, framed.begin() + 4);
    std::memcpy(framed.data() + 4 + record.size(), &check, 4);
    return framed;
}

RecordFile::RecordFile(std::filesystem::path path, std::span<const std::byte> header)
    : path_(std::move(path)), header_(header.begin(), header.end()) {
    Result<std::vector<std::byte>> read = ReadFileBytes(path_);
    if (!read) {
        WriteAll({});
        return;
    }
    const std::span<const std::byte> bytes(*read);
    if (bytes.size() < header_.size() || !std::equal(header_.begin(), header_.end(), bytes.begin())) {
        problem_ =
            std::format("{} is of another Biwa build, device or driver, or not Biwa's: started again", PathText(path_));
        WriteAll({});
        return;
    }
    std::size_t at = header_.size();
    while (at < bytes.size()) {
        std::uint32_t size = 0;
        std::uint32_t check = 0;
        if (bytes.size() - at < 8) {
            break;
        }
        std::memcpy(&size, bytes.data() + at, 4);
        if (size > kMaxRecord || bytes.size() - at - 8 < size) {
            break;
        }
        const std::span<const std::byte> record = bytes.subspan(at + 4, size);
        std::memcpy(&check, bytes.data() + at + 4 + size, 4);
        if (check != Check(record)) {
            break;
        }
        records_.emplace_back(record.begin(), record.end());
        at += 8 + std::size_t{size};
    }
    if (at != bytes.size()) {
        problem_ = std::format("{} is damaged after its first {} bytes: kept the {} records before", PathText(path_),
                               at, records_.size());
        WriteAll(records_);
    }
}

void RecordFile::WriteAll(const std::vector<std::vector<std::byte>>& records) {
    std::vector<std::byte> bytes = header_;
    for (const std::vector<std::byte>& record : records) {
        const std::vector<std::byte> framed = Framed(record);
        bytes.insert(bytes.end(), framed.begin(), framed.end());
    }
    std::error_code ec;
    if (path_.has_parent_path()) {
        std::filesystem::create_directories(path_.parent_path(), ec);
    }
    if (Status written = WriteFileAtomic(path_, bytes); !written) {
        writable_ = false;
        problem_ = std::format("{}; what it would keep is kept only while this runs", written.error().message());
    }
}

void RecordFile::Append(std::span<const std::byte> record) {
    if (!writable_) {
        return;
    }
    const std::vector<std::byte> framed = Framed(record);
    std::ofstream out(path_, std::ios::binary | std::ios::app);
    out.write(reinterpret_cast<const char*>(framed.data()), static_cast<std::streamsize>(framed.size()));
    out.flush();
    if (!out) {
        writable_ = false;
        problem_ =
            std::format("{} cannot be written; what it would keep is kept only while this runs", PathText(path_));
    }
}

void RecordFile::Rewrite(const std::vector<std::vector<std::byte>>& kept) {
    if (writable_) {
        WriteAll(kept);
    }
}

}  // namespace biwa
