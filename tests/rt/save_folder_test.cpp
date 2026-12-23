// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// Save data commits on the host's disk, cut short at every step: what is found the next time is
// the last commit or the new one, whole, never a mix or part of them. (What the game sees of save
// data is tested end to end by guest.fs.)

#include "services/save_folder.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/core/file.h"
#include "support/temp_dir.h"

namespace {

namespace fs = std::filesystem;
using biwa::rt::services::CommitSave;
using biwa::rt::services::PrepareSave;
using biwa::rt::services::SaveWorkingFolder;
using Contents = std::map<std::string, std::string>;  // each file's text, by its path

void Write(const fs::path& path, std::string_view text) {
    fs::create_directories(path.parent_path());
    ASSERT_TRUE(biwa::WriteFileAtomic(path, std::as_bytes(std::span(text))));
}

Contents Read(const fs::path& folder) {
    Contents contents;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(folder)) {
        if (entry.is_regular_file()) {
            contents[entry.path().lexically_relative(folder).generic_string()] =
                biwa::ReadFileText(entry.path()).value_or("unreadable");
        }
    }
    return contents;
}

Contents Last() { return {{"slot/game.sav", "last"}, {"slot/gone.sav", "last"}, {"system.sav", "last"}}; }
Contents Next() { return {{"slot/game.sav", "next, and longer"}, {"system.sav", "next"}, {"new/more.sav", "next"}}; }

void Fill(const fs::path& folder, const Contents& contents) {
    for (const auto& [path, text] : contents) {
        Write(folder / path, text);
    }
}

TEST(SaveFolderTest, KeepsWhatWasCommittedAndDropsWhatWasNot) {
    const biwa::test::TempDir dir;
    const fs::path root = dir.path() / "save" / "account";
    ASSERT_TRUE(PrepareSave(root));
    EXPECT_TRUE(Read(SaveWorkingFolder(root)).empty());  // new
    Fill(SaveWorkingFolder(root), Last());
    ASSERT_TRUE(CommitSave(root));
    Write(SaveWorkingFolder(root) / "system.sav", "not committed");
    ASSERT_TRUE(PrepareSave(root));
    EXPECT_EQ(Read(SaveWorkingFolder(root)), Last());

    fs::remove_all(SaveWorkingFolder(root));
    Fill(SaveWorkingFolder(root), Next());
    ASSERT_TRUE(CommitSave(root));
    ASSERT_TRUE(CommitSave(root));  // and again, with nothing changed
    ASSERT_TRUE(PrepareSave(root));
    EXPECT_EQ(Read(SaveWorkingFolder(root)), Next());
    std::size_t folders = 0;  // the committed copy and the working one: nothing of the commits is left
    for ([[maybe_unused]] const fs::directory_entry& entry : fs::directory_iterator(root)) {
        ++folders;
    }
    EXPECT_EQ(folders, 2U);
}

TEST(SaveFolderTest, FindsOneWholeCommitWhereverTheNextWasCutShort) {
    struct Cut {
        std::string_view when;
        std::function<void(const fs::path&)> leave;  // the folders as the commit leaves them there
        Contents found;
    };
    const std::vector<Cut> cuts = {
        {"copying the working copy", [](const fs::path& root) { Write(root / "_/slot/game.sav", "ne"); }, Last()},
        {"before the first rename", [](const fs::path& root) { Fill(root / "_", Next()); }, Last()},
        {"between the renames",
         [](const fs::path& root) {
             Fill(root / "_", Next());
             fs::rename(root / "0", root / "old");
         },
         Next()},
        {"before removing the last commit",
         [](const fs::path& root) {
             fs::rename(root / "0", root / "old");
             Fill(root / "0", Next());
         },
         Next()},
        {"removing the last commit",
         [](const fs::path& root) {
             fs::rename(root / "0", root / "old");
             fs::remove(root / "old/system.sav");
             Fill(root / "0", Next());
         },
         Next()},
    };
    for (const Cut& cut : cuts) {
        const biwa::test::TempDir dir;
        const fs::path& root = dir.path();
        ASSERT_TRUE(PrepareSave(root));
        Fill(SaveWorkingFolder(root), Last());
        ASSERT_TRUE(CommitSave(root));
        cut.leave(root);
        ASSERT_TRUE(PrepareSave(root)) << cut.when;
        EXPECT_EQ(Read(SaveWorkingFolder(root)), cut.found) << cut.when;
        // And it goes on from there.
        Write(SaveWorkingFolder(root) / "system.sav", "after");
        ASSERT_TRUE(CommitSave(root)) << cut.when;
        ASSERT_TRUE(PrepareSave(root)) << cut.when;
        EXPECT_EQ(Read(SaveWorkingFolder(root)).at("system.sav"), "after") << cut.when;
    }
}

}  // namespace
