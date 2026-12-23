// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/shader/cache.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "biwa/core/record_file.h"
#include "biwa/core/sha256.h"
#include "biwa/core/version.h"

namespace biwa::shader {

std::string_view TranslatorSourceHash();  // generated (cmake/BiwaSourceHash.cmake)

namespace {

// The file (a RecordFile): the magic and the translator's ID (a 32-bit length, then its bytes); each
// record a key (32 bytes), then the program's stages.
constexpr std::array<char, 8> kMagic = {'B', 'I', 'W', 'A', 'S', 'H', 'D', 'C'};
constexpr std::uint32_t kFormat = 2;

class Writer {
   public:
    void Bytes(std::span<const std::byte> bytes) { out_.insert(out_.end(), bytes.begin(), bytes.end()); }
    template <class T>
    void Put(T value) {
        static_assert(std::endian::native == std::endian::little);
        Bytes(std::as_bytes(std::span(&value, 1)));
    }
    void Bool(bool value) { Put(static_cast<std::uint8_t>(value ? 1 : 0)); }
    std::vector<std::byte> Take() { return std::move(out_); }

   private:
    std::vector<std::byte> out_;
};

class Reader {
   public:
    explicit Reader(std::span<const std::byte> bytes) : bytes_(bytes) {}
    template <class T>
    bool Get(T& value) {
        if (bytes_.size() - at_ < sizeof(T)) {
            return false;
        }
        std::memcpy(&value, bytes_.data() + at_, sizeof(T));
        at_ += sizeof(T);
        return true;
    }
    bool Bool(bool& value) {
        std::uint8_t byte = 0;
        if (!Get(byte) || byte > 1) {
            return false;
        }
        value = byte == 1;
        return true;
    }
    bool Count(std::size_t& count, std::size_t each) {
        std::uint32_t n = 0;
        if (!Get(n) || n > (bytes_.size() - at_) / std::max<std::size_t>(each, 1)) {
            return false;
        }
        count = n;
        return true;
    }
    [[nodiscard]] bool done() const { return at_ == bytes_.size(); }

