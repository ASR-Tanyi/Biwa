// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// In the address space test program: the loader maps into the process's guest window.

#include "biwa/rt/loader.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/core/hex.h"
#include "biwa/rt/address_space.h"
#include "support/temp_dir.h"

namespace {

using biwa::rt::kPermissionExecute;
using biwa::rt::kPermissionRead;
using biwa::rt::kPermissionWrite;
using biwa::rt::MemoryInfo;
using biwa::rt::MemoryProperties;
using biwa::rt::MemoryState;
using biwa::rt::ModuleFile;

constexpr std::uint64_t kPage = 0x1000;
constexpr std::uint64_t kBase = biwa::rt::kCodeRegion.base;

// A module of three pages, one per segment, and .bss into a fourth; each byte of the image is
// `fill`.
ModuleFile Module(std::string name, std::uint8_t fill) {
    ModuleFile file{.name = std::move(name),
                    .image = std::vector<std::byte>(3 * kPage, std::byte{fill}),
                    .text = {0, kPage},
                    .rodata = {kPage, kPage},
                    .data = {2 * kPage, kPage - 0x10},
                    .bss_size = 0x20};
    file.build_id[0] = fill;
    return file;
}

BiwaModule TableEntry(const ModuleFile& file, std::uint64_t base) {
    BiwaModule entry{file.name.c_str(), base, file.PageSize(), {}};
    std::memcpy(entry.build_id, file.build_id.data(), file.build_id.size());
    return entry;
}

class LoaderTest : public ::testing::Test {
   protected:
    void TearDown() override { EXPECT_TRUE(biwa::rt::DecommitGuest(kBase, 16 * kPage)); }

