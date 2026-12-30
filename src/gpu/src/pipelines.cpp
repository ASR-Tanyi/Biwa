// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "pipelines.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <format>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "biwa/core/record_file.h"
#include "biwa/core/sha256.h"
#include "vulkan.h"

namespace biwa::gpu {

namespace {

// The record (a RecordFile): each record a kind, 'S' for a shape (its hash, then the shape) or 'P'
// for a pipeline (its shape's hash, then its key).
constexpr std::string_view kMagic = "BIWA pipelines 3; ";
constexpr char kShapeRecord = 'S';
constexpr char kPipelineRecord = 'P';
constexpr std::size_t kHashSize = std::tuple_size_v<Sha256Digest>;

class Writer {
   public:
    void Bytes(std::span<const std::byte> bytes) { out_.insert(out_.end(), bytes.begin(), bytes.end()); }
    template <class T>
    void Put(T value) {
        static_assert(std::endian::native == std::endian::little);
        Bytes(std::as_bytes(std::span(&value, 1)));
    }
    void Count(std::size_t n) { Put(static_cast<std::uint32_t>(n)); }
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
    // A count of things at least `each` bytes long, no more than the bytes left could hold.
    bool Count(std::size_t& n, std::size_t each) {
        std::uint32_t count = 0;
        if (!Get(count) || count > (bytes_.size() - at_) / std::max<std::size_t>(each, 1)) {
            return false;
        }
        n = count;
        return true;
    }
    [[nodiscard]] bool done() const { return at_ == bytes_.size(); }

   private:
    std::span<const std::byte> bytes_;
    std::size_t at_ = 0;
};

template <class E>
bool Within(E value, E last) {
    return static_cast<unsigned>(value) <= static_cast<unsigned>(last);
}

std::uint64_t Since(std::chrono::steady_clock::time_point start) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
}

}  // namespace

std::vector<std::byte> SerializeShape(const Shape& shape) {
    Writer out;
    out.Count(shape.stages.size());
    for (const Shape::Code& stage : shape.stages) {
        out.Put(stage.stage);
        out.Count(stage.spirv.size());
        out.Bytes(std::as_bytes(std::span(stage.spirv)));
    }
    out.Count(shape.bindings.size());
    for (const Shape::Binding& binding : shape.bindings) {
        out.Put(binding.binding);
        out.Put(static_cast<std::uint32_t>(binding.type));
        out.Put(static_cast<std::uint32_t>(binding.stages));
    }
    return out.Take();
}

std::optional<Shape> DeserializeShape(std::span<const std::byte> bytes) {
    Reader in(bytes);
    Shape shape;
    std::size_t n = 0;
    bool ok = in.Count(n, 5);
    for (std::size_t i = 0; ok && i < n; ++i) {
        Shape::Code code;
        std::size_t words = 0;
        ok = in.Get(code.stage) && Within(code.stage, Stage::kCompute) && in.Count(words, 4);
        code.spirv.resize(ok ? words : 0);
        for (std::uint32_t& word : code.spirv) {
            ok = ok && in.Get(word);
        }
        shape.stages.push_back(std::move(code));
    }
    ok = ok && in.Count(n, 12);
    for (std::size_t i = 0; ok && i < n; ++i) {
        Shape::Binding binding;
        std::uint32_t type = 0;
        std::uint32_t stages = 0;
        ok = in.Get(binding.binding) && in.Get(type) && in.Get(stages);
        binding.type = static_cast<VkDescriptorType>(type);
        binding.stages = stages;
        shape.bindings.push_back(binding);
    }
    if (!ok || !in.done()) {
        return std::nullopt;
    }
    return shape;
}

Sha256Digest HashOf(const Shape& shape) {
    Sha256 hash;
    hash.Update(SerializeShape(shape));
    return hash.Finish();
}

