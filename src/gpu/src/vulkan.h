// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <volk.h>
// After volk's Vulkan.
#include <vk_mem_alloc.h>

#include <array>
#include <atomic>
#include <compare>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"
#include "decoded.h"
#include "workers.h"

// Vulkan inside the gpu module: volk's loader, a device's own table of device functions (so that
// two devices never share one), what a device keeps for textures and pools, and its submissions.

namespace biwa::gpu {

// "VK_ERROR_DEVICE_LOST"
std::string_view ResultName(VkResult result);

// An Errc::kIo error for a failed Vulkan call: "<what>: VK_ERROR_... (<n>)".
Error VulkanError(std::string_view what, VkResult result);

class AstcDecoder;
class PipelineStore;
struct ShapeBacking;

// The Vulkan device itself, shared by the device and by every image and buffer made on it, so that
// it outlives them all.
struct Core {
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;  // the window's, presented to (VK_NULL_HANDLE: headless)
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VolkDeviceTable vk{};  // the device's functions
    std::uint32_t queue_family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memory{};
    VmaAllocator allocator = VK_NULL_HANDLE;
    VkDeviceSize uniform_alignment = 256;  // minUniformBufferOffsetAlignment
    VkDeviceSize storage_alignment = 256;  // minStorageBufferOffsetAlignment
    VkDeviceSize storage_range = 0;        // maxStorageBufferRange: 128 MiB or more
    // Depth-stencil textures' format: D24S8 where the device renders to it, else D32FS8 (every
    // device renders to one of the two).
    VkFormat depth_stencil_format = VK_FORMAT_D24_UNORM_S8_UINT;
    bool bc = false;                 // samples BC-compressed textures (textureCompressionBC)
    float max_anisotropy = 1.0F;     // samplerAnisotropy's limit, or 1 without it
    bool storage_images = false;     // stores to images without a format (shaderStorageImageWriteWithoutFormat)
    bool mirror_clamp = false;       // samples with mirror-clamp-to-edge wrap (samplerMirrorClampToEdge)
    bool depth_bias_clamp = false;   // clamps polygon offsets (depthBiasClamp)
    bool depth_clamp = false;        // clamps depths instead of clipping (depthClamp)
    bool logic_ops = false;          // colour targets' bitwise operations (logicOp)
    bool independent_blend = false;  // blending and channel masks of each target's own (independentBlend)
    bool indirect_instance = false;  // indirect draws start at any instance (drawIndirectFirstInstance)
    FloatControls float_controls;
    // Pools whose memory is page-aligned are imported as the device's memory, with no copies,
    // where the device can (VK_EXT_external_memory_host): the alignment it needs, or 0.
    VkDeviceSize host_import_alignment = 0;
    std::map<SamplerDesc, VkSampler> samplers;  // made as draws need them, under the device's lock
    // Vulkan's pipeline cache, which every pipeline is made through (internally synchronized).
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    // Programs' modules, layouts and pipelines, by what they are made from (pipelines.h).
    std::unique_ptr<PipelineStore> pipelines;
    bool memory_budget = false;  // tells the memory the process uses and may use (VK_EXT_memory_budget)
    // What there is now, counted as it is made and destroyed (on any thread), for Device::Stats.
    struct Live {
        std::atomic<std::uint64_t> textures = 0;
        std::atomic<std::uint64_t> texture_bytes = 0;
        std::atomic<std::uint64_t> views = 0;
        std::atomic<std::uint64_t> buffers = 0;
        std::atomic<std::uint64_t> buffer_bytes = 0;
        std::atomic<std::uint64_t> imported_bytes = 0;
        // The time images and buffers took to make, so far, and that of vkCreateImage and
        // vkBindImageMemory of it.
        std::atomic<std::uint64_t> make_ns = 0;
        std::atomic<std::uint64_t> create_ns = 0;
        std::atomic<std::uint64_t> bind_ns = 0;
        // Memory allocated of the driver (the blocks images and buffers share) and freed so far, and
        // the time that took with the finding of room in them.
        std::atomic<std::uint64_t> allocations = 0;
        std::atomic<std::uint64_t> allocate_ns = 0;
        std::atomic<std::uint64_t> frees = 0;
        std::atomic<std::uint64_t> free_ns = 0;
    };
    Live live;
    std::uint32_t most_allocations = 0;  // that the device allows at once (maxMemoryAllocationCount)
    bool pipeline_libraries = false;     // links pipelines from libraries, quickly
    bool statistics = false;             // counts shaders' invocations (pipelineStatisticsQuery)

