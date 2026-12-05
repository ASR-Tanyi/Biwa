// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <variant>
#include <vector>

// What the GPU runs (docs/design/06-gpu-nvn-vulkan.md, "Commands"): objects, and lists of commands
// that name them. The runtime records a list when NVN records commands, resolving what the game
// names (an NVNtexture, a GPU address) to these objects at record time; a list holds its objects by
// reference count, so a texture or pool the game finalises after recording lives on until the last
// list that names it is gone. Lists themselves are immutable once recorded.

namespace biwa::gpu {

// What a device keeps for an object (its image or buffer), made the first time the object is used
// and freed with it.
class Backing {
   public:
    Backing() = default;
    virtual ~Backing() = default;
    Backing(const Backing&) = delete;
    Backing& operator=(const Backing&) = delete;
    Backing(Backing&&) = delete;
    Backing& operator=(Backing&&) = delete;
};

enum class Format : std::uint8_t {
    kRgba8Unorm,
};

struct TextureDesc {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    Format format = Format::kRgba8Unorm;
};

// A texture: a render target, and later a texture shaders sample. Its contents live on the GPU.
class Texture {
   public:
    explicit Texture(TextureDesc desc) : desc_(desc) {}
    [[nodiscard]] const TextureDesc& desc() const { return desc_; }

    std::unique_ptr<Backing> backing;  // the device's; only the device touches it

   private:
    TextureDesc desc_;
};

// A memory pool: the game's memory, which the GPU reads and writes through a buffer of its own.
// GPU addresses inside it resolve to (pool, offset).
class Pool {
   public:
    explicit Pool(std::span<std::byte> storage) : storage_(storage) {}
    [[nodiscard]] std::span<std::byte> storage() const { return storage_; }

    std::unique_ptr<Backing> backing;  // the device's; only the device touches it

   private:
    std::span<std::byte> storage_;
};

struct CommandList;

// The colour targets later commands render to.
struct SetRenderTargets {
    std::vector<std::shared_ptr<Texture>> colors{};
};
// Clears colour target `index` (`mask`: the channels, red in bit 0).
struct ClearColor {
    std::uint32_t index = 0;
    std::array<float, 4> color{};
    std::uint32_t mask = 0;
};
// Writes `data` (copied at record time) into a pool, in the GPU's order.
struct UpdateBuffer {
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
    std::vector<std::byte> data{};
};
// Copies a rectangle of a texture into a pool, rows packed one after another (4 bytes a texel for
// RGBA8); the GPU's bytes reach the game's memory once the submission is done.
struct CopyTextureToBuffer {
    std::shared_ptr<Texture> texture{};
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::shared_ptr<Pool> pool{};
    std::uint64_t offset = 0;
};
// Orders everything before it before everything after it.
struct Barrier {};
// Runs another list here.
struct Call {
    std::shared_ptr<const CommandList> list{};
};

using Command = std::variant<SetRenderTargets, ClearColor, UpdateBuffer, CopyTextureToBuffer, Barrier, Call>;

struct CommandList {
    std::vector<Command> commands{};
};

}  // namespace biwa::gpu