std::vector<std::byte> SerializeKey(const PipelineKey& key) {
    Writer out;
    out.Count(key.formats.size());
    for (const VkFormat format : key.formats) {
        out.Put(static_cast<std::uint32_t>(format));
    }
    out.Put(static_cast<std::uint32_t>(key.depth_stencil));
    out.Count(key.vertex.attributes.size());
    for (const VertexAttribute& attribute : key.vertex.attributes) {
        out.Put(attribute.location);
        out.Put(attribute.stream);
        out.Put(attribute.offset);
        out.Put(attribute.format);
    }
    out.Count(key.vertex.streams.size());
    for (const auto& [binding, stream] : key.vertex.streams) {
        out.Put(binding);
        out.Put(stream.stride);
        out.Put(stream.divisor);
    }
    out.Count(key.blends.size());
    for (const std::optional<BlendFunction>& blend : key.blends) {
        out.Put(static_cast<std::uint8_t>(blend ? 1 : 0));
        const BlendFunction function = blend.value_or(BlendFunction{});
        out.Put(function.src_color);
        out.Put(function.dst_color);
        out.Put(function.color);
        out.Put(function.src_alpha);
        out.Put(function.dst_alpha);
        out.Put(function.alpha);
    }
    out.Count(key.masks.size());
    for (const std::uint8_t mask : key.masks) {
        out.Put(mask);
    }
    out.Put(static_cast<std::uint8_t>(key.logic_op ? 1 : 0));
    out.Put(key.logic_op.value_or(LogicOp::kCopy));
    out.Put(key.samples);
    out.Put(key.sample_mask);
    out.Put(static_cast<std::uint8_t>(key.alpha_to_coverage ? 1 : 0));
    out.Put(static_cast<std::uint8_t>(key.depth_clamp ? 1 : 0));
    out.Put(key.primitive);
    return out.Take();
}

std::optional<PipelineKey> DeserializeKey(std::span<const std::byte> bytes) {
    Reader in(bytes);
    PipelineKey key;
    std::size_t n = 0;
    bool ok = in.Count(n, 4);
    for (std::size_t i = 0; ok && i < n; ++i) {
        std::uint32_t format = 0;
        ok = in.Get(format);
        key.formats.push_back(static_cast<VkFormat>(format));
    }
    std::uint32_t depth = 0;
    ok = ok && in.Get(depth) && in.Count(n, 13);
    key.depth_stencil = static_cast<VkFormat>(depth);
    for (std::size_t i = 0; ok && i < n; ++i) {
        VertexAttribute attribute;
        ok = in.Get(attribute.location) && in.Get(attribute.stream) && in.Get(attribute.offset) &&
             in.Get(attribute.format) && Within(attribute.format, VertexFormat::kRgba32Uint);  // the last format
        key.vertex.attributes.push_back(attribute);
    }
    ok = ok && in.Count(n, 12);
    for (std::size_t i = 0; ok && i < n; ++i) {
        std::uint32_t binding = 0;
        VertexStream stream;
        ok = in.Get(binding) && in.Get(stream.stride) && in.Get(stream.divisor);
        key.vertex.streams.emplace_back(binding, stream);
    }
    ok = ok && in.Count(n, 7);
    for (std::size_t i = 0; ok && i < n; ++i) {
        std::uint8_t present = 0;
        BlendFunction function;
        ok = in.Get(present) && present <= 1 && in.Get(function.src_color) && in.Get(function.dst_color) &&
             in.Get(function.color) && in.Get(function.src_alpha) && in.Get(function.dst_alpha) &&
             in.Get(function.alpha) && Within(function.src_color, BlendFactor::kSrcAlphaSaturate) &&
             Within(function.dst_color, BlendFactor::kSrcAlphaSaturate) && Within(function.color, BlendOp::kMax) &&
             Within(function.src_alpha, BlendFactor::kSrcAlphaSaturate) &&
             Within(function.dst_alpha, BlendFactor::kSrcAlphaSaturate) && Within(function.alpha, BlendOp::kMax);
        key.blends.push_back(present == 1 ? std::optional(function) : std::nullopt);
    }
    ok = ok && in.Count(n, 1);
    for (std::size_t i = 0; ok && i < n; ++i) {
        std::uint8_t mask = 0;
        ok = in.Get(mask) && mask <= SetChannelMasks::kAll;
        key.masks.push_back(mask);
    }
    // One of each for every colour target, as the pipeline reads them.
    ok = ok && key.blends.size() == key.formats.size() && key.masks.size() == key.formats.size();
    std::uint8_t has_logic_op = 0;
    LogicOp logic_op = LogicOp::kCopy;
    ok = ok && in.Get(has_logic_op) && has_logic_op <= 1 && in.Get(logic_op) && Within(logic_op, LogicOp::kSet);
    key.logic_op = has_logic_op == 1 ? std::optional(logic_op) : std::nullopt;
    std::uint8_t coverage = 0;
    ok = ok && in.Get(key.samples) && std::has_single_bit(key.samples) && key.samples <= 8 && in.Get(key.sample_mask) &&
         (key.sample_mask >> key.samples) == 0 && in.Get(coverage) && coverage <= 1;
    key.alpha_to_coverage = coverage == 1;
    std::uint8_t clamp = 0;
    ok = ok && in.Get(clamp) && clamp <= 1 && in.Get(key.primitive) && Within(key.primitive, Primitive::kLineStrip);
    key.depth_clamp = clamp == 1;
    if (!ok || !in.done()) {
        return std::nullopt;
    }
    return key;
}