    Core() = default;
    ~Core();
    Core(const Core&) = delete;
    Core& operator=(const Core&) = delete;
    Core(Core&&) = delete;
    Core& operator=(Core&&) = delete;

    // The allocator, once there is a device.
    Status MakeAllocator();
    // Memory of a type the requirements allow with `required`, `preferred` too where there is one: a
    // piece of a block shared with others (an allocation of the driver's takes a millisecond or
    // more, and a scene that loads makes hundreds of textures in a frame), mapped where `required`
    // has it visible to the host. Counted and timed (Live).
    Result<VmaAllocation> Allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags required,
                                   VkMemoryPropertyFlags preferred);
    void Free(VmaAllocation allocation);
    // vkAllocateMemory and vkFreeMemory, for memory of a kind the allocator does not make.
    VkResult Allocate(const VkMemoryAllocateInfo& info, VkDeviceMemory& allocated);
    void Free(VkDeviceMemory allocated);
};

// A texture's image on the device, and the layout the commands submitted so far leave it in.
struct TextureBacking final : Backing {
    std::shared_ptr<Core> core;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation memory = VK_NULL_HANDLE;
    std::uint64_t memory_size = 0;  // counted in Core::live
    VkImageView view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    // The image's format: the texture's, but an ASTC texture's is its texels decoded, RGBA8 sRGB,
    // as its storage is decoded when uploaded.
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool decoded = false;
    bool red_and_blue_swapped = false;      // B5G6R5 texels held as R5G6B5 (submit.cpp)
    std::map<ViewDesc, VkImageView> views;  // shaders' views, made as draws need them
    bool color_target = false;              // has COLOR_ATTACHMENT usage
    bool storage = false;                   // has STORAGE usage: shaders use it in the GENERAL layout
    bool gpu_written = false;               // its texels are the GPU's, no longer its storage's
    std::optional<std::uint64_t> uploaded;  // the hash of its storage's bytes last uploaded
    std::uint64_t storage_size = 0;         // those bytes
    ~TextureBacking() override;
};

// A pool's buffer on the device: host-visible memory the pool's bytes are copied into before a
// submission, and the bytes the GPU wrote copied back from after it.
struct PoolBacking final : Backing {
    std::shared_ptr<Core> core;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation memory = VK_NULL_HANDLE;  // a buffer of the device's own
    VkDeviceMemory host = VK_NULL_HANDLE;   // the pool's memory imported
    std::uint64_t memory_size = 0;          // counted in Core::live
    std::byte* mapped = nullptr;
    bool reused = false;         // a staging buffer other submissions fill in turn (Impl::free_staging)
    bool imported = false;       // the pool's own memory: `mapped` is its storage, and nothing is copied
    std::uint64_t last_use = 0;  // the last submission that named it
    // For a pool in a block of memory imported whole (Device::ImportAhead): the block, whose buffer
    // `buffer` is, and where in it the pool's bytes begin.
    std::shared_ptr<const PoolBacking> block;
    std::uint64_t base = 0;
    ~PoolBacking() override;
};

// The vertex input a pipeline reads: the attributes the vertex stage reads, and the streams they
// read from, as (binding, stream).
struct VertexInput {
    std::vector<VertexAttribute> attributes;
    std::vector<std::pair<std::uint32_t, VertexStream>> streams;
    auto operator<=>(const VertexInput&) const = default;
};
struct PipelineKey {
    std::vector<VkFormat> formats;                 // the colour targets'
    VkFormat depth_stencil = VK_FORMAT_UNDEFINED;  // the depth-stencil target's, if any
    VertexInput vertex;
    std::vector<std::optional<BlendFunction>> blends;  // each colour target's, if it blends
    std::vector<std::uint8_t> masks;                   // the channels written of each (SetChannelMasks)
    std::optional<LogicOp> logic_op{};
    std::uint32_t samples = 1;      // the targets', a texel
    std::uint32_t sample_mask = 1;  // those drawn to, no bits past the last
    bool alpha_to_coverage = false;
    bool depth_clamp = false;
    Primitive primitive = Primitive::kTriangles;
    auto operator<=>(const PipelineKey&) const = default;
};

