// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/nx/package.h"

#include <cstdint>
#include <string_view>
#include <utility>

namespace biwa::nx {
namespace {

constexpr std::uint32_t kPfs0Magic = 0x30534650;  // "PFS0"
constexpr std::uint32_t kCardMagic = 0x44414548;  // "HEAD"
constexpr std::uint64_t kCardMagicOffset = 0x100;
constexpr std::uint64_t kRootOffset = 0x130;
constexpr std::uint64_t kCardHeaderSize = 0x200;
constexpr std::uint64_t kKeyAreaSize = 0x1000;

// One of the card's containers: anything else there is damage.
Result<Pfs0> OpenPartition(StoragePtr storage, std::string_view what) {
    Result<Pfs0> files = Pfs0::OpenHfs0(std::move(storage));
    if (!files) {
        return Failf(Errc::kCorrupt, "{}: {}", what, files.error().message());
    }
    return files;
}

Result<Pfs0> OpenCard(const StoragePtr& image) {
    const Result<std::uint64_t> root_offset = ReadStruct<std::uint64_t>(*image, kRootOffset);
    if (!root_offset) {
        return std::unexpected(root_offset.error());
    }
    if (*root_offset > image->Size()) {
        return Failf(Errc::kCorrupt,
                     "the game card's partitions start at {:#x}, past the end of the file ({:#x} bytes)", *root_offset,
                     image->Size());
    }
    Result<StoragePtr> root_storage =
        MakeSubStorage(image, *root_offset, image->Size() - *root_offset, "the game card's partitions");
    if (!root_storage) {
        return std::unexpected(std::move(root_storage).error());
    }
    const Result<Pfs0> root = OpenPartition(std::move(*root_storage), "the game card's partitions");
    if (!root) {
        return std::unexpected(root.error());
    }
    const Pfs0Entry* entry = root->Find("secure");
    if (entry == nullptr) {
        return Fail(Errc::kCorrupt, "the game card has no secure partition");
    }
    Result<StoragePtr> secure = root->OpenEntry(*entry);
    if (!secure) {
        return std::unexpected(std::move(secure).error());
    }
    return OpenPartition(std::move(*secure), "the game card's secure partition");
}

}  // namespace

Result<GamePackage> OpenGamePackage(StoragePtr storage) {
    const std::uint64_t size = storage->Size();
    if (size >= sizeof(kPfs0Magic)) {
        const Result<std::uint32_t> magic = ReadStruct<std::uint32_t>(*storage, 0);
        if (!magic) {
            return std::unexpected(magic.error());
        }
        if (*magic == kPfs0Magic) {
            Result<Pfs0> files = Pfs0::Open(std::move(storage));
            if (!files) {
                return std::unexpected(std::move(files).error());
            }
            return GamePackage{.files = std::move(*files)};
        }
    }
    for (const std::uint64_t start : {std::uint64_t{0}, kKeyAreaSize}) {
        if (!RangeFits(start, kCardHeaderSize, size)) {
            break;
        }
        const Result<std::uint32_t> magic = ReadStruct<std::uint32_t>(*storage, start + kCardMagicOffset);
        if (!magic) {
            return std::unexpected(magic.error());
        }
        if (*magic != kCardMagic) {
            continue;
        }
        const Result<StoragePtr> image = MakeSubStorage(storage, start, size - start, "the game card's image");
        if (!image) {
            return std::unexpected(image.error());
        }
        Result<Pfs0> files = OpenCard(*image);
        if (!files) {
            return std::unexpected(std::move(files).error());
        }
        return GamePackage{.files = std::move(*files), .game_card = true};
    }
    return Fail(Errc::kInvalidArgument, "neither an NSP nor an XCI");
}

}  // namespace biwa::nx