PipelineStore::PipelineStore(Core& core, const std::optional<std::filesystem::path>& dir,
                             std::span<const std::byte> identity, unsigned threads)
    : core_(core), threads_(std::max(threads, 1U)) {
    if (!dir) {
        return;
    }
    std::vector<std::byte> header(std::as_bytes(std::span(kMagic)).begin(), std::as_bytes(std::span(kMagic)).end());
    header.insert(header.end(), identity.begin(), identity.end());
    RecordFile& file = file_.emplace(*dir / "pipelines.bin", header);
    problem_ = file.problem();
    // Each shape made, each pipeline the record names given to the workers, in the record's order
    // (the game's order of first use).
    std::vector<std::vector<std::byte>> kept;
    std::size_t dropped = 0;
    const std::scoped_lock lock(mutex_);
    for (const std::vector<std::byte>& record : file.records()) {
        if (record.size() < 1 + kHashSize) {
            ++dropped;
            continue;
        }
        Sha256Digest hash{};
        std::memcpy(hash.data(), record.data() + 1, kHashSize);
        const std::span<const std::byte> payload = std::span(record).subspan(1 + kHashSize);
        const char kind = static_cast<char>(record.front());
        if (kind == kShapeRecord) {
            const std::optional<Shape> shape = DeserializeShape(payload);
            if (!shape || HashOf(*shape) != hash || shapes_.contains(hash) || !MakeShape(*shape, hash)) {
                ++dropped;
                continue;
            }
            shapes_.at(hash)->recorded = true;
            if (shape->stages.size() == 1 && shape->stages.front().stage == Stage::kCompute) {
                auto promise = std::make_shared<std::promise<Result<VkPipeline>>>();
                shapes_.at(hash)->compute_pipeline = promise->get_future().share();
                jobs_.push_back({.shape = shapes_.at(hash), .key = std::nullopt, .promise = std::move(promise)});
                ++stats_.recorded;
            }
        } else if (kind == kPipelineRecord) {
            const std::optional<PipelineKey> key = DeserializeKey(payload);
            const auto shape = shapes_.find(hash);
            if (!key || shape == shapes_.end() || shape->second->pipelines.contains(*key)) {
                ++dropped;
                continue;
            }
            auto promise = std::make_shared<std::promise<Result<VkPipeline>>>();
            shape->second->pipelines.emplace(*key, promise->get_future().share());
            jobs_.push_back({.shape = shape->second, .key = key, .promise = std::move(promise)});
            ++stats_.recorded;
        } else {
            ++dropped;
            continue;
        }
        kept.push_back(record);
    }
    if (dropped != 0) {
        file.Rewrite(kept);
        problem_ = std::format("{} records of pipelines.bin could not be used: dropped", dropped);
    }
    StartWorkers();
}

void PipelineStore::StartWorkers() {
    for (unsigned i = 0; i < threads_; ++i) {
        workers_.emplace_back([this] { Work(); });
    }
}

PipelineStore::~PipelineStore() {
    try {
        Shutdown();
    } catch (const std::exception& e) {  // out of memory: what is left goes with the device
        std::fputs(e.what(), stderr);
    }
}

