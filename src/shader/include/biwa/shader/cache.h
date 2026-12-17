// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/core/record_file.h"
#include "biwa/core/sha256.h"
#include "biwa/shader/translate.h"

// Translated programs kept on disk, so that a game's next run does not translate them again
// (docs/design/07-shaders.md, "Caches").

namespace biwa::shader {

// What a translation's result depends on, hashed: the translator (Biwa's version, a hash of the
// sources the translation is built from, and the cache's format), the depth mode and float controls, and each stage's
// kind, code and constants (up to its extent), inputs, code offset and workgroup.
Sha256Digest TranslationKey(std::span<const StageCode> stages, DepthMode depth, const FloatControls& floats);

// The translator the cache's files are for: a file of another is not read.
std::string TranslatorId();

// The cache: a file of records (a RecordFile), each a key and a program's translated stages, read
// whole when it is opened and added to as programs are translated. A file of another translator is
// started again, and one damaged from some record on is written again with the records before;
// where the file cannot be written, the cache works on in memory alone.
class TranslationCache {
   public:
    explicit TranslationCache(std::filesystem::path file);
    TranslationCache(const TranslationCache&) = delete;
    TranslationCache& operator=(const TranslationCache&) = delete;
    TranslationCache(TranslationCache&&) = delete;
    TranslationCache& operator=(TranslationCache&&) = delete;
    ~TranslationCache() = default;

    [[nodiscard]] std::optional<std::vector<Translated>> Find(const Sha256Digest& key) const;
    // Adds a program translated in `ns` of host time.
    void Add(const Sha256Digest& key, const std::vector<Translated>& program, std::uint64_t ns = 0);

    struct Stats {
        std::size_t loaded = 0;  // programs read from the file
        std::size_t hits = 0;
        std::size_t misses = 0;
        std::uint64_t translate_ns = 0;  // the host time the misses' translations took
    };
    [[nodiscard]] Stats stats() const;
    // What went wrong with the file, if anything ("" when nothing did): a message for people.
    [[nodiscard]] std::string problem() const;

   private:
    mutable std::mutex mutex_;
    RecordFile file_;
    std::map<Sha256Digest, std::vector<std::byte>> records_;  // the stages, as written
    mutable Stats stats_;
};

// TranslateProgram through the cache (none: translated every time): a program found there is not
// translated, and one translated is added.
Result<std::vector<Translated>> TranslateProgramCached(TranslationCache* cache, std::span<const StageCode> stages,
                                                       DepthMode depth = DepthMode::kNearIsZero,
                                                       const FloatControls& floats = {});

// A program's stages as the cache keeps them, and back (Errc::kCorrupt for bytes that are not).
std::vector<std::byte> SerializeProgram(const std::vector<Translated>& program);
Result<std::vector<Translated>> DeserializeProgram(std::span<const std::byte> bytes);

}  // namespace biwa::shader