// A program on the device: its shape's modules and layout (push descriptors, a binding for each
// resource its shaders read) and pipelines, which the device's pipeline store keeps (shared with
// every program of the same shape), and what its descriptors are bound from.
struct ProgramBacking final : Backing {
    std::shared_ptr<Core> core;
    std::shared_ptr<ShapeBacking> shape;
    VkPipeline compute_pipeline = VK_NULL_HANDLE;  // a compute program's
    VkPipelineLayout layout = VK_NULL_HANDLE;      // the shape's
    struct Uniform {
        Stage stage = Stage::kVertex;
        std::uint32_t index = 0;    // the game's binding
        std::uint32_t binding = 0;  // the shader's
    };
    std::vector<Uniform> uniforms;
    struct Sampled {
        Stage stage = Stage::kVertex;
        StageTexture texture;
    };
    std::vector<Sampled> textures;
    struct Stored {
        Stage stage = Stage::kVertex;
        StageStorage storage;
    };
    std::vector<Stored> storage;
    struct Imaged {
        Stage stage = Stage::kVertex;
        StageImage image;
    };
    std::vector<Imaged> images;
    std::vector<StageConstants> constants;  // the program's own
    std::vector<std::uint32_t> inputs;      // the vertex attribute locations the vertex stage reads
    // The program translated again, for each variant a draw or dispatch has needed.
    std::map<ProgramVariant, std::shared_ptr<Program>> variants;
};

// The program's shape on the device, made the first time a submission draws with it.
// Has the store's workers compile a program's shaders before a draw needs them.
void MakeAhead(const Core& core, const Program& program);
Result<ProgramBacking*> ProgramOf(const std::shared_ptr<Core>& core, Program& program);

// A texture format's Vulkan format.
VkFormat VulkanFormat(Format format);
// A vertex attribute format's.
VkFormat VulkanFormat(VertexFormat format);

// Bytes the GPU writes into a pool, copied back to the game's memory when the submission is done.
struct WriteBack {
    std::shared_ptr<Pool> pool;
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
    bool red_and_blue_swapped = false;  // texels of a B5G6R5 texture, R5G6B5 in the buffer
};

// A submission still running: its lists (with everything they name) and what it writes.
struct Pending {
    std::uint64_t number = 0;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    std::optional<std::uint32_t> timestamps;  // the first of its queries, where the queue has them
    bool presents = false;                    // ends with a presentation to the window
    // Its passes in order where they are timed (Device::TimePasses), each with one sample yet, and
    // the first of their queries.
    std::vector<Device::Pass> passes;
    std::uint32_t first_pass = 0;
    std::vector<std::shared_ptr<const CommandList>> lists;
    std::vector<WriteBack> write_backs;
    bool copies_back = false;                           // some of them are not made in place (Impl::Retire)
    std::vector<std::unique_ptr<PoolBacking>> staging;  // textures' texels on their way up (Impl::free_staging)
    std::vector<std::shared_ptr<Pool>> versions;       // buffers' bytes as single draws read them (Impl::free_versions)
    std::vector<std::unique_ptr<PoolBacking>> locals;  // copies dispatches work on (Impl::free_locals)
    // Textures it uses besides its lists' (copies of render targets draws sample, a texture presented)
    std::vector<std::shared_ptr<Texture>> textures;
};

struct Device::Impl {
    std::shared_ptr<Core> core;
    std::string description;