void PipelineStore::Shutdown() {
    {
        const std::scoped_lock lock(mutex_);
        stopping_ = true;
    }
    work_.notify_all();
    for (std::thread& worker : workers_) {
        worker.join();
    }
    for (std::deque<Job>* const jobs : {&wanted_, &jobs_}) {
        for (Job& job : *jobs) {  // not begun: no draw waits for them now
            job.promise->set_value(Fail(Errc::kInternal, "the device ended before the pipeline was made"));
        }
    }
    for (StageJob& job : stage_jobs_) {
        job.promise->set_value(Fail(Errc::kInternal, "the device ended before the stage was made"));
    }
    const VolkDeviceTable& vk = core_.vk;
    const auto destroy = [&](const std::shared_future<Result<VkPipeline>>& future) {
        if (future.valid() && future.wait_for(std::chrono::seconds(0)) == std::future_status::ready && future.get()) {
            vk.vkDestroyPipeline(core_.device, *future.get(), nullptr);
        }
    };
    for (const auto& [hash, shape] : shapes_) {
        for (const auto& [key, pipeline] : shape->pipelines) {
            destroy(pipeline);
        }
        if (shape->compute_pipeline) {
            destroy(*shape->compute_pipeline);
        }
        for (const std::optional<Future>& library : shape->libraries) {
            if (library) {
                destroy(*library);
            }
        }
        vk.vkDestroyPipelineLayout(core_.device, shape->layout, nullptr);
        vk.vkDestroyDescriptorSetLayout(core_.device, shape->set_layout, nullptr);
        vk.vkDestroyShaderModule(core_.device, shape->compute, nullptr);
        vk.vkDestroyShaderModule(core_.device, shape->fragment, nullptr);
        vk.vkDestroyShaderModule(core_.device, shape->vertex, nullptr);
    }
    for (const auto& [key, library] : interfaces_) {
        vk.vkDestroyPipeline(core_.device, library, nullptr);
    }
}

Result<std::shared_ptr<ShapeBacking>> PipelineStore::MakeShape(const Shape& shape, const Sha256Digest& hash) {
    auto backing = std::make_shared<ShapeBacking>();
    backing->hash = hash;
    const VolkDeviceTable& vk = core_.vk;
    // Destroys what was made so far, when a step fails.
    struct Undo {
        Undo(const Core& of, ShapeBacking* made) : core(of), backing(made) {}
        const Core& core;
        ShapeBacking* backing;
        Undo(const Undo&) = delete;
        Undo& operator=(const Undo&) = delete;
        Undo(Undo&&) = delete;
        Undo& operator=(Undo&&) = delete;
        ~Undo() {
            if (backing != nullptr) {
                core.vk.vkDestroyPipelineLayout(core.device, backing->layout, nullptr);
                core.vk.vkDestroyDescriptorSetLayout(core.device, backing->set_layout, nullptr);
                core.vk.vkDestroyShaderModule(core.device, backing->compute, nullptr);
                core.vk.vkDestroyShaderModule(core.device, backing->fragment, nullptr);
                core.vk.vkDestroyShaderModule(core.device, backing->vertex, nullptr);
            }
        }
    } undo(core_, backing.get());
    for (const Shape::Code& code : shape.stages) {
        const VkShaderModuleCreateInfo info{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                            .codeSize = code.spirv.size() * sizeof(std::uint32_t),
                                            .pCode = code.spirv.data()};
        VkShaderModule& module = code.stage == Stage::kVertex     ? backing->vertex
                                 : code.stage == Stage::kFragment ? backing->fragment
                                                                  : backing->compute;
        if (module != VK_NULL_HANDLE) {
            return Fail(Errc::kInvalidArgument, "a program with two shaders of one stage");
        }
        if (const VkResult result = vk.vkCreateShaderModule(core_.device, &info, nullptr, &module);
            result != VK_SUCCESS) {
            return std::unexpected(VulkanError("vkCreateShaderModule", result));
        }
    }
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    bindings.reserve(shape.bindings.size());
    for (const Shape::Binding& binding : shape.bindings) {
        bindings.push_back({.binding = binding.binding,
                            .descriptorType = binding.type,
                            .descriptorCount = 1,
                            .stageFlags = binding.stages});
    }
    const VkDescriptorSetLayoutCreateInfo set_info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                                   .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                                   .bindingCount = static_cast<std::uint32_t>(bindings.size()),
                                                   .pBindings = bindings.data()};
    if (const VkResult result = vk.vkCreateDescriptorSetLayout(core_.device, &set_info, nullptr, &backing->set_layout);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreateDescriptorSetLayout", result));
    }
    const VkPipelineLayoutCreateInfo layout_info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                 .setLayoutCount = 1,
                                                 .pSetLayouts = &backing->set_layout};
    if (const VkResult result = vk.vkCreatePipelineLayout(core_.device, &layout_info, nullptr, &backing->layout);
        result != VK_SUCCESS) {
        return std::unexpected(VulkanError("vkCreatePipelineLayout", result));
    }
    undo.backing = nullptr;
    shapes_.emplace(hash, backing);
    return backing;
}

