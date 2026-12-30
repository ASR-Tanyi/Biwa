// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>

#include "biwa/gpu/block_linear.h"
#include "biwa/gpu/commands.h"

namespace biwa::gpu {

// Textures' texels as decoded, kept for the next time a game loads the same ones (it frees and loads
// a scene's textures each time the player comes back to it, and decoding ASTC takes many times what
// copying its texels does): `most` bytes at most, those not used for the longest let go first. What a
// texture is known by is what its texels are decoded from: its bytes' hash, their number, its format
// and how they are laid out; so one whose bytes change is another texture. Not thread-safe.
class DecodedTextures {
   public:
    struct Key {
        std::uint64_t hash = 0;  // of the storage's bytes
        std::uint64_t size = 0;  // and their number
        Format format = Format::kAstcUnorm;
        BlockLinear layout;
        bool operator==(const Key&) const = default;
    };
    struct Texels {
        explicit Texels(std::uint64_t count) : data(std::make_unique_for_overwrite<std::byte[]>(count)), size(count) {}
        [[nodiscard]] std::span<std::byte> bytes() const { return {data.get(), size}; }
        std::unique_ptr<std::byte[]> data;  // not cleared: threads write it as they decode
        std::uint64_t size;
    };

    explicit DecodedTextures(std::uint64_t most) : most_(most) {}

    // Whether a texture of so many bytes is worth keeping: one of most of the room would drive out
    // all the others.
    [[nodiscard]] bool Keeps(std::uint64_t size) const { return size <= most_ / 2; }
    // The texels kept of a texture, or none; those found are now the last used.
    std::shared_ptr<const Texels> Find(const Key& key) {
        const auto found = by_key_.find(key);
        if (found == by_key_.end()) {
            return nullptr;
        }
        kept_.splice(kept_.begin(), kept_, found->second);
        return found->second->texels;
    }
    // Keeps a texture's texels, all of them decoded.
    void Keep(const Key& key, std::shared_ptr<const Texels> texels) {
        if (!Keeps(texels->size) || by_key_.contains(key)) {
            return;
        }
        bytes_ += texels->size;
        kept_.push_front({.key = key, .texels = std::move(texels)});
        by_key_.emplace(key, kept_.begin());
        while (bytes_ > most_) {
            bytes_ -= kept_.back().texels->size;
            by_key_.erase(kept_.back().key);
            kept_.pop_back();
        }
    }
    void Clear() {
        by_key_.clear();
        kept_.clear();
        bytes_ = 0;
    }
    [[nodiscard]] std::uint64_t bytes() const { return bytes_; }

   private:
    struct Kept {
        Key key;
        std::shared_ptr<const Texels> texels;
    };
    struct Hash {
        std::size_t operator()(const Key& key) const { return static_cast<std::size_t>(key.hash); }
    };
    std::uint64_t most_;
    std::uint64_t bytes_ = 0;
    std::list<Kept> kept_;  // the last used first
    std::unordered_map<Key, std::list<Kept>::iterator, Hash> by_key_;
};

}  // namespace biwa::gpu