    std::mutex mutex;  // guards everything below, and the backings of what submissions name
    VkCommandPool command_pool = VK_NULL_HANDLE;
    VkSemaphore timeline = VK_NULL_HANDLE;  // signalled with each submission's number
    // Timestamps at each submission's start and end, and where one that presents has the window's
    // image: kTimestamps queries for each of kTimestampSlots submissions in turn (none where the
    // queue has no timestamps), and nanoseconds a tick.
    static constexpr std::uint32_t kTimestampSlots = 16;
    static constexpr std::uint32_t kTimestamps = 3;
    // The submissions that may run at once: a game submits a frame and presents it, and then records
    // the next frame while both run, so four keep the device a frame behind without making the
    // next frame wait for the last.
    static constexpr std::size_t kInFlight = 4;
    static_assert(kTimestampSlots > kInFlight);
    VkQueryPool timestamps = VK_NULL_HANDLE;
    double timestamp_period = 0.0;
    std::uint64_t last_tick = 0;  // the end of the last submission retired
    // Device::TimePasses: a timestamp at the end of each pass, and its shaders' invocations, for up
    // to kMostPasses of a submission (its last takes in any more), and what those done add up to.
    static constexpr std::uint32_t kMostPasses = 256;
    VkQueryPool pass_ends = VK_NULL_HANDLE;
    VkQueryPool pass_statistics = VK_NULL_HANDLE;  // none where the device does not count them
    std::map<Device::Pass::Key, Device::Pass> passes;
    void AddPasses(Pending& done, std::uint64_t start);
    [[nodiscard]] std::uint64_t ToNanoseconds(std::uint64_t ticks) const;
    // Written under the lock; a wait reads them without it (Device::WaitFor), which a submission holds
    // while it is recorded.
    std::atomic<std::uint64_t> submitted = 0;
    std::atomic<std::uint64_t> retired = 0;  // the last submission whose writes were copied back
    // The first submission not retired whose writes are to be copied, or kNoCopies.
    static constexpr std::uint64_t kNoCopies = ~std::uint64_t{0};
    std::atomic<std::uint64_t> first_to_copy = kNoCopies;
    std::deque<Pending> pending;
    // The state commands set, which lasts from list to list and submission to submission, as the
    // GPU's state does (a submission refused keeps none of what it set).
    struct State {
        std::vector<std::shared_ptr<Texture>> targets;
        std::shared_ptr<Texture> depth_target;
        SetDepthState depth;
        SetCullState cull;
        SetDepthBias depth_bias;
        bool depth_clamp = false;
        SetStencilState stencil;
        std::array<std::uint32_t, 2> stencil_compare_mask = {0xFF, 0xFF};  // front, back
        std::array<std::uint32_t, 2> stencil_write_mask = {0xFF, 0xFF};
        std::array<std::uint32_t, 2> stencil_reference = {0, 0};
        SetColorState color;
        float alpha_reference = 0.0F;
        std::uint32_t sample_mask = SetSampleMask{}.mask;
        bool alpha_to_coverage = false;
        SetChannelMasks channels;
        std::array<BlendFunction, kColorTargets> blends{};
        std::array<float, 4> blend_color{};
        std::shared_ptr<Program> program;
        std::shared_ptr<Program> compute_program;
        std::optional<SetViewport> viewport;
        SetDepthRange depth_range;
        std::optional<SetScissor> scissor;
        std::array<std::array<std::optional<BindUniformBuffer>, kUniformBuffersPerStage>, kStages> uniforms;
        std::vector<VertexAttribute> vertex_attributes;
        std::vector<VertexStream> vertex_streams;
        std::array<std::optional<BindVertexBuffer>, kVertexStreams> vertex_buffers;
        std::array<std::array<std::optional<BindTexture>, kTexturesPerStage>, kStages> textures;
        std::array<std::array<std::optional<BindStorageBuffer>, kStorageBuffersPerStage>, kStages> storage;
        std::array<std::array<std::optional<BindImage>, kImagesPerStage>, kStages> images;
    };
    State state;
    // Zero texels for what shaders sample where no texture is bound, made when first needed: six
    // layers of one texel (seen as 2D, a 2D array, a cube or a cube array), a 3D texel, and six
    // layers of a depth.
    std::shared_ptr<Texture> zero_layers;
    std::shared_ptr<Texture> zero_volume;
    std::shared_ptr<Texture> zero_depth;
    // Zeros for what shaders read as a uniform or storage buffer where none is bound (what they write
    // there is not copied back), made when first needed.
    std::shared_ptr<Pool> zero_buffer;
    // Memory for the bytes of buffers as single draws read them, where the buffer itself holds others
    // then: in pieces of kVersionsSize, used by a submission and free again once it is done.
    static constexpr std::uint64_t kVersionsSize = std::uint64_t{256} * 1024;
    std::vector<std::shared_ptr<Pool>> free_versions;
    // Buffers in the device's own memory for the copies that dispatches work on (submit.cpp, Localize),
    // of kLocalsSize, which is the most copied of one buffer: used by a submission and free again
    // once it is done.
    static constexpr std::uint64_t kLocalsSize = std::uint64_t{4} * 1024 * 1024;
    std::vector<std::unique_ptr<PoolBacking>> free_locals;
    // Buffers for textures' texels on their way up: of kStagingSize, each filled by the textures of
    // one submission in turn and free again once it is done (kFreeStaging are kept); a texture
    // larger than that has one of its own.
    static constexpr std::uint64_t kStagingSize = std::uint64_t{16} * 1024 * 1024;
    static constexpr std::size_t kFreeStaging = 4;
    std::vector<std::unique_ptr<PoolBacking>> free_staging;
    // The blocks of the game's memory imported whole, by where they begin (null: the device refused
    // it), and what guards them: not the device's lock, which a submission holds as it is recorded.
    std::mutex blocks_mutex;
    std::map<const std::byte*, std::shared_ptr<const PoolBacking>> blocks;
    // Decodes ASTC textures on the device (none until the first one, or where the options have it
    // off), into a buffer in the device's own memory their texels are then copied from: made once the
    // decoder is there, and used by every submission in turn.
    bool astc_on_device = false;
    std::unique_ptr<AstcDecoder> astc;
    static constexpr std::uint64_t kAstcTexelsSize = std::uint64_t{64} * 1024 * 1024;
    std::unique_ptr<PoolBacking> astc_texels;
    // Threads that untile textures as a submission is recorded, and decode them where the device does
    // not, and the last they decoded.
    std::unique_ptr<Workers> workers;
    DecodedTextures decoded{std::uint64_t{256} * 1024 * 1024};
    // Copies of render targets that draws sample (TargetCopy), one for each target, kept while their
    // target lasts and draws go on sampling them.
    struct TargetCopy {
        std::weak_ptr<Texture> of;
        std::shared_ptr<Texture> copy;
        std::uint64_t last_use = 0;  // the last submission that sampled it
    };
    std::map<const Texture*, TargetCopy> target_copies;

