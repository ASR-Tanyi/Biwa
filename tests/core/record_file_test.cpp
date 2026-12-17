// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// A file of records kept between runs: read back whole, started again when its header is another's,
// cut at the first damaged record, and kept in memory where it cannot be written.
#include "biwa/core/record_file.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/core/file.h"
#include "support/temp_dir.h"

namespace {

std::vector<std::byte> Bytes(std::string_view text) {
    const auto bytes = std::as_bytes(std::span(text));
    return {bytes.begin(), bytes.end()};
}

TEST(RecordFileTest, KeepsRecordsAcrossRunsAndCutsAtDamage) {
    const biwa::test::TempDir dir;
    const std::filesystem::path path = dir.path() / "sub" / "records.bin";
    const std::vector<std::byte> header = Bytes("HEADER-1");
    {
        biwa::RecordFile file(path, header);
        EXPECT_TRUE(file.records().empty());
        EXPECT_EQ(file.problem(), "");
        file.Append(Bytes("first"));
        file.Append(Bytes(""));
        file.Append(Bytes("third record"));
    }
    {
        const biwa::RecordFile file(path, header);
        ASSERT_EQ(file.records().size(), 3U);
        EXPECT_EQ(file.records()[0], Bytes("first"));
        EXPECT_TRUE(file.records()[1].empty());
        EXPECT_EQ(file.records()[2], Bytes("third record"));
    }
    // A run that stopped in the middle of writing the last record: the first two are kept, and the
    // file is whole again.
    biwa::Result<std::vector<std::byte>> bytes = biwa::ReadFileBytes(path);
    ASSERT_TRUE(bytes);
    bytes->resize(bytes->size() - 6);
    ASSERT_TRUE(biwa::WriteFileAtomic(path, *bytes));
    {
        const biwa::RecordFile file(path, header);
        EXPECT_EQ(file.records().size(), 2U);
        EXPECT_NE(file.problem().find("damaged"), std::string::npos) << file.problem();
    }
    {
        biwa::RecordFile file(path, header);
        EXPECT_EQ(file.records().size(), 2U);
        EXPECT_EQ(file.problem(), "");
        // A record whose bytes changed (its check word no longer matches) ends what is read.
        file.Append(Bytes("fourth"));
    }
    bytes = biwa::ReadFileBytes(path);
    ASSERT_TRUE(bytes);
    (*bytes)[header.size() + 4] ^= std::byte{1};  // in "first"
    ASSERT_TRUE(biwa::WriteFileAtomic(path, *bytes));
    EXPECT_TRUE(biwa::RecordFile(path, header).records().empty());
    // Rewritten with what a reader keeps.
    {
        biwa::RecordFile file(path, header);
        file.Append(Bytes("a"));
        file.Append(Bytes("b"));
    }
    {
        biwa::RecordFile file(path, header);
        ASSERT_EQ(file.records().size(), 2U);
        file.Rewrite({Bytes("b")});
    }
    EXPECT_EQ(biwa::RecordFile(path, header).records(), std::vector<std::vector<std::byte>>{Bytes("b")});
    // Another header: started again.
    const biwa::RecordFile other(path, Bytes("HEADER-2"));
    EXPECT_TRUE(other.records().empty());
    EXPECT_NE(other.problem().find("started again"), std::string::npos) << other.problem();
    EXPECT_TRUE(biwa::RecordFile(path, header).records().empty());
}

TEST(RecordFileTest, KeepsWhatItCannotWriteInMemory) {
    const biwa::test::TempDir dir;
    std::ofstream(dir.path() / "file") << "x";
    biwa::RecordFile file(dir.path() / "file" / "records.bin", Bytes("H"));  // its folder is a file
    EXPECT_FALSE(file.writable());
    EXPECT_NE(file.problem(), "");
    file.Append(Bytes("nothing written"));
    EXPECT_FALSE(file.writable());
}

}  // namespace
