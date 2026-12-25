// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <volk.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/core/record_file.h"
#include "biwa/core/sha256.h"
#include "vulkan.h"

// The device's pipelines, kept by what they are made from rather than by program, so that every
// program with the same shaders and descriptors shares them, and recorded in the cache folder, so
// that the next run makes them on worker threads before its draws need them
// (docs/design/07-shaders.md, "Caches").

namespace biwa::gpu {

// What a program's pipelines are made from: each stage's SPIR-V, and its descriptors (set 0, one
// of each binding, pushed).
struct Shape {
    struct Code {
        Stage stage = Stage::kVertex;
        std::vector<std::uint32_t> spirv;
    };
    std::vector<Code> stages;  // a vertex and a fragment stage, or a compute stage
    struct Binding {
        std::uint32_t binding = 0;
        VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        VkShaderStageFlags stages = 0;
    };
    std::vector<Binding> bindings;
};
Sha256Digest HashOf(const Shape& shape);
std::vector<std::byte> SerializeShape(const Shape& shape);
std::optional<Shape> DeserializeShape(std::span<const std::byte> bytes);
std::vector<std::byte> SerializeKey(const PipelineKey& key);
std::optional<PipelineKey> DeserializeKey(std::span<const std::byte> bytes);

// A shape on the device: its modules and layouts, and its pipelines, each made as a draw needs it
// or ahead of it (a future that a draw waits on while a worker makes it).
struct ShapeBacking {
    Sha256Digest hash{};
    VkShaderModule vertex = VK_NULL_HANDLE;
    VkShaderModule fragment = VK_NULL_HANDLE;
    VkShaderModule compute = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    // Under the store's lock.
    std::map<PipelineKey, std::shared_future<Result<VkPipeline>>> pipelines;
    std::optional<std::shared_future<Result<VkPipeline>>> compute_pipeline;
};

// The pipelines a shape makes: a graphics one for `key`, or its compute one.
Result<VkPipeline> MakeGraphicsPipeline(const Core& core, const ShapeBacking& shape, const PipelineKey& key);
Result<VkPipeline> MakeComputePipeline(const Core& core, const ShapeBacking& shape);

class PipelineStore {
   public:
    // With a cache folder: reads its record of shapes and pipelines (pipelines.bin, kept only for
    // the same Biwa, device and driver: `identity`), makes the shapes, and starts `threads` workers
    // making the pipelines. Without one, nothing is recorded.
    PipelineStore(Core& core, const std::optional<std::filesystem::path>& dir, std::span<const std::byte> identity,
                  unsigned threads);
    // Stops the workers (what they had not begun is not made) and destroys everything it made.
    ~PipelineStore();
    PipelineStore(const PipelineStore&) = delete;
    PipelineStore& operator=(const PipelineStore&) = delete;
    PipelineStore(PipelineStore&&) = delete;
    PipelineStore& operator=(PipelineStore&&) = delete;

    // The shape's backing: one already made, or made now (and recorded).
    Result<std::shared_ptr<ShapeBacking>> ShapeFor(const Shape& shape);
    // Its pipeline for `key`: made already, waited for while a worker makes it, or made now (and
    // recorded).
    Result<VkPipeline> Pipeline(const std::shared_ptr<ShapeBacking>& shape, const PipelineKey& key);
    // The same without waiting: made already, or to be, by the workers before any of the record's
    // (Await waits for it, and does its share).
    using Future = std::shared_future<Result<VkPipeline>>;
    Future Begin(const std::shared_ptr<ShapeBacking>& shape, const PipelineKey& key);
    void Await(std::span<const Future> pipelines);
    Result<VkPipeline> ComputePipeline(const std::shared_ptr<ShapeBacking>& shape);

    struct Stats {
        std::uint64_t recorded = 0;      // pipelines the record named when it was read
        std::uint64_t ahead = 0;         // made by the workers
        std::uint64_t ahead_failed = 0;  // that the workers could not make
        std::uint64_t at_draws = 0;      // made when a draw needed them
        std::uint64_t compile_ns = 0;    // the time those took, each on its thread
        std::uint64_t wait_ns = 0;       // the time draws waited for pipelines, whoever made them
    };
    [[nodiscard]] Stats stats() const;
    [[nodiscard]] std::string problem() const;
    // Waits until the workers have nothing left to make.
    void WaitAhead();

   private:
    struct Job {
        std::shared_ptr<ShapeBacking> shape;
        std::optional<PipelineKey> key;  // none: its compute pipeline
        std::shared_ptr<std::promise<Result<VkPipeline>>> promise;
        bool recorded = true;  // in the record: made ahead, not for a draw
    };
    void Make(Job job, std::unique_lock<std::mutex>& lock);  // under mutex_, let go meanwhile
    Result<std::shared_ptr<ShapeBacking>> MakeShape(const Shape& shape, const Sha256Digest& hash);  // under mutex_
    void Work();
    void Shutdown();
    void Record(char kind, std::span<const std::byte> payload);  // under mutex_

    Core& core_;
    mutable std::mutex mutex_;
    std::condition_variable work_;
    std::condition_variable idle_;
    std::deque<Job> jobs_;    // the record's
    std::deque<Job> wanted_;  // those draws wait for
    unsigned busy_ = 0;
    bool stopping_ = false;
    std::map<Sha256Digest, std::shared_ptr<ShapeBacking>> shapes_;
    std::optional<RecordFile> file_;
    Stats stats_;
    std::string problem_;
    std::vector<std::thread> workers_;
};

}  // namespace biwa::gpu
