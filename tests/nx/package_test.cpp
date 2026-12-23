// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/nx/package.h"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "support/pfs0_builder.h"

namespace {

using biwa::Errc;
using biwa::nx::GamePackage;
using biwa::test::Bytes;

biwa::Result<GamePackage> Open(std::vector<std::byte> bytes) {
    return biwa::nx::OpenGamePackage(biwa::nx::MakeMemoryStorage(std::move(bytes)));
}

std::string ReadFile(const GamePackage& package, std::string_view name) {
    const biwa::nx::Pfs0Entry* entry = package.files.Find(name);
    if (entry == nullptr) {
        return "none";
    }
    const auto storage = package.files.OpenEntry(*entry);
    EXPECT_TRUE(storage) << name;
    std::vector<std::byte> bytes(static_cast<std::size_t>(entry->size));
    EXPECT_TRUE(storage && (*storage)->Read(0, bytes)) << name;
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

const char* const kNca = "0123456789abcdef0123456789abcdef.nca";

TEST(GamePackageTest, OpensAnNsp) {
    const auto package = Open(biwa::test::BuildPfs0({{kNca, Bytes("program")}}));
    ASSERT_TRUE(package) << package.error();
    EXPECT_FALSE(package->game_card);
    EXPECT_EQ(ReadFile(*package, kNca), "program");
}

TEST(GamePackageTest, OpensAnXcisSecurePartition) {
    const std::vector<std::byte> card =
        biwa::test::BuildXci({{kNca, Bytes("program")}, {"rights.tik", Bytes("ticket")}});
    // As it is, and with the card's key area before it.
    std::vector<std::byte> with_key_area(0x1000, std::byte{0x11});
    with_key_area.insert(with_key_area.end(), card.begin(), card.end());
    for (const std::vector<std::byte>& image : {card, with_key_area}) {
        const auto package = Open(image);
        ASSERT_TRUE(package) << package.error();
        EXPECT_TRUE(package->game_card);
        ASSERT_EQ(package->files.entries().size(), 2U);  // none of the update partition's
        EXPECT_EQ(ReadFile(*package, kNca), "program");
        EXPECT_EQ(ReadFile(*package, "rights.tik"), "ticket");
    }
}

TEST(GamePackageTest, SaysWhatIsWrongWithAnXci) {
    const std::vector<std::byte> card = biwa::test::BuildXci({{kNca, Bytes("program")}});
    const auto error = [](std::vector<std::byte> image) {
        const auto package = Open(std::move(image));
        return package ? biwa::Error(Errc::kInternal, "opened") : package.error();
    };
    std::vector<std::byte> cut = card;
    cut.pop_back();  // a dump that stopped before the end
    EXPECT_EQ(error(cut).code(), Errc::kCorrupt);
    EXPECT_NE(error(cut).message().find("the game card's partitions: HFS0 file secure"), std::string::npos)
        << error(cut);

    std::vector<std::byte> past = card;
    biwa::test::PutU64(past, 0x130, past.size() + 1);
    EXPECT_EQ(error(past).code(), Errc::kCorrupt);

    std::vector<std::byte> overwritten = card;
    biwa::test::PutU32(overwritten, 0xF000, 0);
    EXPECT_EQ(error(overwritten).code(), Errc::kCorrupt);

    std::vector<std::byte> empty(card.begin(), card.begin() + 0xF000);
    const std::vector<std::byte> root = biwa::test::BuildHfs0({{"update", biwa::test::BuildHfs0({})}});
    empty.insert(empty.end(), root.begin(), root.end());
    EXPECT_EQ(error(empty).message(), "the game card has no secure partition");
}

TEST(GamePackageTest, RefusesWhatIsNeither) {
    for (const std::size_t size : {std::size_t{0}, std::size_t{3}, std::size_t{0x200}, std::size_t{0x3000}}) {
        const auto package = Open(std::vector<std::byte>(size));
        ASSERT_FALSE(package) << size;
        EXPECT_EQ(package.error().code(), Errc::kInvalidArgument) << size;
        EXPECT_EQ(package.error().message(), "neither an NSP nor an XCI") << size;
    }
}

}  // namespace