    // The frames presented: the last presentation's number and pool (the texels, rows packed), and
    // how many there were.
    std::shared_ptr<Pool> display;
    std::uint64_t display_width = 0;
    std::uint64_t display_height = 0;
    std::uint64_t last_present = 0;
    std::uint64_t presents = 0;
    Device::Stats stats;          // all but submissions and presents, kept above
    std::uint64_t submit_ns = 0;  // Device::HostTimes'
    std::uint64_t display_wait_ns = 0;
    std::uint64_t show_ns = 0;
    std::uint64_t retire_ns = 0;

    // With a surface: its swapchain, made at the first presentation and again when the window's
    // size or the texture's colour encoding changes, or the surface says it is out of date.
    struct Swapchain {
        std::function<std::pair<std::uint32_t, std::uint32_t>()> size;
        VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;  // the device's, of the one wanted
        VkSwapchainKHR handle = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkExtent2D extent{};
        bool srgb = false;   // made for sRGB textures (an sRGB format, so their bytes reach the display as they are)
        bool stale = false;  // to be made again before the next presentation
        std::pair<std::uint32_t, std::uint32_t> made_for{};  // the window's size it was made at
        std::vector<VkImage> images;
        std::vector<VkSemaphore> rendered;  // per image: what the presentation waits for
        std::vector<VkSemaphore> acquired;  // in turn: what the blit into an acquired image waits for
        std::size_t next = 0;               // the next of `acquired`
    };
    std::optional<Swapchain> swapchain;

    // The pipeline cache's file and the header that says whose it is (none without a cache folder),
    // and what went wrong with it.
    std::mutex cache_mutex;  // guards these, and writing the file
    std::optional<std::filesystem::path> pipeline_cache_file;
    std::vector<std::byte> pipeline_cache_header;
    std::string cache_problem;

    Impl() = default;
    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    // Copies back what the submissions done by `completed` wrote, and frees them; under `mutex`.
    void Retire(std::uint64_t completed);
    // Destroys the swapchain's handle, images' semaphores and all, once the device is idle.
    void DropSwapchain();
};

// The present mode the device has of the one wanted: FIFO where it lacks it.
VkPresentModeKHR PresentModeOf(const Core& core, PresentMode wanted);
// (Re)makes the swapchain at the window's size now, for sRGB textures or others, once the device is
// idle; the size is 0 x 0 (and no swapchain) while the window is minimized. Under the device's lock.
Status MakeSwapchain(Device::Impl& impl, bool srgb);

}  // namespace biwa::gpu
