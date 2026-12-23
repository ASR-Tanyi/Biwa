// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The translation cache: programs' stages written and read back whole, keys that change with
// everything a translation depends on, and the file kept across runs, started again when it is
// another translator's, and cut at the first damaged record.
#include "biwa/shader/cache.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "biwa/core/file.h"
#include "biwa/shader/translate.h"
#include "shader/maxwell.h"
#include "support/temp_dir.h"

namespace {

using biwa::shader::Stage;
using biwa::shader::StageCode;
using biwa::shader::Translated;
using biwa::shader::TranslationCache;
using namespace biwa::test::maxwell;  // NOLINT(google-build-using-namespace): the encoders

bool Same(const std::vector<Translated>& a, const std::vector<Translated>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].stage != b[i].stage || a[i].spirv != b[i].spirv || a[i].constant_buffers != b[i].constant_buffers ||
            a[i].storage_buffers != b[i].storage_buffers || a[i].textures != b[i].textures ||
            a[i].images != b[i].images || a[i].inputs != b[i].inputs) {
            return false;
        }
    }
    return true;
}

std::vector<Translated> Everything() {
    Translated vertex{
        .stage = Stage::kVertex,
        .spirv = {0x07230203, 1, 2, 3},
        .constant_buffers = {{.index = 1, .binding = 0, .size = 64}, {.index = 3, .binding = 1, .size = 16}},
        .storage_buffers = {{.offset = 0x110, .binding = 2, .written = true, .uniform = false}},
        .textures = {},
        .images = {},
        .inputs = {0, 3}};
    Translated fragment{.stage = Stage::kFragment,
                        .spirv = {0x07230203, 9},
                        .constant_buffers = {},
                        .storage_buffers = {{.offset = 0x210, .binding = 3, .written = false, .uniform = true}},
                        .textures = {{.offset = 0x20,
                                      .binding = 4,
                                      .type = biwa::shader::TextureType::kCube,
                                      .assumed_2d = false,
                                      .depth = true}},
                        .images = {{.offset = 0x120,
                                    .binding = 5,
                                    .type = biwa::shader::TextureType::k2DArray,
                                    .written = true,
                                    .read = true}},
                        .inputs = {}};
    return {vertex, fragment};
}

TEST(TranslationCacheTest, WritesAProgramsStagesAndReadsThemBack) {
    const std::vector<Translated> program = Everything();
    const std::vector<std::byte> bytes = biwa::shader::SerializeProgram(program);
    biwa::Result<std::vector<Translated>> back = biwa::shader::DeserializeProgram(bytes);
    ASSERT_TRUE(back) << back.error();
    EXPECT_TRUE(Same(*back, program));
    for (const std::size_t cut : {std::size_t{0}, std::size_t{3}, bytes.size() / 2, bytes.size() - 1}) {
        EXPECT_FALSE(biwa::shader::DeserializeProgram(std::span(bytes).first(cut))) << cut;
    }
    std::vector<std::byte> longer = bytes;
    longer.push_back(std::byte{0});
    EXPECT_FALSE(biwa::shader::DeserializeProgram(longer));
}

TEST(TranslationCacheTest, KeysChangeWithWhatATranslationDependsOn) {
    std::vector<std::byte> code = StageBytes(kFragmentHeader, 0xF, {Mov32i(0, Bits(1.0F)), kExit});
    const std::vector<std::byte> constants = {std::byte{1}, std::byte{2}};
    const StageCode stage{.stage = Stage::kFragment, .bytes = code, .constants = constants};
    const auto key = [](const StageCode& code_of, biwa::shader::DepthMode depth = biwa::shader::DepthMode::kNearIsZero,
                        const biwa::shader::FloatControls& floats = {}) {
        return biwa::shader::TranslationKey(std::span(&code_of, 1), depth, floats);
    };
    const biwa::Sha256Digest base = key(stage);
    EXPECT_EQ(key(stage), base);
    std::vector<std::byte> other_code = code;
    other_code.back() ^= std::byte{1};
    StageCode changed = stage;
    changed.bytes = other_code;
    EXPECT_NE(key(changed), base);
    const std::vector<std::byte> other_constants = {std::byte{1}, std::byte{3}};
    changed = stage;
    changed.constants = other_constants;
    EXPECT_NE(key(changed), base);
    changed = stage;
    changed.inputs[2] = biwa::shader::InputType::kSignedInt;
    EXPECT_NE(key(changed), base);
    // The alpha test: whether there is one, its function and its reference.
    using biwa::shader::AlphaFunction;
    changed = stage;
    changed.alpha_test = {.function = AlphaFunction::kGreater, .reference = 0.5F};
    const biwa::Sha256Digest tested = key(changed);
    EXPECT_NE(tested, base);
    changed.alpha_test->reference = 0.25F;
    EXPECT_NE(key(changed), tested);
    changed.alpha_test = {.function = AlphaFunction::kGreaterOrEqual, .reference = 0.5F};
    EXPECT_NE(key(changed), tested);
    EXPECT_NE(key(stage, biwa::shader::DepthMode::kNearIsMinusW), base);
    EXPECT_NE(key(stage, biwa::shader::DepthMode::kNearIsZero, {.denorm_flush_32 = true}), base);
    // Bytes past the stage's extent are not its own: they change nothing.
    std::vector<std::byte> padded = code;
    padded.resize(code.size() + 64, std::byte{0xAA});
    StageCode bounded{.stage = Stage::kFragment, .bytes = padded, .constants = constants, .extent = code.size()};
    EXPECT_EQ(key(bounded), base);
    padded.back() = std::byte{0x55};
    EXPECT_EQ(key(bounded), base);
}

