// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <cstdint>
#include <future>

#include "vulkan.h"

namespace biwa::gpu {

// The compute pipeline that decodes ASTC blocks to RGBA8 texels on the device, from one buffer into
// another (yuzu's shader, third_party/yuzu/UPSTREAM.md; the texels are the CPU decoder's, bit for
// bit). Made on a thread of its own from the start, as a driver may take seconds the first time:
// until it is there, textures are decoded by the workers.
class AstcDecoder {
   public:
    explicit AstcDecoder(const Core& core);
    ~AstcDecoder();
    AstcDecoder(const AstcDecoder&) = delete;
    AstcDecoder& operator=(const AstcDecoder&) = delete;
    AstcDecoder(AstcDecoder&&) = delete;
    AstcDecoder& operator=(AstcDecoder&&) = delete;

    // Whether there is a pipeline now: never, if the device could not make it.
    [[nodiscard]] bool Ready() const;
    // Waits until it is made, or is known not to be.
    void Wait() const { pipeline_.wait(); }

    // Rows of blocks to decode, and where to: the shader's push constants.
    struct Rows {
        std::array<std::uint32_t, 2> block = {};   // a block's texels, across and down
        std::array<std::uint32_t, 2> blocks = {};  // in a row, and rows
        std::array<std::uint32_t, 2> size = {};    // the texels they hold: the last blocks may be cut short
        std::uint32_t first_block = 0;             // in the blocks bound
        std::uint32_t first_texel = 0;             // in the texels bound
    };
    // Binds the pipeline (Ready) and its buffers, for Decode.
    void Bind(VkCommandBuffer commands, const VkDescriptorBufferInfo& blocks,
              const VkDescriptorBufferInfo& texels) const;
    void Decode(VkCommandBuffer commands, const Rows& rows) const;

   private:
    [[nodiscard]] VkPipeline Make();

    const Core& core_;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    std::shared_future<VkPipeline> pipeline_;
};

}  // namespace biwa::gpu