   private:
    std::span<const std::byte> bytes_;
    std::size_t at_ = 0;
};

std::vector<std::byte> Header() {
    Writer header;
    header.Bytes(std::as_bytes(std::span(kMagic)));
    const std::string id = TranslatorId();
    header.Put(static_cast<std::uint32_t>(id.size()));
    header.Bytes(std::as_bytes(std::span(id)));
    return header.Take();
}

constexpr std::size_t kKeySize = std::tuple_size_v<Sha256Digest>;

std::vector<std::byte> Record(const Sha256Digest& key, std::span<const std::byte> stages) {
    std::vector<std::byte> record(kKeySize + stages.size());
    std::memcpy(record.data(), key.data(), kKeySize);
    std::ranges::copy(stages, record.begin() + kKeySize);
    return record;
}

template <class T>
void HashValue(Sha256& hash, const T& value) {
    hash.Update(std::as_bytes(std::span(&value, 1)));
}

}  // namespace

std::string TranslatorId() {
    return std::format("biwa {}, translator {}, shader cache format {}", Version(), TranslatorSourceHash(), kFormat);
}

Sha256Digest TranslationKey(std::span<const StageCode> stages, DepthMode depth, const FloatControls& floats) {
    Sha256 hash;
    const std::string id = TranslatorId();
    hash.Update(std::as_bytes(std::span(id)));
    HashValue(hash, depth);
    const std::array<bool, 5> controls = {floats.denorm_flush_32, floats.denorm_preserve_32,
                                          floats.signed_zero_inf_nan_32, floats.separate_denorms,
                                          floats.separate_rounding};
    HashValue(hash, controls);
    HashValue(hash, static_cast<std::uint64_t>(stages.size()));
    for (const StageCode& stage : stages) {
        const std::span<const std::byte> own =
            stage.extent == 0 ? stage.bytes : stage.bytes.first(std::min(stage.extent, stage.bytes.size()));
        HashValue(hash, stage.stage);
        HashValue(hash, static_cast<std::uint64_t>(own.size()));
        hash.Update(own);
        HashValue(hash, static_cast<std::uint64_t>(stage.constants.size()));
        hash.Update(stage.constants);
        HashValue(hash, stage.inputs);
        HashValue(hash, static_cast<std::uint64_t>(stage.integer_textures.size()));
        hash.Update(std::as_bytes(std::span(stage.integer_textures)));
        HashValue(hash, stage.alpha_test.has_value());
        if (stage.alpha_test) {
            HashValue(hash, stage.alpha_test->function);
            HashValue(hash, stage.alpha_test->reference);
        }
        HashValue(hash, stage.code_offset);
        HashValue(hash, stage.workgroup);
    }
    return hash.Finish();
}

std::vector<std::byte> SerializeProgram(const std::vector<Translated>& program) {
    Writer out;
    out.Put(static_cast<std::uint32_t>(program.size()));
    for (const Translated& stage : program) {
        out.Put(stage.stage);
        out.Put(static_cast<std::uint32_t>(stage.spirv.size()));
        out.Bytes(std::as_bytes(std::span(stage.spirv)));
        out.Put(static_cast<std::uint32_t>(stage.constant_buffers.size()));
        for (const ConstantBuffer& buffer : stage.constant_buffers) {
            out.Put(buffer.index);
            out.Put(buffer.binding);
            out.Put(buffer.size);
        }
        out.Put(static_cast<std::uint32_t>(stage.storage_buffers.size()));
        for (const StorageBuffer& buffer : stage.storage_buffers) {
            out.Put(buffer.offset);
            out.Put(buffer.binding);
            out.Bool(buffer.written);
            out.Bool(buffer.uniform);
        }
        out.Put(static_cast<std::uint32_t>(stage.textures.size()));
        for (const Texture& texture : stage.textures) {
            out.Put(texture.offset);
            out.Put(texture.binding);
            out.Put(texture.type);
            out.Bool(texture.assumed_2d);
            out.Bool(texture.depth);
            out.Bool(texture.integer);
        }
        out.Put(static_cast<std::uint32_t>(stage.images.size()));
        for (const Image& image : stage.images) {
            out.Put(image.offset);
            out.Put(image.binding);
            out.Put(image.type);
            out.Bool(image.written);
            out.Bool(image.read);
        }
        out.Put(static_cast<std::uint32_t>(stage.inputs.size()));
        for (const std::uint32_t input : stage.inputs) {
            out.Put(input);
        }
    }
    return out.Take();
}

Result<std::vector<Translated>> DeserializeProgram(std::span<const std::byte> bytes) {
    Reader in(bytes);
    std::vector<Translated> program;
    std::size_t stages = 0;
    bool ok = in.Count(stages, 1);
    const auto enum_ok = [](auto value, auto last) {
        return static_cast<unsigned>(value) <= static_cast<unsigned>(last);
    };
    for (std::size_t i = 0; ok && i < stages; ++i) {
        Translated stage;
        std::size_t n = 0;
        ok = in.Get(stage.stage) && enum_ok(stage.stage, Stage::kCompute) && in.Count(n, sizeof(std::uint32_t));
        for (std::size_t j = 0; ok && j < n; ++j) {
            std::uint32_t word = 0;
            ok = in.Get(word);
            stage.spirv.push_back(word);
        }
        ok = ok && in.Count(n, 12);
        for (std::size_t j = 0; ok && j < n; ++j) {
            ConstantBuffer buffer;
            ok = in.Get(buffer.index) && in.Get(buffer.binding) && in.Get(buffer.size);
            stage.constant_buffers.push_back(buffer);
        }
        ok = ok && in.Count(n, 10);
        for (std::size_t j = 0; ok && j < n; ++j) {
            StorageBuffer buffer;
            ok = in.Get(buffer.offset) && in.Get(buffer.binding) && in.Bool(buffer.written) && in.Bool(buffer.uniform);
            stage.storage_buffers.push_back(buffer);
        }
        ok = ok && in.Count(n, 12);
        for (std::size_t j = 0; ok && j < n; ++j) {
            Texture texture;
            ok = in.Get(texture.offset) && in.Get(texture.binding) && in.Get(texture.type) &&
                 enum_ok(texture.type, TextureType::kCubeArray) && in.Bool(texture.assumed_2d) &&
                 in.Bool(texture.depth) && in.Bool(texture.integer);
            stage.textures.push_back(texture);
        }
        ok = ok && in.Count(n, 11);
        for (std::size_t j = 0; ok && j < n; ++j) {
            Image image;
            ok = in.Get(image.offset) && in.Get(image.binding) && in.Get(image.type) &&
                 enum_ok(image.type, TextureType::kCubeArray) && in.Bool(image.written) && in.Bool(image.read);
            stage.images.push_back(image);
        }
        ok = ok && in.Count(n, sizeof(std::uint32_t));
        for (std::size_t j = 0; ok && j < n; ++j) {
            std::uint32_t input = 0;
            ok = in.Get(input);
            stage.inputs.push_back(input);
        }
        program.push_back(std::move(stage));
    }
    if (!ok || !in.done()) {
        return Fail(Errc::kCorrupt, "a translated program's bytes are not whole");
    }
    return program;
}

TranslationCache::TranslationCache(std::filesystem::path file) : file_(std::move(file), Header()) {
    std::vector<std::vector<std::byte>> kept;
    for (const std::vector<std::byte>& record : file_.records()) {
        if (record.size() < kKeySize || !DeserializeProgram(std::span(record).subspan(kKeySize))) {
            continue;  // written whole, but not a program this build reads
        }
        Sha256Digest key{};
        std::memcpy(key.data(), record.data(), kKeySize);
        records_[key].assign(record.begin() + kKeySize, record.end());
        kept.push_back(record);
    }
    if (kept.size() != file_.records().size()) {
        file_.Rewrite(kept);
    }
    stats_.loaded = records_.size();
}

std::optional<std::vector<Translated>> TranslationCache::Find(const Sha256Digest& key) const {
    const std::scoped_lock lock(mutex_);
    const auto found = records_.find(key);
    if (found == records_.end()) {
        ++stats_.misses;
        return std::nullopt;
    }
    Result<std::vector<Translated>> program = DeserializeProgram(found->second);
    if (!program) {  // checked when read; never here
        ++stats_.misses;
        return std::nullopt;
    }
    ++stats_.hits;
    return *std::move(program);
}

void TranslationCache::Add(const Sha256Digest& key, const std::vector<Translated>& program, std::uint64_t ns) {
    std::vector<std::byte> stages = SerializeProgram(program);
    const std::scoped_lock lock(mutex_);
    stats_.translate_ns += ns;
    if (records_.contains(key)) {
        return;
    }
    file_.Append(Record(key, stages));
    records_.emplace(key, std::move(stages));
}

TranslationCache::Stats TranslationCache::stats() const {
    const std::scoped_lock lock(mutex_);
    return stats_;
}

std::string TranslationCache::problem() const {
    const std::scoped_lock lock(mutex_);
    return file_.problem();
}

Result<std::vector<Translated>> TranslateProgramCached(TranslationCache* cache, std::span<const StageCode> stages,
                                                       DepthMode depth, const FloatControls& floats) {
    if (cache == nullptr) {
        return TranslateProgram(stages, depth, floats);
    }
    const Sha256Digest key = TranslationKey(stages, depth, floats);
    if (std::optional<std::vector<Translated>> found = cache->Find(key)) {
        return *std::move(found);
    }
    const auto start = std::chrono::steady_clock::now();
    Result<std::vector<Translated>> program = TranslateProgram(stages, depth, floats);
    if (program) {
        const auto took = std::chrono::steady_clock::now() - start;
        cache->Add(key, *program,
                   static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(took).count()));
    }
    return program;
}

}  // namespace biwa::shader