void PipelineStore::Record(char kind, std::span<const std::byte> payload) {
    if (!file_) {
        return;
    }
    std::vector<std::byte> record;
    record.reserve(1 + payload.size());
    record.push_back(static_cast<std::byte>(kind));
    record.insert(record.end(), payload.begin(), payload.end());
    file_->Append(record);
    if (!file_->writable()) {
        problem_ = file_->problem();
    }
}

Result<std::shared_ptr<ShapeBacking>> PipelineStore::ShapeFor(const Shape& shape) {
    const Sha256Digest hash = HashOf(shape);
    const std::scoped_lock lock(mutex_);
    const auto found = shapes_.find(hash);
    Result<std::shared_ptr<ShapeBacking>> made = found != shapes_.end() ? found->second : MakeShape(shape, hash);
    if (made && !(*made)->recorded) {
        (*made)->recorded = true;
        Writer payload;
        payload.Bytes(std::as_bytes(std::span(hash)));
        payload.Bytes(SerializeShape(shape));
        Record(kShapeRecord, payload.Take());
    }
    return made;
}

void PipelineStore::MakeAhead(Shape shape) {
    const bool compute = shape.stages.size() == 1;
    if (!compute && !core_.pipeline_libraries) {
        return;
    }
    const std::scoped_lock lock(mutex_);
    if (workers_.empty()) {
        StartWorkers();
    }
    shapes_ahead_.push_back(std::move(shape));
    work_.notify_one();
}

void PipelineStore::BeginStages(const Shape& shape, std::unique_lock<std::mutex>& lock) {
    ++busy_;
    lock.unlock();
    const Sha256Digest hash = HashOf(shape);
    lock.lock();
    --busy_;
    const auto found = shapes_.find(hash);
    const Result<std::shared_ptr<ShapeBacking>> made = found != shapes_.end() ? found->second : MakeShape(shape, hash);
    if (!made || !(*made)->pipelines.empty() || (*made)->compute_pipeline ||
        std::ranges::any_of((*made)->libraries, [](const auto& library) { return library.has_value(); })) {
        return;
    }
    const auto begin = [&](std::optional<StageLibrary> library) {
        auto promise = std::make_shared<std::promise<Result<VkPipeline>>>();
        (library ? (*made)->libraries.at(static_cast<std::size_t>(*library)) : (*made)->compute_pipeline) =
            promise->get_future().share();
        stage_jobs_.push_back({.shape = *made, .library = library, .promise = std::move(promise)});
        work_.notify_one();
    };
    if ((*made)->compute != VK_NULL_HANDLE) {
        begin(std::nullopt);
    } else {
        begin(StageLibrary::kVertex);
        begin(StageLibrary::kFragment);
    }
}

void PipelineStore::MakeStage(StageJob job, std::unique_lock<std::mutex>& lock) {
    ++busy_;
    lock.unlock();
    const auto start = std::chrono::steady_clock::now();
    Result<VkPipeline> made =
        !job.library ? MakeComputePipeline(core_, *job.shape)
        : *job.library == StageLibrary::kFragment
            ? MakeGraphicsPipeline(core_, job.shape.get(), {}, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)
            : MakeGraphicsPipeline(core_, job.shape.get(),
                                   {.depth_clamp = *job.library == StageLibrary::kClampedVertex},
                                   VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT);
    const std::uint64_t took = Since(start);
    lock.lock();
    --busy_;
    ++stats_.stages;
    stats_.stages_ns += took;
    job.promise->set_value(std::move(made));
    TellIfIdle();
}

std::optional<PipelineStore::StageJob> PipelineStore::TakeStage(const ShapeBacking& shape,
                                                                std::optional<StageLibrary> library) {
    const auto found = std::ranges::find_if(
        stage_jobs_, [&](const StageJob& each) { return each.shape.get() == &shape && each.library == library; });
    if (found == stage_jobs_.end()) {
        return std::nullopt;
    }
    StageJob job = std::move(*found);
    stage_jobs_.erase(found);
    return job;
}

