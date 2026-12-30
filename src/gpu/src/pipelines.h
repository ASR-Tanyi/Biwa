// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <volk.h>

#include <array>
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
#include <utility>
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

// The parts of a shape's graphics pipelines that hold its compiled shaders, as libraries
// (VK_EXT_graphics_pipeline_library): all but which is compiled is quick, so a pipeline is linked
// from them in the time of a draw or so. The vertex stage's differs where depth is clamped.
enum class StageLibrary : std::uint8_t { kVertex, kClampedVertex, kFragment };
inline constexpr std::size_t kStageLibraries = 3;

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
    // Those begun, for a program that the game has set the shaders of and not drawn with (MakeAhead).
    std::array<std::optional<std::shared_future<Result<VkPipeline>>>, kStageLibraries> libraries;
    bool recorded = false;
};

// The pipelines a shape makes: a graphics one for `key`, or its compute one. With `parts`, a library
// of those parts of a graphics pipeline, for which only what they take of the key and the shape (none
// for the vertex input and the targets) is read; four that make up all of them are linked into one.
Result<VkPipeline> MakeGraphicsPipeline(const Core& core, const ShapeBacking* shape, const PipelineKey& key,
                                        VkGraphicsPipelineLibraryFlagsEXT parts = 0);
Result<VkPipeline> LinkGraphicsPipeline(const Core& core, const ShapeBacking& shape,
                                        std::span<const VkPipeline> libraries);
Result<VkPipeline> MakeComputePipeline(const Core& core, const ShapeBacking& shape);

class PipelineStore {
   public:
    // With a cache folder: reads its record of shapes and pipelines (pipelines.bin, kept only for
    // the same Biwa, GPU and features: `identity`), makes the shapes, and starts `threads` workers
    // making the pipelines. Without one, nothing is recorded, and the workers start with MakeAhead.
    PipelineStore(Core& core, const std::optional<std::filesystem::path>& dir, std::span<const std::byte> identity,
                  unsigned threads);
    // Stops the workers (what they had not begun is not made) and destroys everything it made.
    ~PipelineStore();
    PipelineStore(const PipelineStore&) = delete;
    PipelineStore& operator=(const PipelineStore&) = delete;
    PipelineStore(PipelineStore&&) = delete;
    PipelineStore& operator=(PipelineStore&&) = delete;

    // Has the workers compile a shape's shaders after all that the record names: a graphics shape's
    // stage libraries, where the device links them, from which the pipelines its draws need are
    // linked then, whatever their keys; or its compute pipeline. Not those of a shape that has
    // pipelines: the record had them made whole, and a driver has its shaders compiled. Returns at
    // once. Nothing is recorded before a draw needs it.
    void MakeAhead(Shape shape);
    // The shape's backing: one already made, or made now (and recorded).
    Result<std::shared_ptr<ShapeBacking>> ShapeFor(const Shape& shape);
    // Its pipeline for `key`: made already, waited for while a worker makes it, or made now (and
    // recorded): linked if its stage libraries are made or to be, else whole.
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
        std::uint64_t linked = 0;        // those of them linked from stage libraries
        std::uint64_t compile_ns = 0;    // the time those took, each on its thread
        std::uint64_t wait_ns = 0;       // the time draws waited for pipelines, whoever made them
        // MakeAhead's: the stage libraries and compute pipelines made and the time that took the
        // threads, and those to be made.
        std::uint64_t stages = 0;
        std::uint64_t stages_ns = 0;
        std::uint64_t stages_left = 0;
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
    // One of a shape's stage libraries to make ahead, or its compute pipeline (none).
    struct StageJob {
        std::shared_ptr<ShapeBacking> shape;
        std::optional<StageLibrary> library;
        std::shared_ptr<std::promise<Result<VkPipeline>>> promise;
    };
    // These under mutex_, let go meanwhile.
    void Make(Job job, std::unique_lock<std::mutex>& lock);
    void MakeStage(StageJob job, std::unique_lock<std::mutex>& lock);
    void BeginStages(const Shape& shape, std::unique_lock<std::mutex>& lock);
    // The pipeline linked from the shape's libraries: none if it has none, or if a part fails.
    std::optional<VkPipeline> Link(const std::shared_ptr<ShapeBacking>& shape, const PipelineKey& key);
    // One of them, made now if no worker has begun it.
    Result<VkPipeline> LibraryOf(const std::shared_ptr<ShapeBacking>& shape, StageLibrary library);
    // A job for that stage no worker has begun, taken from the workers.
    std::optional<StageJob> TakeStage(const ShapeBacking& shape, std::optional<StageLibrary> library);  // under mutex_
    // A library of the parts that read the vertices or write the targets, which any shape's take: for
    // what those take of `key` alone.
    Result<VkPipeline> InterfaceFor(const PipelineKey& key, VkGraphicsPipelineLibraryFlagsEXT part);
    void StartWorkers();                                                                            // under mutex_
    void TellIfIdle();                                                                              // under mutex_
    [[nodiscard]] bool Idle() const;                                                                // under mutex_
    Result<std::shared_ptr<ShapeBacking>> MakeShape(const Shape& shape, const Sha256Digest& hash);  // under mutex_
    void Work();
    void Shutdown();
    void Record(char kind, std::span<const std::byte> payload);  // under mutex_

    Core& core_;
    mutable std::mutex mutex_;
    std::condition_variable work_;
    std::condition_variable idle_;
    std::deque<Job> jobs_;             // the record's
    std::deque<Job> wanted_;           // those draws wait for
    std::deque<Shape> shapes_ahead_;   // MakeAhead's, not looked at yet
    std::deque<StageJob> stage_jobs_;  // and what is to be made of them
    unsigned busy_ = 0;
    // MakeAhead's jobs take no more than half the workers, so that some are there for a draw's.
    unsigned threads_;
    unsigned making_stages_ = 0;
    std::map<std::pair<VkGraphicsPipelineLibraryFlagsEXT, PipelineKey>, VkPipeline> interfaces_;  // InterfaceFor's
    bool stopping_ = false;
    std::map<Sha256Digest, std::shared_ptr<ShapeBacking>> shapes_;
    std::optional<RecordFile> file_;
    Stats stats_;
    std::string problem_;
    std::vector<std::thread> workers_;
};

}  // namespace biwa::gpu
