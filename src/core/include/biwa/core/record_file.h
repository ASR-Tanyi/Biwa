// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

// A file of records kept between runs (the shader and pipeline caches): a header that says whose it
// is, then records, each its length (32-bit), its bytes and a check word (FNV-1a of them); read
// whole when it is opened, and added to at its end.

namespace biwa {

class RecordFile {
   public:
    // Opens the file and reads its records. A file that is missing, or whose header is not `header`
    // (another program's, or another version's), is started again with the header alone; one damaged
    // from some record on (a run stopped while writing it) is written again with the records before
    // the damage. A file that cannot be written leaves the records in memory alone, and Append then
    // writes nothing; problem() says what happened, for people.
    RecordFile(std::filesystem::path path, std::span<const std::byte> header);

    // The records read when it was opened.
    [[nodiscard]] const std::vector<std::vector<std::byte>>& records() const { return records_; }
    // Adds a record at the end of the file (not to records()). Not safe to call from two threads at once.
    void Append(std::span<const std::byte> record);
    // Drops records the reader could not use: the file is written again with `kept`.
    void Rewrite(const std::vector<std::vector<std::byte>>& kept);

    [[nodiscard]] bool writable() const { return writable_; }
    [[nodiscard]] const std::string& problem() const { return problem_; }

    // The bytes a record takes in the file.
    static std::vector<std::byte> Framed(std::span<const std::byte> record);

   private:
    void WriteAll(const std::vector<std::vector<std::byte>>& records);

    std::filesystem::path path_;
    std::vector<std::byte> header_;
    std::vector<std::vector<std::byte>> records_;
    bool writable_ = true;
    std::string problem_;
};

}  // namespace biwa
