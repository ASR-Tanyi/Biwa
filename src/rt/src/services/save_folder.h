// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

// A save data's host folder (after Atmosphère's DirectorySaveDataFileSystem): the committed contents
// in 0/, the copy the game changes in 1/. A commit copies 1/ to _/, has the disk hold it, moves 0/
// aside to old/ and renames _/ to 0/; so wherever it is cut short (the process killed, the power
// gone), 0/ is a whole copy, the last or the new one, or there is none and _/ is the new one, whole.

#include <filesystem>

#include "biwa/core/error.h"

namespace biwa::rt::services {

// Where the game's changes go.
std::filesystem::path SaveWorkingFolder(const std::filesystem::path& root);
// Finishes, or drops, a commit that was cut short, and makes the working copy from what is
// committed (nothing, for a new save data).
Status PrepareSave(const std::filesystem::path& root);
// Commits the working copy, none of whose files may be open for writing.
Status CommitSave(const std::filesystem::path& root);

}  // namespace biwa::rt::services