Result<VkPipeline> PipelineStore::LibraryOf(const std::shared_ptr<ShapeBacking>& shape, StageLibrary library) {
    std::unique_lock lock(mutex_);
    std::optional<Future>& begun = shape->libraries.at(static_cast<std::size_t>(library));
    std::optional<StageJob> job = TakeStage(*shape, library);
    if (!begun) {
        job = {.shape = shape, .library = library, .promise = std::make_shared<std::promise<Result<VkPipeline>>>()};
        begun = job->promise->get_future().share();
    }
    const Future made = *begun;
    if (job) {
        MakeStage(*std::move(job), lock);
    }
    lock.unlock();
    return made.get();
}

Result<VkPipeline> PipelineStore::InterfaceFor(const PipelineKey& key, VkGraphicsPipelineLibraryFlagsEXT part) {
    PipelineKey taken;
    if (part == VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT) {
        taken.vertex = key.vertex;
        taken.primitive = key.primitive;
    } else {
        taken = key;
        taken.vertex = {};
        taken.primitive = {};
        taken.depth_clamp = false;
    }
    const std::scoped_lock lock(mutex_);  // it compiles nothing, so it is quick
    if (const auto found = interfaces_.find({part, taken}); found != interfaces_.end()) {
        return found->second;
    }
    Result<VkPipeline> made = MakeGraphicsPipeline(core_, nullptr, taken, part);
    if (made) {
        interfaces_.emplace(std::pair{part, std::move(taken)}, *made);
    }
    return made;
}

std::optional<VkPipeline> PipelineStore::Link(const std::shared_ptr<ShapeBacking>& shape, const PipelineKey& key) {
    {
        const std::scoped_lock lock(mutex_);
        if (!shape->libraries.at(static_cast<std::size_t>(StageLibrary::kFragment))) {
            return std::nullopt;
        }
    }
    const std::array<Result<VkPipeline>, 4> parts = {
        InterfaceFor(key, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT),
        LibraryOf(shape, key.depth_clamp ? StageLibrary::kClampedVertex : StageLibrary::kVertex),
        LibraryOf(shape, StageLibrary::kFragment),
        InterfaceFor(key, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)};
    std::array<VkPipeline, 4> libraries{};
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (!parts.at(i)) {
            return std::nullopt;
        }
        libraries.at(i) = *parts.at(i);
    }
    const Result<VkPipeline> linked = LinkGraphicsPipeline(core_, *shape, libraries);
    return linked ? std::optional(*linked) : std::nullopt;
}

Result<VkPipeline> PipelineStore::Pipeline(const std::shared_ptr<ShapeBacking>& shape, const PipelineKey& key) {
    const Future pipeline = Begin(shape, key);
    Await(std::span(&pipeline, 1));
    return pipeline.get();
}

PipelineStore::Future PipelineStore::Begin(const std::shared_ptr<ShapeBacking>& shape, const PipelineKey& key) {
    const std::unique_lock lock(mutex_);
    if (const auto found = shape->pipelines.find(key); found != shape->pipelines.end()) {
        // One of the record's that no worker has begun is made before the others.
        if (found->second.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            const auto job =
                std::ranges::find_if(jobs_, [&](const Job& each) { return each.shape == shape && each.key == key; });
            if (job != jobs_.end()) {
                wanted_.push_back(std::move(*job));
                jobs_.erase(job);
            }
        }
        return found->second;
    }
    Job job{
        .shape = shape, .key = key, .promise = std::make_shared<std::promise<Result<VkPipeline>>>(), .recorded = false};
    Future pipeline = job.promise->get_future().share();
    shape->pipelines.emplace(key, pipeline);
    wanted_.push_back(std::move(job));
    work_.notify_one();
    return pipeline;
}