TEST(TranslationCacheTest, KeepsTranslatedProgramsAcrossRuns) {
    const biwa::test::TempDir dir;
    const std::filesystem::path file = dir.path() / "cache" / "shaders.bin";
    const std::vector<std::byte> code = StageBytes(kFragmentHeader, 0xF, {Mov32i(0, Bits(1.0F)), kExit});
    const StageCode stage{.stage = Stage::kFragment, .bytes = code};
    std::vector<Translated> first;
    {
        TranslationCache cache(file);
        EXPECT_EQ(cache.problem(), "");
        biwa::Result<std::vector<Translated>> translated =
            biwa::shader::TranslateProgramCached(&cache, std::span(&stage, 1));
        ASSERT_TRUE(translated) << translated.error();
        first = *translated;
        translated = biwa::shader::TranslateProgramCached(&cache, std::span(&stage, 1));
        ASSERT_TRUE(translated);
        EXPECT_TRUE(Same(*translated, first));
        EXPECT_EQ(cache.stats().misses, 1U);
        EXPECT_EQ(cache.stats().hits, 1U);
        EXPECT_GT(cache.stats().translate_ns, 0U);
    }
    // The next run: read from the file, not translated again.
    {
        TranslationCache cache(file);
        EXPECT_EQ(cache.stats().loaded, 1U);
        biwa::Result<std::vector<Translated>> translated =
            biwa::shader::TranslateProgramCached(&cache, std::span(&stage, 1));
        ASSERT_TRUE(translated);
        EXPECT_TRUE(Same(*translated, first));
        EXPECT_EQ(cache.stats().hits, 1U);
        EXPECT_EQ(cache.stats().misses, 0U);
        cache.Add(biwa::Sha256Digest{1}, Everything());
    }
    biwa::Result<std::vector<std::byte>> bytes = biwa::ReadFileBytes(file);
    ASSERT_TRUE(bytes);
    // Damage in the second record: the first is kept, and the file cut there.
    {
        std::vector<std::byte> damaged = *bytes;
        damaged.back() ^= std::byte{0xFF};  // the second record's check word
        ASSERT_TRUE(biwa::WriteFileAtomic(file, damaged));
        TranslationCache cache(file);
        EXPECT_EQ(cache.stats().loaded, 1U);
        EXPECT_NE(cache.problem().find("damaged"), std::string::npos) << cache.problem();
        EXPECT_TRUE(cache.Find(biwa::shader::TranslationKey(std::span(&stage, 1), {}, {})));
        EXPECT_FALSE(cache.Find(biwa::Sha256Digest{1}));
    }
    EXPECT_EQ(TranslationCache(file).stats().loaded, 1U);  // written again, whole
    // A half-written last record (the process stopped while writing it) is damage too.
    {
        TranslationCache cache(file);
        cache.Add(biwa::Sha256Digest{2}, Everything());
    }
    bytes = biwa::ReadFileBytes(file);
    ASSERT_TRUE(bytes);
    bytes->resize(bytes->size() - 5);
    ASSERT_TRUE(biwa::WriteFileAtomic(file, *bytes));
    EXPECT_EQ(TranslationCache(file).stats().loaded, 1U);
    // Another translator's file: started again.
    {
        std::vector<std::byte> other = *bytes;
        other[12] ^= std::byte{1};  // in the translator's ID
        ASSERT_TRUE(biwa::WriteFileAtomic(file, other));
        TranslationCache cache(file);
        EXPECT_EQ(cache.stats().loaded, 0U);
        EXPECT_NE(cache.problem().find("another Biwa build"), std::string::npos) << cache.problem();
    }
    EXPECT_EQ(TranslationCache(file).problem(), "");
}

TEST(TranslationCacheTest, WorksInMemoryWhereItCannotWrite) {
    const biwa::test::TempDir dir;
    const std::filesystem::path blocker = dir.path() / "file";
    std::ofstream(blocker) << "x";
    TranslationCache cache(blocker / "shaders.bin");  // its folder is a file
    EXPECT_NE(cache.problem(), "");
    cache.Add(biwa::Sha256Digest{3}, Everything());
    const std::optional<std::vector<Translated>> found = cache.Find(biwa::Sha256Digest{3});
    EXPECT_TRUE(Same(found.value_or(std::vector<Translated>{}), Everything()));
}

}  // namespace