    biwa::rt::Kernel kernel_{biwa::rt::ProcessInfo{}};
    std::vector<ModuleFile> files_{Module("rtld", 0x11), Module("main", 0x22)};
    std::vector<BiwaModule> table_{TableEntry(files_[0], kBase), TableEntry(files_[1], kBase + (4 * kPage))};
};

// One block of code memory, then each segment's permissions: R-X, R--, and RW- for .data with
// .bss (CodeData); the next module starts on the page after.
TEST_F(LoaderTest, MapsTheModulesAsHorizonsLoaderDoes) {
    ASSERT_TRUE(biwa::rt::LoadModules(kernel_, table_, files_, {}));
    const auto block = [&](std::uint64_t base, std::uint64_t size, MemoryState state, std::uint32_t permission) {
        return MemoryInfo{base, size, MemoryProperties{.state = state, .permission = permission}};
    };
    for (const std::uint64_t base : {kBase, kBase + (4 * kPage)}) {
        EXPECT_EQ(kernel_.memory().Query(base),
                  block(base, kPage, MemoryState::kCode, kPermissionRead | kPermissionExecute));
        EXPECT_EQ(kernel_.memory().Query(base + kPage),
                  block(base + kPage, kPage, MemoryState::kCode, kPermissionRead));
        EXPECT_EQ(kernel_.memory().Query(base + (3 * kPage)),
                  block(base + (2 * kPage), 2 * kPage, MemoryState::kCodeData, kPermissionRead | kPermissionWrite));
    }
    EXPECT_EQ(kernel_.memory().Query(kBase + (8 * kPage)).properties.state, MemoryState::kFree);
    EXPECT_EQ(sem_read(kBase + 8, 8), 0x1111'1111'1111'1111U);
    EXPECT_EQ(sem_read(kBase + (4 * kPage) + (3 * kPage) - 8, 8), 0x2222'2222'2222'2222U);  // .data's last byte
    EXPECT_EQ(sem_read(kBase + (3 * kPage), 8), 0U);                                        // .bss
}

TEST_F(LoaderTest, WritesThePortsPatches) {
    const std::array<std::uint32_t, 2> words = {0xD503201F, 0xD65F03C0};
    const std::array<BiwaPatch, 1> patches = {{{kBase + (4 * kPage) + 0x40, 2, words.data()}}};
    ASSERT_TRUE(biwa::rt::LoadModules(kernel_, table_, files_, patches));
    EXPECT_EQ(sem_read(kBase + (4 * kPage) + 0x3C, 4), 0x2222'2222U);
    EXPECT_EQ(sem_read(kBase + (4 * kPage) + 0x40, 4), 0xD503201FU);
    EXPECT_EQ(sem_read(kBase + (4 * kPage) + 0x44, 4), 0xD65F03C0U);
    EXPECT_EQ(sem_read(kBase + (4 * kPage) + 0x48, 4), 0x2222'2222U);

    const std::array<BiwaPatch, 1> outside = {{{kBase + kPage - 4, 2, words.data()}}};  // runs into .rodata
    EXPECT_EQ(biwa::rt::LoadModules(kernel_, table_, files_, outside).error().code(), biwa::Errc::kInvalidArgument);
}

// A module whose build ID is not the executable's stops the load before anything is mapped.
TEST_F(LoaderTest, RefusesModulesTheExecutableWasNotBuiltFrom) {
    files_[1].build_id[5] = 0x99;
    const biwa::Status loaded = biwa::rt::LoadModules(kernel_, table_, files_, {});
    ASSERT_FALSE(loaded);
    EXPECT_EQ(loaded.error().code(), biwa::Errc::kInvalidArgument);
    EXPECT_TRUE(loaded.error().message().starts_with("main has changed: its build ID is 220000000099"))
        << loaded.error();
    EXPECT_EQ(kernel_.memory().Query(kBase).properties.state, MemoryState::kFree);

    files_[1].build_id[5] = 0;
    table_[1].size += kPage;
    EXPECT_EQ(biwa::rt::LoadModules(kernel_, table_, files_, {}).error().code(), biwa::Errc::kCorrupt);
    table_[1].size -= kPage;
    table_[1].base -= kPage;  // into rtld's .bss
    EXPECT_EQ(biwa::rt::LoadModules(kernel_, table_, files_, {}).error().code(), biwa::Errc::kCorrupt);
}

TEST(ModuleFileTest, ReadsTheWorkFoldersModule) {
    const biwa::test::TempDir work;
    std::filesystem::create_directories(work / "modules");
    std::ofstream(work / "modules" / "main.bin", std::ios::binary) << std::string(0x2100, 'x');
    const std::string id = "ab" + std::string(62, '0');
    const auto describe = [&](const std::string& data_size) {
        std::ofstream(work / "modules" / "main.json") << R"({"name": "main", "build_id": ")" + id +
                                                             R"(", "image_size": 8448, "bss_size": 4096,
                "segments": {"text": {"memory_offset": 0, "size": 4096, "file_size": 10, "compressed": true},
                             "rodata": {"memory_offset": 4096, "size": 4096, "file_size": 10, "compressed": true},
                             "data": {"memory_offset": 8192, "size": )" +
                                                             data_size + R"(, "file_size": 10, "compressed": true}}})";
    };
    describe("256");
    const biwa::Result<ModuleFile> file = biwa::rt::ReadModuleFile(work.path(), "main");
    ASSERT_TRUE(file) << file.error();
    EXPECT_EQ(file->name, "main");
    EXPECT_EQ(file->build_id[0], 0xAB);
    EXPECT_EQ(file->image.size(), 0x2100U);
    EXPECT_EQ(file->data.offset, 0x2000U);
    EXPECT_EQ(file->data.size, 0x100U);
    EXPECT_EQ(file->bss_size, 0x1000U);
    EXPECT_EQ(file->PageSize(), 0x4000U);  // 0x2100 + 0x1000, in pages

    describe("257");  // past the image
    EXPECT_EQ(biwa::rt::ReadModuleFile(work.path(), "main").error().code(), biwa::Errc::kCorrupt);
    describe("\"256\"");
    EXPECT_EQ(biwa::rt::ReadModuleFile(work.path(), "main").error().code(), biwa::Errc::kCorrupt);
    EXPECT_EQ(biwa::rt::ReadModuleFile(work.path(), "sdk").error().code(), biwa::Errc::kNotFound);
}

TEST(ProcessInfoTest, ReadsTheWorkFoldersNpdm) {
    const biwa::test::TempDir work;
    const auto write = [&](const std::string& handles) {
        std::ofstream(work / "npdm.json") << R"({"name": "Application", "program_id": "0100000000010000",
            "is_64bit": true, "address_space_type": 3,
            "main_thread": {"priority": 44, "core": 1, "stack_size": 1048576}, "system_resource_size": 0,
            "thread_priorities": {"highest": 24, "lowest": 59}, "cores": {"min": 0, "max": 2},
            "svcs": [1, 2], "services": ["lm", "time:*"], "kernel_version": null, "handle_table_size": )" +
                                                 handles + R"(, "program_type": null, "debug_flags": null})";
    };
    write("512");
    const biwa::Result<biwa::rt::ProcessInfo> process = biwa::rt::ReadProcessInfo(work.path());
    ASSERT_TRUE(process) << process.error();
    EXPECT_EQ(process->program_id, 0x0100'0000'0001'0000U);
    EXPECT_EQ(process->core_mask, 0b111U);
    EXPECT_EQ(process->priority_mask, 0x0FFF'FFFF'FF00'0000U);  // 24 to 59
    EXPECT_EQ(process->main_thread_priority, 44U);
    EXPECT_EQ(process->ideal_core, 1);
    EXPECT_EQ(process->main_stack_size, 0x10'0000U);
    EXPECT_EQ(process->handle_table_size, 512U);
    EXPECT_EQ(process->services, (std::vector<std::string>{"lm", "time:*"}));
    EXPECT_TRUE(process->is_application);
    EXPECT_EQ(process->memory_size, std::uint64_t{3285} << 20);
    EXPECT_NE(process->random_entropy, biwa::rt::ReadProcessInfo(work.path())->random_entropy);

    write("null");
    EXPECT_EQ(biwa::rt::ReadProcessInfo(work.path())->handle_table_size, 0U);
    write("\"512\"");
    EXPECT_EQ(biwa::rt::ReadProcessInfo(work.path()).error().code(), biwa::Errc::kCorrupt);
    std::ofstream(work / "npdm.json") << R"({"program_id": "0100000000010000",
        "main_thread": {"priority": 44, "core": 1, "stack_size": 1048576}})";  // an older extract's
    const biwa::Result<biwa::rt::ProcessInfo> older = biwa::rt::ReadProcessInfo(work.path());
    ASSERT_FALSE(older);
    EXPECT_EQ(older.error().code(), biwa::Errc::kCorrupt);
    EXPECT_NE(older.error().message().find("extract again"), std::string::npos);
}

}  // namespace