void PipelineStore::Await(std::span<const Future> pipelines) {
    const auto ready = [](const Future& each) {
        return each.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    };
    if (std::ranges::all_of(pipelines, ready)) {
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    std::unique_lock lock(mutex_);
    while (!wanted_.empty()) {
        Job job = std::move(wanted_.front());
        wanted_.pop_front();
        Make(std::move(job), lock);
    }
    lock.unlock();
    for (const Future& each : pipelines) {
        each.wait();
    }
    lock.lock();
    stats_.wait_ns += Since(start);
}

Result<VkPipeline> PipelineStore::ComputePipeline(const std::shared_ptr<ShapeBacking>& shape) {
    std::shared_future<Result<VkPipeline>> future;
    std::promise<Result<VkPipeline>> mine;
    {
        const std::scoped_lock lock(mutex_);
        if (std::optional<StageJob> job = TakeStage(*shape, std::nullopt); job) {
            mine = std::move(*job->promise);
        } else if (shape->compute_pipeline) {
            future = *shape->compute_pipeline;
        } else {
            shape->compute_pipeline = mine.get_future().share();
        }
    }
    if (future.valid()) {
        if (future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            const auto start = std::chrono::steady_clock::now();
            future.wait();
            const std::scoped_lock lock(mutex_);
            stats_.wait_ns += Since(start);
        }
        return future.get();
    }
    const auto start = std::chrono::steady_clock::now();
    Result<VkPipeline> made = MakeComputePipeline(core_, *shape);
    mine.set_value(made);
    const std::scoped_lock lock(mutex_);
    ++stats_.at_draws;
    stats_.compile_ns += Since(start);
    TellIfIdle();
    return made;  // the shape's record names it: a compute shape has one
}

void PipelineStore::Make(Job job, std::unique_lock<std::mutex>& lock) {
    ++busy_;
    lock.unlock();
    const auto start = std::chrono::steady_clock::now();
    // For a draw linked if it can be; ahead of the draws whole, as the driver makes the best of it then.
    const std::optional<VkPipeline> linked =
        job.key && !job.recorded ? Link(job.shape, *job.key) : std::optional<VkPipeline>();
    Result<VkPipeline> made = linked    ? Result<VkPipeline>(*linked)
                              : job.key ? MakeGraphicsPipeline(core_, job.shape.get(), *job.key)
                                        : MakeComputePipeline(core_, *job.shape);
    const std::uint64_t took = Since(start);
    const bool ok = made.has_value();
    lock.lock();
    --busy_;
    if (job.recorded) {
        ++(ok ? stats_.ahead : stats_.ahead_failed);
    } else {
        ++stats_.at_draws;
        stats_.linked += linked ? 1 : 0;
        stats_.compile_ns += took;
        if (ok && job.key) {
            Writer payload;
            payload.Bytes(std::as_bytes(std::span(job.shape->hash)));
            payload.Bytes(SerializeKey(*job.key));
            Record(kPipelineRecord, payload.Take());
        }
    }
    job.promise->set_value(std::move(made));
    TellIfIdle();
}

void PipelineStore::TellIfIdle() {
    if (Idle()) {
        idle_.notify_all();
    }
}

bool PipelineStore::Idle() const {
    return jobs_.empty() && wanted_.empty() && shapes_ahead_.empty() && stage_jobs_.empty() && busy_ == 0;
}

void PipelineStore::Work() {
    const auto take = [](auto& from) {
        auto job = std::move(from.front());
        from.pop_front();
        return job;
    };
    std::unique_lock lock(mutex_);
    while (true) {
        const auto makes_stages = [this] {
            return !stage_jobs_.empty() && making_stages_ < std::max(threads_ / 2, 1U);
        };
        work_.wait(lock, [&] {
            return stopping_ || !jobs_.empty() || !wanted_.empty() || !shapes_ahead_.empty() || makes_stages();
        });
        if (stopping_) {
            return;
        }
        if (!wanted_.empty()) {
            Make(take(wanted_), lock);
        } else if (!jobs_.empty()) {
            Make(take(jobs_), lock);
        } else if (!shapes_ahead_.empty()) {
            BeginStages(take(shapes_ahead_), lock);
            TellIfIdle();
        } else {
            // The last first: a scene being loaded draws sooner than programs set before it.
            StageJob job = std::move(stage_jobs_.back());
            stage_jobs_.pop_back();
            ++making_stages_;
            MakeStage(std::move(job), lock);
            --making_stages_;
        }
    }
}

void PipelineStore::WaitAhead() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [this] { return Idle() || stopping_; });
}

PipelineStore::Stats PipelineStore::stats() const {
    const std::scoped_lock lock(mutex_);
    Stats stats = stats_;
    stats.stages_left = stage_jobs_.size();
    return stats;
}

std::string PipelineStore::problem() const {
    const std::scoped_lock lock(mutex_);
    return problem_;
}

}  // namespace biwa::gpu
