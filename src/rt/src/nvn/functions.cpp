// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// The NVN functions Biwa implements (docs/notes/nvn-abi.md): builders and state objects as plain
// data in the game's memory, initialised objects in the runtime's tables, and command recording
// with what it copies at record time. Each takes the Nvn and its C arguments (pointers as guest
// addresses); the table at the end makes their adapters.

#include "functions.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../call_times.h"
#include "adapter.h"
#include "biwa/gpu/block_linear.h"
#include "biwa/rt/address_space.h"
#include "biwa/shader/translate.h"
#include "slow_frame.h"
#include "state.h"

namespace biwa::rt::nvn {
namespace {

using Address = std::uint64_t;  // a guest address the game gave
using Lock = std::scoped_lock<std::mutex>;

// Builders' layouts (Biwa's, inside NVN's sizes): the device first, then their settings.
constexpr Address kBuilderDevice = 0x0;
constexpr std::size_t kBuilderSize = 0x40;
constexpr std::size_t kSamplerBuilderSize = 0x40;  // what a retail game allocates
constexpr Address kBuilderSettings = 0x8;

// NVN values Biwa reads (pending confirmation, docs/notes/nvn-abi.md).
constexpr std::uint32_t kTarget2D = 1;
constexpr std::uint32_t kTarget3D = 2;
constexpr std::uint32_t kTarget2DArray = 4;
constexpr std::uint32_t kTarget2DMultisample = 5;
constexpr std::uint32_t kTarget2DMultisampleArray = 6;
constexpr std::uint32_t kTargetCubemap = 8;
constexpr std::uint32_t kTargetCubemapArray = 9;
constexpr std::uint32_t kLinearFlag = 0x10;              // NVN_TEXTURE_FLAGS_LINEAR: rows a stride apart
constexpr std::uint32_t kLinearRenderTargetFlag = 0x40;  // NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET
constexpr std::uint32_t kLinearStrideAlignment = 32;     // LINEAR_TEXTURE_STRIDE_ALIGNMENT, as the device reports it
constexpr std::uint32_t kImageFlag = 0x4;                // NVN_TEXTURE_FLAGS_IMAGE: it may be bound as an image
// Block-linear layout: GOBs of 64 bytes by 8 rows, stacked into blocks up to 16 GOBs (log2 4) high
// and, for a 3D texture, up to 32 slices (log2 5) deep.
constexpr std::uint8_t kMaxBlockHeight = 4;
constexpr std::uint8_t kMaxBlockDepth = 5;
constexpr std::uint64_t kPoolAlignment = 0x1000;
constexpr std::uint64_t kTextureAlignment = 0x200;
constexpr int kTextureIdBits = 20;
constexpr std::int32_t kColorTargets = 8;
constexpr std::uint64_t kWaitForever = ~std::uint64_t{0};

void Zero(Address object, std::size_t size) { std::memset(sem_host(object), 0, size); }

State& StateOf(Nvn& nvn) { return nvn.state(); }

// ---- Debug labels: for debuggers and captures; nothing in Biwa shows them, so the object only
// has to exist. kName is the function's name, as a stop names it.

template <class T, Kind kKind, const char* kName>
void SetDebugLabel(Nvn& nvn, Address object, Address /*label*/) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Get<T>(kKind, object, kName);
}
constexpr char kDeviceLabel[] = "nvnDeviceSetDebugLabel";
constexpr char kQueueLabel[] = "nvnQueueSetDebugLabel";
constexpr char kWindowLabel[] = "nvnWindowSetDebugLabel";
constexpr char kProgramLabel[] = "nvnProgramSetDebugLabel";
constexpr char kMemoryPoolLabel[] = "nvnMemoryPoolSetDebugLabel";
constexpr char kTexturePoolLabel[] = "nvnTexturePoolSetDebugLabel";
constexpr char kSamplerPoolLabel[] = "nvnSamplerPoolSetDebugLabel";
constexpr char kBufferLabel[] = "nvnBufferSetDebugLabel";
constexpr char kTextureLabel[] = "nvnTextureSetDebugLabel";
constexpr char kSamplerLabel[] = "nvnSamplerSetDebugLabel";
constexpr char kSetTexturePool[] = "nvnCommandBufferSetTexturePool";
constexpr char kSetSamplerPool[] = "nvnCommandBufferSetSamplerPool";
constexpr char kCommandBufferLabel[] = "nvnCommandBufferSetDebugLabel";
constexpr char kSyncLabel[] = "nvnSyncSetDebugLabel";

// ---- Device

void DeviceBuilderSetDefaults(Nvn& /*nvn*/, Address builder) { Zero(builder, kBuilderSize); }
void DeviceBuilderSetFlags(Nvn& /*nvn*/, Address builder, std::int32_t flags) {
    Store(builder + kBuilderSettings, flags);
}
std::int32_t DeviceBuilderGetFlags(Nvn& /*nvn*/, Address builder) {
    return Load<std::int32_t>(builder + kBuilderSettings);
}

std::int32_t DeviceInitialize(Nvn& nvn, Address device, Address builder) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Add(Kind::kDevice, device, Device{.flags = Load<std::uint32_t>(builder + kBuilderSettings)});
    return 1;
}
void DeviceFinalize(Nvn& nvn, Address device) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Remove(Kind::kDevice, device, "nvnDeviceFinalize");
}

// The depth range clip space maps to: OpenGL's, near at -w (0), or near at 0 (1). Kept for the
// draws that will read it.
void DeviceSetDepthMode(Nvn& nvn, Address device, std::int32_t mode) {
    constexpr std::string_view kFunction = "nvnDeviceSetDepthMode";
    const Lock lock(StateOf(nvn).mutex);
    Device& found = StateOf(nvn).Get<Device>(Kind::kDevice, device, kFunction);
    if (mode != 0 && mode != 1) {
        Stop(std::format("{}: depth mode {} is not one NVN has", kFunction, mode));
    }
    found.depth_mode = static_cast<std::uint32_t>(mode);
}
std::int32_t DeviceGetDepthMode(Nvn& nvn, Address device) {
    const Lock lock(StateOf(nvn).mutex);
    return static_cast<std::int32_t>(
        StateOf(nvn).Get<Device>(Kind::kDevice, device, "nvnDeviceGetDepthMode").depth_mode);
}

// Where window coordinates start: the bottom left (LOWER_LEFT, 0, OpenGL's and the default) or the
// top left (UPPER_LEFT, 1). Biwa draws as LOWER_LEFT, so texture row 0 is the bottom of what is
// drawn, and a lower-left window's frames are shown from their last row (QueuePresentTexture).
void DeviceSetWindowOriginMode(Nvn& nvn, Address device, std::int32_t mode) {
    constexpr std::string_view kFunction = "nvnDeviceSetWindowOriginMode";
    const Lock lock(StateOf(nvn).mutex);
    Device& found = StateOf(nvn).Get<Device>(Kind::kDevice, device, kFunction);
    if (mode == 1) {
        Stop(std::format("{}: the upper-left window origin, which is not drawn yet", kFunction));
    }
    if (mode != 0) {
        Stop(std::format("{}: window origin mode {} is not one NVN has", kFunction, mode));
    }
    found.window_origin = static_cast<std::uint32_t>(mode);
}
std::int32_t DeviceGetWindowOriginMode(Nvn& nvn, Address device) {
    const Lock lock(StateOf(nvn).mutex);
    return static_cast<std::int32_t>(
        StateOf(nvn).Get<Device>(Kind::kDevice, device, "nvnDeviceGetWindowOriginMode").window_origin);
}

Address DeviceGetProcAddress(Nvn& nvn, Address /*device*/, Address name) { return nvn.ProcAddress(LoadString(name)); }

// NVNdeviceInfo: what a retail console answers (docs/notes/nvn-abi.md); the API version is Biwa's
// choice, SUPPORTS_DEBUG_LAYER pending confirmation. Using a feature Biwa does not implement still
// stops where it is used.
constexpr std::array<std::pair<std::int32_t, std::int32_t>, 96> kDeviceInfo = {{
    {0, 53},          // API_MAJOR_VERSION
    {1, 312},         // API_MINOR_VERSION
    {2, 14},          // UNIFORM_BUFFER_BINDINGS_PER_STAGE
    {3, 0x10000},     // MAX_UNIFORM_BUFFER_SIZE
    {4, 256},         // UNIFORM_BUFFER_ALIGNMENT
    {5, 8},           // COLOR_BUFFER_BINDINGS
    {6, 16},          // VERTEX_BUFFER_BINDINGS
    {7, 4},           // TRANSFORM_FEEDBACK_BUFFER_BINDINGS
    {8, 16},          // SHADER_STORAGE_BUFFER_BINDINGS_PER_STAGE
    {9, 32},          // TEXTURE_BINDINGS_PER_STAGE
    {10, 16},         // COUNTER_ALIGNMENT
    {11, 4},          // TRANSFORM_FEEDBACK_BUFFER_ALIGNMENT
    {12, 4},          // TRANSFORM_FEEDBACK_CONTROL_ALIGNMENT
    {13, 4},          // INDIRECT_DRAW_ALIGNMENT
    {14, 16},         // VERTEX_ATTRIBUTES
    {15, 32},         // TEXTURE_DESCRIPTOR_SIZE
    {16, 32},         // SAMPLER_DESCRIPTOR_SIZE
    {17, 256},        // RESERVED_TEXTURE_DESCRIPTORS
    {18, 256},        // RESERVED_SAMPLER_DESCRIPTORS
    {19, 4},          // COMMAND_BUFFER_COMMAND_ALIGNMENT
    {20, 8},          // COMMAND_BUFFER_CONTROL_ALIGNMENT
    {21, 512},        // COMMAND_BUFFER_MIN_COMMAND_SIZE
    {22, 256},        // COMMAND_BUFFER_MIN_CONTROL_SIZE
    {23, 2},          // SHADER_SCRATCH_MEMORY_SCALE_FACTOR_MINIMUM
    {24, 256},        // SHADER_SCRATCH_MEMORY_SCALE_FACTOR_RECOMMENDED
    {25, 0x1000},     // SHADER_SCRATCH_MEMORY_ALIGNMENT
    {26, 0x20000},    // SHADER_SCRATCH_MEMORY_GRANULARITY
    {27, 16},         // MAX_TEXTURE_ANISOTROPY
    {28, 1536},       // MAX_COMPUTE_WORK_GROUP_SIZE_X
    {29, 1024},       // MAX_COMPUTE_WORK_GROUP_SIZE_Y
    {30, 64},         // MAX_COMPUTE_WORK_GROUP_SIZE_Z
    {31, 1536},       // MAX_COMPUTE_WORK_GROUP_SIZE_THREADS
    {32, 65535},      // MAX_COMPUTE_DISPATCH_WORK_GROUPS_X
    {33, 65535},      // MAX_COMPUTE_DISPATCH_WORK_GROUPS_Y
    {34, 65535},      // MAX_COMPUTE_DISPATCH_WORK_GROUPS_Z
    {35, 8},          // IMAGE_BINDINGS_PER_STAGE
    {36, 0x100000},   // MAX_TEXTURE_POOL_SIZE
    {37, 0x1000},     // MAX_SAMPLER_POOL_SIZE
    {38, 16},         // MAX_VIEWPORTS
    {39, 0x1000},     // MEMPOOL_TEXTURE_OBJECT_PAGE_ALIGNMENT
    {40, 1},          // SUPPORTS_MIN_MAX_FILTERING
    {41, 1},          // SUPPORTS_STENCIL8_FORMAT
    {42, 1},          // SUPPORTS_ASTC_FORMATS
    {43, 0x40000},    // L2_SIZE
    {44, 15},         // MAX_TEXTURE_LEVELS
    {45, 2048},       // MAX_TEXTURE_LAYERS
    {46, 1},          // GLSLC_MAX_SUPPORTED_GPU_CODE_MAJOR_VERSION
    {47, 1},          // GLSLC_MIN_SUPPORTED_GPU_CODE_MAJOR_VERSION
    {48, 14},         // GLSLC_MAX_SUPPORTED_GPU_CODE_MINOR_VERSION
    {49, 5},          // GLSLC_MIN_SUPPORTED_GPU_CODE_MINOR_VERSION
    {50, 1},          // SUPPORTS_CONSERVATIVE_RASTER
    {51, 8},          // SUBPIXEL_BITS
    {52, 8},          // MAX_SUBPIXEL_BIAS_BITS
    {53, 4},          // INDIRECT_DISPATCH_ALIGNMENT
    {54, 32},         // ZCULL_SAVE_RESTORE_ALIGNMENT
    {55, 128},        // SHADER_SCRATCH_MEMORY_COMPUTE_SCALE_FACTOR_MINIMUM
    {56, 32},         // LINEAR_TEXTURE_STRIDE_ALIGNMENT
    {57, 128},        // LINEAR_RENDER_TARGET_STRIDE_ALIGNMENT
    {58, 0x10000},    // MEMORY_POOL_PAGE_SIZE
    {59, 1},          // SUPPORTS_ZERO_FROM_UNMAPPED_VIRTUAL_POOL_PAGES
    {60, 4},          // UNIFORM_BUFFER_UPDATE_ALIGNMENT
    {61, 0x4000},     // MAX_TEXTURE_SIZE
    {62, 0x8000000},  // MAX_BUFFER_TEXTURE_SIZE
    {63, 2048},       // MAX_3D_TEXTURE_SIZE
    {64, 0x4000},     // MAX_CUBE_MAP_TEXTURE_SIZE
    {65, 0x4000},     // MAX_RECTANGLE_TEXTURE_SIZE
    {66, 1},          // SUPPORTS_PASSTHROUGH_GEOMETRY_SHADERS
    {67, 1},          // SUPPORTS_VIEWPORT_SWIZZLE
    {68, 1},          // SUPPORTS_SPARSE_TILED_PACKAGED_TEXTURES
    {69, 1},          // SUPPORTS_ADVANCED_BLEND_MODES
    {70, 5},          // MAX_PRESENT_INTERVAL
    {71, 1},          // SUPPORTS_DRAW_TEXTURE
    {72, 1},          // SUPPORTS_TARGET_INDEPENDENT_RASTERIZATION
    {73, 1},          // SUPPORTS_FRAGMENT_COVERAGE_TO_COLOR
    {74, 1},          // SUPPORTS_POST_DEPTH_COVERAGE
    {75, 1},          // SUPPORTS_IMAGES_USING_TEXTURE_HANDLES
    {76, 1},          // SUPPORTS_SAMPLE_LOCATIONS
    {77, 16},         // MAX_SAMPLE_LOCATION_TABLE_ENTRIES
    {78, 1024},       // SHADER_CODE_MEMORY_POOL_PADDING_SIZE
    {79, 32},         // MAX_PATCH_SIZE
    {80, 0x1000},     // QUEUE_COMMAND_MEMORY_GRANULARITY
    {81, 0x10000},    // QUEUE_COMMAND_MEMORY_MIN_SIZE
    {82, 0x10000},    // QUEUE_COMMAND_MEMORY_DEFAULT_SIZE
    {83, 256},        // QUEUE_COMPUTE_MEMORY_GRANULARITY
    {84, 0x4000},     // QUEUE_COMPUTE_MEMORY_MIN_SIZE
    {85, 0x40000},    // QUEUE_COMPUTE_MEMORY_DEFAULT_SIZE
    {86, 0x1000},     // QUEUE_COMMAND_MEMORY_MIN_FLUSH_THRESHOLD
    {87, 1},          // SUPPORTS_FRAGMENT_SHADER_INTERLOCK
    {88, 4},          // MAX_TEXTURES_PER_WINDOW
    {89, 2},          // MIN_TEXTURES_PER_WINDOW
    {90, 0},          // SUPPORTS_DEBUG_LAYER
    {91, 0x1000},     // QUEUE_CONTROL_MEMORY_MIN_SIZE
    {92, 0x4000},     // QUEUE_CONTROL_MEMORY_DEFAULT_SIZE
    {93, 0x1000},     // QUEUE_CONTROL_MEMORY_GRANULARITY
    {94, 128},        // SEPARATE_TEXTURE_BINDINGS_PER_STAGE
    {95, 32},         // SEPARATE_SAMPLER_BINDINGS_PER_STAGE
}};
// A texture handle's IDs can name every descriptor the pools may hold.
static_assert(std::ranges::find(kDeviceInfo, 36, &std::pair<std::int32_t, std::int32_t>::first)->second ==
              1 << kTextureIdBits);  // MAX_TEXTURE_POOL_SIZE
static_assert(std::ranges::find(kDeviceInfo, 37, &std::pair<std::int32_t, std::int32_t>::first)->second ==
              1 << (32 - kTextureIdBits));  // MAX_SAMPLER_POOL_SIZE

void DeviceGetInteger(Nvn& nvn, Address device, std::int32_t info, Address value) {
    {
        const Lock lock(StateOf(nvn).mutex);
        StateOf(nvn).Get<Device>(Kind::kDevice, device, "nvnDeviceGetInteger");
    }
    const auto found = std::ranges::find(kDeviceInfo, info, &std::pair<std::int32_t, std::int32_t>::first);
    if (found == kDeviceInfo.end()) {
        Stop(std::format("nvnDeviceGetInteger: device info {} is not known yet", info));
    }
    Store(value, found->second);
}

std::uint64_t DeviceGetTextureHandle(Nvn& /*nvn*/, Address /*device*/, std::int32_t texture, std::int32_t sampler) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(sampler)) << kTextureIdBits) |
           (static_cast<std::uint32_t>(texture) & ((1U << kTextureIdBits) - 1));
}

// An image's handle is its ID (Biwa's choice: NVN's handles are opaque to the game).
std::uint64_t DeviceGetImageHandle(Nvn& /*nvn*/, Address /*device*/, std::int32_t image) {
    return static_cast<std::uint32_t>(image);
}

// ---- Builders with a device: queue, memory pool, buffer, texture, sampler, window

void BuilderSetDevice(Nvn& /*nvn*/, Address builder, Address device) { Store(builder + kBuilderDevice, device); }
template <std::size_t kSize>
void BuilderSetDefaults(Nvn& /*nvn*/, Address builder) {  // keeps the device, as NVN does
    std::memset(sem_host(builder + kBuilderSettings), 0, kSize - kBuilderSettings);
}

// The builder's device, which must be initialised.
Address BuilderDevice(State& state, Address builder, std::string_view function) {
    const auto device = Load<Address>(builder + kBuilderDevice);
    state.Get<Device>(Kind::kDevice, device, function);
    return device;
}

// ---- Queue and sync

// NVNqueueBuilder's settings (Biwa's layout after the device): flags, the command, compute and
// control memory sizes, the game's queue memory and its size, the command flush threshold. Biwa's
// queues keep none of that memory (lists run on the device at once); the settings are kept as
// given, 0 meaning NVN's default.
constexpr Address kQueueFlags = 0x8;
constexpr Address kQueueCommandMemorySize = 0x10;
constexpr Address kQueueComputeMemorySize = 0x18;
constexpr Address kQueueControlMemorySize = 0x20;
constexpr Address kQueueMemory = 0x28;
constexpr Address kQueueMemorySize = 0x30;
constexpr Address kQueueFlushThreshold = 0x38;

void QueueBuilderSetFlags(Nvn& /*nvn*/, Address builder, std::int32_t flags) { Store(builder + kQueueFlags, flags); }
void QueueBuilderSetCommandMemorySize(Nvn& /*nvn*/, Address builder, std::uint64_t size) {
    Store(builder + kQueueCommandMemorySize, size);
}
void QueueBuilderSetComputeMemorySize(Nvn& /*nvn*/, Address builder, std::uint64_t size) {
    Store(builder + kQueueComputeMemorySize, size);
}
void QueueBuilderSetControlMemorySize(Nvn& /*nvn*/, Address builder, std::uint64_t size) {
    Store(builder + kQueueControlMemorySize, size);
}
void QueueBuilderSetQueueMemory(Nvn& /*nvn*/, Address builder, Address memory, std::uint64_t size) {
    Store(builder + kQueueMemory, memory);
    Store(builder + kQueueMemorySize, size);
}
void QueueBuilderSetCommandFlushThreshold(Nvn& /*nvn*/, Address builder, std::uint64_t threshold) {
    Store(builder + kQueueFlushThreshold, threshold);
}

std::int32_t QueueInitialize(Nvn& nvn, Address queue, Address builder) {
    const Lock lock(StateOf(nvn).mutex);
    const Address device = BuilderDevice(StateOf(nvn), builder, "nvnQueueInitialize");
    StateOf(nvn).Add(Kind::kQueue, queue, Queue{.device = device});
    return 1;
}
void QueueFinalize(Nvn& nvn, Address queue) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Remove(Kind::kQueue, queue, "nvnQueueFinalize");
}

// What Submissions gives, or the Stop for what the device could not do of this call or one before.
template <class T>
T NumberOf(Result<T> result) {
    if (!result) {
        Stop(result.error().message());
    }
    return *std::move(result);
}

// Submitting hands the lists to the device's thread at once (Submissions; nvnQueueFlush has nothing
// left to do); waiting happens without the state's lock, so other threads go on calling NVN meanwhile.
void QueueSubmitCommands(Nvn& nvn, Address queue, std::int32_t count, Address handles) {
    constexpr std::string_view kFunction = "nvnQueueSubmitCommands";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    Queue& submitting = state.Get<Queue>(Kind::kQueue, queue, kFunction);
    std::vector<std::shared_ptr<const gpu::CommandList>> lists;
    for (std::int32_t i = 0; i < count; ++i) {
        const auto handle = Load<std::uint64_t>(handles + (8 * static_cast<std::uint64_t>(i)));
        const auto found = state.lists.find(handle);
        if (found == state.lists.end()) {
            Stop(std::format("{}: {:#x} is not a recorded command list", kFunction, handle));
        }
        lists.push_back(found->second);
    }
    state.Gpu(kFunction);
    submitting.submitted = NumberOf(state.submissions->Submit(std::move(lists), kFunction));
}
void QueueFlush(Nvn& nvn, Address queue) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Get<Queue>(Kind::kQueue, queue, "nvnQueueFlush");
}

// Waits for submission `number` (none without a device: nothing to wait for).
gpu::Device::Wait WaitForGpu(Submissions* submissions, std::uint64_t number, std::uint64_t timeout_ns) {
    if (submissions == nullptr) {
        return gpu::Device::Wait::kAlreadyDone;
    }
    return NumberOf(submissions->WaitFor(number, timeout_ns));
}

void QueueFinish(Nvn& nvn, Address queue) {
    constexpr std::string_view kFunction = "nvnQueueFinish";
    std::uint64_t number = 0;
    Submissions* submissions = nullptr;
    {
        const Lock lock(StateOf(nvn).mutex);
        number = StateOf(nvn).Get<Queue>(Kind::kQueue, queue, kFunction).submitted;
        submissions = StateOf(nvn).submissions.get();
    }
    WaitForGpu(submissions, number, kWaitForever);
}

// NVNsyncCondition: ALL_GPU_COMMANDS_COMPLETE, GRAPHICS_WORLD_SPACE_COMPLETE (pending confirmation);
// both wait for the whole submission.
constexpr std::int32_t kLastSyncCondition = 1;

void QueueFenceSync(Nvn& nvn, Address queue, Address sync, std::int32_t condition, std::int32_t /*flags*/) {
    constexpr std::string_view kFunction = "nvnQueueFenceSync";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    const Queue& fencing = state.Get<Queue>(Kind::kQueue, queue, kFunction);
    Sync& fenced = state.Get<Sync>(Kind::kSync, sync, kFunction);
    if (condition < 0 || condition > kLastSyncCondition) {
        Stop(std::format("{}: sync condition {} is not known yet", kFunction, condition));
    }
    fenced = {.fenced = true, .submission = fencing.submitted};
}

// NVNsyncWaitResult (pending confirmation).
constexpr std::int32_t kAlreadySignaled = 0;
constexpr std::int32_t kConditionSatisfied = 1;
constexpr std::int32_t kTimeoutExpired = 2;

std::int32_t SyncWait(Nvn& nvn, Address sync, std::uint64_t timeout_ns) {
    constexpr std::string_view kFunction = "nvnSyncWait";
    std::uint64_t number = 0;
    Submissions* submissions = nullptr;
    {
        const Lock lock(StateOf(nvn).mutex);
        const Sync& waited = StateOf(nvn).Get<Sync>(Kind::kSync, sync, kFunction);
        if (!waited.fenced) {
            Stop(std::format("{}: the sync was never fenced, so nothing would signal it", kFunction));
        }
        number = waited.submission;
        submissions = StateOf(nvn).submissions.get();
    }
    switch (WaitForGpu(submissions, number, timeout_ns)) {
        case gpu::Device::Wait::kAlreadyDone:
            return kAlreadySignaled;
        case gpu::Device::Wait::kDone:
            return kConditionSatisfied;
        case gpu::Device::Wait::kTimedOut:
            return kTimeoutExpired;
    }
    return kTimeoutExpired;
}

std::int32_t SyncInitialize(Nvn& nvn, Address sync, Address device) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Get<Device>(Kind::kDevice, device, "nvnSyncInitialize");
    StateOf(nvn).Add(Kind::kSync, sync, Sync{});
    return 1;
}
void SyncFinalize(Nvn& nvn, Address sync) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Remove(Kind::kSync, sync, "nvnSyncFinalize");
}

// ---- Memory pools: builder settings at 0x8 storage, 0x10 size, 0x18 flags

// NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS (1), or CPU_UNCACHED (2) or CPU_CACHED (4).
gpu::CpuAccess CpuAccessOf(std::uint32_t flags) {
    constexpr std::uint32_t kNoAccess = 1;
    return (flags & kNoAccess) != 0 ? gpu::CpuAccess::kNone : gpu::CpuAccess::kReadWrite;
}

void MemoryPoolBuilderSetStorage(Nvn& /*nvn*/, Address builder, Address memory, std::uint64_t size) {
    Store(builder + 0x8, memory);
    Store(builder + 0x10, size);
}
void MemoryPoolBuilderSetFlags(Nvn& /*nvn*/, Address builder, std::int32_t flags) { Store(builder + 0x18, flags); }
std::int32_t MemoryPoolBuilderGetFlags(Nvn& /*nvn*/, Address builder) { return Load<std::int32_t>(builder + 0x18); }
Address MemoryPoolBuilderGetMemory(Nvn& /*nvn*/, Address builder) { return Load<Address>(builder + 0x8); }
std::uint64_t MemoryPoolBuilderGetSize(Nvn& /*nvn*/, Address builder) { return Load<std::uint64_t>(builder + 0x10); }

std::int32_t MemoryPoolInitialize(Nvn& nvn, Address pool, Address builder) {
    MemoryPool settings{.storage = Load<Address>(builder + 0x8),
                        .size = Load<std::uint64_t>(builder + 0x10),
                        .flags = Load<std::uint32_t>(builder + 0x18)};
    if (settings.storage % kPoolAlignment != 0 || settings.size % kPoolAlignment != 0 || settings.size == 0) {
        Stop(std::format("nvnMemoryPoolInitialize: storage of {:#x} bytes at {:#x}, which is not whole 4 KiB pages",
                         settings.size, settings.storage));
    }
    settings.gpu = std::make_shared<gpu::Pool>(
        std::span(static_cast<std::byte*>(sem_host(settings.storage)), settings.size), CpuAccessOf(settings.flags));
    // The device takes the block of the heap it is in here, once for all the block's pools and
    // without the lock: a scene that loads makes dozens of pools on a thread of its own, which would
    // else stop the frame that first draws with them.
    if (const gpu::Device* const device = StateOf(nvn).gpu_made.load()) {
        if (const std::optional<rt::Region> block = HoldHeap(settings.storage, settings.size)) {
            device->ImportAhead(*settings.gpu, std::span(static_cast<std::byte*>(sem_host(block->base)), block->size));
        }
    }
    const Lock lock(StateOf(nvn).mutex);
    BuilderDevice(StateOf(nvn), builder, "nvnMemoryPoolInitialize");
    // Its GPU address is its storage's guest address: no two pools may share memory.
    auto& by_address = StateOf(nvn).pools_by_address;
    const auto next = by_address.lower_bound(settings.storage);
    if (next != by_address.end() && next->first < settings.storage + settings.size) {
        Stop(std::format("nvnMemoryPoolInitialize: storage at {:#x} overlaps the memory pool at {:#x}",
                         settings.storage, next->first));
    }
    if (next != by_address.begin() &&
        std::prev(next)->first + std::prev(next)->second->storage().size() > settings.storage) {
        Stop(std::format("nvnMemoryPoolInitialize: storage at {:#x} overlaps the memory pool at {:#x}",
                         settings.storage, std::prev(next)->first));
    }
    by_address.emplace(settings.storage, settings.gpu);
    StateOf(nvn).Add(Kind::kMemoryPool, pool, std::move(settings));
    return 1;
}
void MemoryPoolFinalize(Nvn& nvn, Address pool) {
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    // Its memory is the game's again, whatever still names the pool.
    const std::shared_ptr<gpu::Pool> memory =
        state.Get<MemoryPool>(Kind::kMemoryPool, pool, "nvnMemoryPoolFinalize").gpu;
    memory->Written(0, memory->storage().size());
    state.Remove(Kind::kMemoryPool, pool, "nvnMemoryPoolFinalize");
}
Address MemoryPoolMap(Nvn& nvn, Address pool) {
    const Lock lock(StateOf(nvn).mutex);
    return StateOf(nvn).Get<MemoryPool>(Kind::kMemoryPool, pool, "nvnMemoryPoolMap").storage;
}
Address MemoryPoolGetBufferAddress(Nvn& nvn, Address pool) {
    const Lock lock(StateOf(nvn).mutex);
    return StateOf(nvn).Get<MemoryPool>(Kind::kMemoryPool, pool, "nvnMemoryPoolGetBufferAddress").storage;
}
std::uint64_t MemoryPoolGetSize(Nvn& nvn, Address pool) {
    const Lock lock(StateOf(nvn).mutex);
    return StateOf(nvn).Get<MemoryPool>(Kind::kMemoryPool, pool, "nvnMemoryPoolGetSize").size;
}
std::int32_t MemoryPoolGetFlags(Nvn& nvn, Address pool) {
    const Lock lock(StateOf(nvn).mutex);
    return static_cast<std::int32_t>(
        StateOf(nvn).Get<MemoryPool>(Kind::kMemoryPool, pool, "nvnMemoryPoolGetFlags").flags);
}

// The pool `pool` names, holding [offset, offset + size) (Stop otherwise).
const MemoryPool& PoolRange(State& state, Address pool, std::uint64_t offset, std::uint64_t size,
                            std::string_view function) {
    const MemoryPool& found = state.Get<MemoryPool>(Kind::kMemoryPool, pool, function);
    if (offset > found.size || size > found.size - offset) {
        Stop(std::format("{}: {:#x} bytes at {:#x} of a memory pool of {:#x} bytes", function, size, offset,
                         found.size));
    }
    return found;
}

// ---- Buffers: builder settings at 0x8 pool, 0x10 offset, 0x18 size

void BufferBuilderSetStorage(Nvn& /*nvn*/, Address builder, Address pool, std::int64_t offset, std::uint64_t size) {
    Store(builder + 0x8, pool);
    Store(builder + 0x10, offset);
    Store(builder + 0x18, size);
}

std::int32_t BufferInitialize(Nvn& nvn, Address buffer, Address builder) {
    const Lock lock(StateOf(nvn).mutex);
    BuilderDevice(StateOf(nvn), builder, "nvnBufferInitialize");
    const auto offset = Load<std::uint64_t>(builder + 0x10);
    const auto size = Load<std::uint64_t>(builder + 0x18);
    const MemoryPool& pool = PoolRange(StateOf(nvn), Load<Address>(builder + 0x8), offset, size, "nvnBufferInitialize");
    StateOf(nvn).Add(Kind::kBuffer, buffer, Buffer{.address = pool.storage + offset, .size = size});
    return 1;
}
void BufferFinalize(Nvn& nvn, Address buffer) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Remove(Kind::kBuffer, buffer, "nvnBufferFinalize");
}
Address BufferMap(Nvn& nvn, Address buffer) {
    const Lock lock(StateOf(nvn).mutex);
    return StateOf(nvn).Get<Buffer>(Kind::kBuffer, buffer, "nvnBufferMap").address;
}
Address BufferGetAddress(Nvn& nvn, Address buffer) {
    const Lock lock(StateOf(nvn).mutex);
    return StateOf(nvn).Get<Buffer>(Kind::kBuffer, buffer, "nvnBufferGetAddress").address;
}
std::uint64_t BufferGetSize(Nvn& nvn, Address buffer) {
    const Lock lock(StateOf(nvn).mutex);
    return StateOf(nvn).Get<Buffer>(Kind::kBuffer, buffer, "nvnBufferGetSize").size;
}
// nvnBufferFlushMappedRange and InvalidateMappedRange carry a range of a CPU-cached pool from the
// CPU's cache to memory, and the other way: Biwa's storage is coherent, so a flush says only that the
// game wrote there (gpu::Pool::Written).
void BufferFlushMappedRange(Nvn& nvn, Address buffer, std::int64_t offset, std::uint64_t size) {
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    const Buffer& flushed = state.Get<Buffer>(Kind::kBuffer, buffer, "nvnBufferFlushMappedRange");
    if (const auto at = state.FindPool(flushed.address + static_cast<std::uint64_t>(offset), size)) {
        at->pool->Written(at->offset, size);
    }
}
void BufferInvalidateMappedRange(Nvn& nvn, Address buffer, std::int64_t /*offset*/, std::uint64_t /*size*/) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Get<Buffer>(Kind::kBuffer, buffer, "nvnBufferInvalidateMappedRange");
}

// ---- Textures: builder settings are a TextureSettings at 0x8

constexpr std::array<std::uint8_t, 4> kIdentitySwizzle = {2, 3, 4, 5};  // NVNtextureSwizzle R, G, B, A
constexpr std::uint8_t kLastSwizzle = 5;                                // NVN_TEXTURE_SWIZZLE_A, after ZERO, ONE

TextureSettings LoadTexture(Address builder) { return Load<TextureSettings>(builder + kBuilderSettings); }
void StoreTexture(Address builder, const TextureSettings& settings) { Store(builder + kBuilderSettings, settings); }

void TextureBuilderSetDefaults(Nvn& /*nvn*/, Address builder) {
    StoreTexture(builder, {.target = kTarget2D, .width = 1, .height = 1, .depth = 1, .levels = 1});
}
void TextureBuilderSetTarget(Nvn& /*nvn*/, Address builder, std::int32_t target) {
    TextureSettings settings = LoadTexture(builder);
    settings.target = static_cast<std::uint32_t>(target);
    StoreTexture(builder, settings);
}
void TextureBuilderSetFormat(Nvn& /*nvn*/, Address builder, std::int32_t format) {
    TextureSettings settings = LoadTexture(builder);
    settings.format = static_cast<std::uint32_t>(format);
    StoreTexture(builder, settings);
}
void TextureBuilderSetSize2D(Nvn& /*nvn*/, Address builder, std::int32_t width, std::int32_t height) {
    TextureSettings settings = LoadTexture(builder);
    settings.width = static_cast<std::uint32_t>(width);
    settings.height = static_cast<std::uint32_t>(height);
    settings.depth = 1;
    StoreTexture(builder, settings);
}
void TextureBuilderSetSize1D(Nvn& nvn, Address builder, std::int32_t width) {
    TextureBuilderSetSize2D(nvn, builder, width, 1);
}
void TextureBuilderSetSize3D(Nvn& /*nvn*/, Address builder, std::int32_t width, std::int32_t height,
                             std::int32_t depth) {
    TextureSettings settings = LoadTexture(builder);
    settings.width = static_cast<std::uint32_t>(width);
    settings.height = static_cast<std::uint32_t>(height);
    settings.depth = static_cast<std::uint32_t>(depth);
    StoreTexture(builder, settings);
}
// The layout a texture package lays its texture's data out in: its first byte is the block height
// of level 0, log2 GOBs (docs/notes/nvn-abi.md); Biwa does not read the others.
void TextureBuilderSetPackagedTextureLayout(Nvn& /*nvn*/, Address builder, Address layout) {
    const auto block_height = Load<std::uint8_t>(layout);
    if (block_height > kMaxBlockHeight) {
        Stop(std::format("nvnTextureBuilderSetPackagedTextureLayout: block height {} is not one a GPU uses",
                         block_height));
    }
    TextureSettings settings = LoadTexture(builder);
    settings.packaged_block_height = static_cast<std::uint8_t>(block_height + 1);
    StoreTexture(builder, settings);
}
// nvnTextureBuilderSetWidth, SetHeight and SetDepth: one dimension, the others as they are.
template <std::uint32_t TextureSettings::* kDimension>
void TextureBuilderSetDimension(Nvn& /*nvn*/, Address builder, std::int32_t value) {
    TextureSettings settings = LoadTexture(builder);
    settings.*kDimension = static_cast<std::uint32_t>(value);
    StoreTexture(builder, settings);
}
void TextureBuilderSetSamples(Nvn& /*nvn*/, Address builder, std::int32_t samples) {
    TextureSettings settings = LoadTexture(builder);
    settings.samples = static_cast<std::uint32_t>(samples);
    StoreTexture(builder, settings);
}
// The builder's getters: each setting as the game set it (or SetDefaults left it).
template <std::uint32_t TextureSettings::* kSetting>
std::int32_t TextureBuilderGet(Nvn& /*nvn*/, Address builder) {
    return static_cast<std::int32_t>(LoadTexture(builder).*kSetting);
}
Address TextureBuilderGetMemoryPool(Nvn& /*nvn*/, Address builder) { return LoadTexture(builder).pool; }
std::int64_t TextureBuilderGetMemoryOffset(Nvn& /*nvn*/, Address builder) {
    return static_cast<std::int64_t>(LoadTexture(builder).offset);
}
void TextureBuilderSetLevels(Nvn& /*nvn*/, Address builder, std::int32_t levels) {
    TextureSettings settings = LoadTexture(builder);
    settings.levels = static_cast<std::uint32_t>(levels);
    StoreTexture(builder, settings);
}
void TextureBuilderSetFlags(Nvn& /*nvn*/, Address builder, std::int32_t flags) {
    TextureSettings settings = LoadTexture(builder);
    settings.flags = static_cast<std::uint32_t>(flags);
    StoreTexture(builder, settings);
}
// A texture's own swizzle, which shaders see through a view that sets none (a view's own replaces
// it, as a view's other settings replace the texture's); rendering into it ignores it.
void TextureBuilderSetSwizzle(Nvn& /*nvn*/, Address builder, std::int32_t r, std::int32_t g, std::int32_t b,
                              std::int32_t a) {
    TextureSettings settings = LoadTexture(builder);
    const std::array<std::int32_t, 4> components = {r, g, b, a};
    for (std::size_t i = 0; i < components.size(); ++i) {
        if (components.at(i) < 0 || components.at(i) > kLastSwizzle) {
            Stop(std::format("nvnTextureBuilderSetSwizzle: swizzle {}", components.at(i)));
        }
        settings.swizzle.at(i) = static_cast<std::uint8_t>(components.at(i));
    }
    settings.swizzled = 1;
    StoreTexture(builder, settings);
}
std::array<std::uint8_t, 4> SwizzleOf(const TextureSettings& settings) {
    return settings.swizzled != 0 ? settings.swizzle : kIdentitySwizzle;
}
void StoreSwizzle(const std::array<std::uint8_t, 4>& swizzle, Address r, Address g, Address b, Address a) {
    Store(r, std::int32_t{swizzle[0]});
    Store(g, std::int32_t{swizzle[1]});
    Store(b, std::int32_t{swizzle[2]});
    Store(a, std::int32_t{swizzle[3]});
}
void TextureBuilderGetSwizzle(Nvn& /*nvn*/, Address builder, Address r, Address g, Address b, Address a) {
    StoreSwizzle(SwizzleOf(LoadTexture(builder)), r, g, b, a);
}
// A linear texture's stride: its bytes from row to row.
void TextureBuilderSetStride(Nvn& /*nvn*/, Address builder, std::int64_t stride) {
    if (stride < 0 || stride > std::int64_t{0xFFFFFFFF}) {
        Stop(std::format("nvnTextureBuilderSetStride: stride {}", stride));
    }
    TextureSettings settings = LoadTexture(builder);
    settings.stride = static_cast<std::uint32_t>(stride);
    StoreTexture(builder, settings);
}
std::int64_t TextureBuilderGetStride(Nvn& /*nvn*/, Address builder) { return LoadTexture(builder).stride; }
void TextureBuilderSetStorage(Nvn& /*nvn*/, Address builder, Address pool, std::int64_t offset) {
    TextureSettings settings = LoadTexture(builder);
    settings.pool = pool;
    settings.offset = static_cast<std::uint64_t>(offset);
    StoreTexture(builder, settings);
}

// The NVN formats Biwa knows (docs/notes/nvn-abi.md): the GPU's format, and the texels in a block
// and its bytes.
struct FormatInfo {
    std::uint32_t nvn = 0;
    gpu::Format gpu = gpu::Format::kRgba8Unorm;
    std::uint32_t block = 1;  // texels across, and down unless `block_down` says otherwise
    std::uint32_t bytes = 4;
    std::uint32_t block_down = 0;
};
constexpr auto kFormats = std::to_array<FormatInfo>({
    {.nvn = 1, .gpu = gpu::Format::kR8Unorm, .bytes = 1},                                      // R8
    {.nvn = 2, .gpu = gpu::Format::kR8Snorm, .bytes = 1},                                      // R8SN
    {.nvn = 5, .gpu = gpu::Format::kR16Float, .bytes = 2},                                     // R16F
    {.nvn = 6, .gpu = gpu::Format::kR16Unorm, .bytes = 2},                                     // R16
    {.nvn = 10, .gpu = gpu::Format::kR32Float},                                                // R32F
    {.nvn = 13, .gpu = gpu::Format::kRg8Unorm, .bytes = 2},                                    // RG8
    {.nvn = 14, .gpu = gpu::Format::kRg8Snorm, .bytes = 2},                                    // RG8SN
    {.nvn = 17, .gpu = gpu::Format::kRg16Float},                                               // RG16F
    {.nvn = 18, .gpu = gpu::Format::kRg16Unorm},                                               // RG16
    {.nvn = 22, .gpu = gpu::Format::kRg32Float, .bytes = 8},                                   // RG32F
    {.nvn = 37, .gpu = gpu::Format::kRgba8Unorm},                                              // RGBA8
    {.nvn = 38, .gpu = gpu::Format::kRgba8Snorm},                                              // RGBA8SN
    {.nvn = 41, .gpu = gpu::Format::kRgba16Float, .bytes = 8},                                 // RGBA16F
    {.nvn = 42, .gpu = gpu::Format::kRgba16Unorm, .bytes = 8},                                 // RGBA16
    {.nvn = 46, .gpu = gpu::Format::kRgba32Float, .bytes = 16},                                // RGBA32F
    {.nvn = 53, .gpu = gpu::Format::kDepth24Stencil8},                                         // DEPTH24_STENCIL8
    {.nvn = 56, .gpu = gpu::Format::kRgba8Srgb},                                               // RGBA8_SRGB
    {.nvn = 60, .gpu = gpu::Format::kB5G6R5Unorm, .bytes = 2},                                 // RGB565
    {.nvn = 61, .gpu = gpu::Format::kRgb10A2Unorm},                                            // RGB10A2
    {.nvn = 63, .gpu = gpu::Format::kR11G11B10Float},                                          // R11G11B10F
    {.nvn = 65, .gpu = gpu::Format::kBc1RgbUnorm, .block = 4, .bytes = 8},                     // RGB_DXT1
    {.nvn = 66, .gpu = gpu::Format::kBc1RgbaUnorm, .block = 4, .bytes = 8},                    // RGBA_DXT1
    {.nvn = 67, .gpu = gpu::Format::kBc2Unorm, .block = 4, .bytes = 16},                       // RGBA_DXT3
    {.nvn = 68, .gpu = gpu::Format::kBc3Unorm, .block = 4, .bytes = 16},                       // RGBA_DXT5
    {.nvn = 69, .gpu = gpu::Format::kBc1RgbSrgb, .block = 4, .bytes = 8},                      // RGB_DXT1_SRGB
    {.nvn = 70, .gpu = gpu::Format::kBc1RgbaSrgb, .block = 4, .bytes = 8},                     // RGBA_DXT1_SRGB
    {.nvn = 71, .gpu = gpu::Format::kBc2Srgb, .block = 4, .bytes = 16},                        // RGBA_DXT3_SRGB
    {.nvn = 72, .gpu = gpu::Format::kBc3Srgb, .block = 4, .bytes = 16},                        // RGBA_DXT5_SRGB
    {.nvn = 73, .gpu = gpu::Format::kBc4Unorm, .block = 4, .bytes = 8},                        // RGTC1_UNORM
    {.nvn = 74, .gpu = gpu::Format::kBc4Snorm, .block = 4, .bytes = 8},                        // RGTC1_SNORM
    {.nvn = 75, .gpu = gpu::Format::kBc5Unorm, .block = 4, .bytes = 16},                       // RGTC2_UNORM
    {.nvn = 76, .gpu = gpu::Format::kBc5Snorm, .block = 4, .bytes = 16},                       // RGTC2_SNORM
    {.nvn = 77, .gpu = gpu::Format::kBc7Unorm, .block = 4, .bytes = 16},                       // BPTC_UNORM
    {.nvn = 78, .gpu = gpu::Format::kBc7Srgb, .block = 4, .bytes = 16},                        // BPTC_UNORM_SRGB
    {.nvn = 79, .gpu = gpu::Format::kBc6hSfloat, .block = 4, .bytes = 16},                     // BPTC_SFLOAT
    {.nvn = 80, .gpu = gpu::Format::kBc6hUfloat, .block = 4, .bytes = 16},                     // BPTC_UFLOAT
    {.nvn = 121, .gpu = gpu::Format::kAstcUnorm, .block = 4, .bytes = 16},                     // RGBA_ASTC_4x4
    {.nvn = 122, .gpu = gpu::Format::kAstcUnorm, .block = 5, .bytes = 16, .block_down = 4},    // RGBA_ASTC_5x4
    {.nvn = 123, .gpu = gpu::Format::kAstcUnorm, .block = 5, .bytes = 16},                     // RGBA_ASTC_5x5
    {.nvn = 124, .gpu = gpu::Format::kAstcUnorm, .block = 6, .bytes = 16, .block_down = 5},    // RGBA_ASTC_6x5
    {.nvn = 125, .gpu = gpu::Format::kAstcUnorm, .block = 6, .bytes = 16},                     // RGBA_ASTC_6x6
    {.nvn = 126, .gpu = gpu::Format::kAstcUnorm, .block = 8, .bytes = 16, .block_down = 5},    // RGBA_ASTC_8x5
    {.nvn = 127, .gpu = gpu::Format::kAstcUnorm, .block = 8, .bytes = 16, .block_down = 6},    // RGBA_ASTC_8x6
    {.nvn = 128, .gpu = gpu::Format::kAstcUnorm, .block = 8, .bytes = 16},                     // RGBA_ASTC_8x8
    {.nvn = 129, .gpu = gpu::Format::kAstcUnorm, .block = 10, .bytes = 16, .block_down = 5},   // RGBA_ASTC_10x5
    {.nvn = 130, .gpu = gpu::Format::kAstcUnorm, .block = 10, .bytes = 16, .block_down = 6},   // RGBA_ASTC_10x6
    {.nvn = 131, .gpu = gpu::Format::kAstcUnorm, .block = 10, .bytes = 16, .block_down = 8},   // RGBA_ASTC_10x8
    {.nvn = 132, .gpu = gpu::Format::kAstcUnorm, .block = 10, .bytes = 16},                    // RGBA_ASTC_10x10
    {.nvn = 133, .gpu = gpu::Format::kAstcUnorm, .block = 12, .bytes = 16, .block_down = 10},  // RGBA_ASTC_12x10
    {.nvn = 134, .gpu = gpu::Format::kAstcUnorm, .block = 12, .bytes = 16},                    // RGBA_ASTC_12x12
    {.nvn = 135, .gpu = gpu::Format::kAstcSrgb, .block = 4, .bytes = 16},                      // RGBA_ASTC_4x4_SRGB
    {.nvn = 136, .gpu = gpu::Format::kAstcSrgb, .block = 5, .bytes = 16, .block_down = 4},     // RGBA_ASTC_5x4_SRGB
    {.nvn = 137, .gpu = gpu::Format::kAstcSrgb, .block = 5, .bytes = 16},                      // RGBA_ASTC_5x5_SRGB
    {.nvn = 138, .gpu = gpu::Format::kAstcSrgb, .block = 6, .bytes = 16, .block_down = 5},     // RGBA_ASTC_6x5_SRGB
    {.nvn = 139, .gpu = gpu::Format::kAstcSrgb, .block = 6, .bytes = 16},                      // RGBA_ASTC_6x6_SRGB
    {.nvn = 140, .gpu = gpu::Format::kAstcSrgb, .block = 8, .bytes = 16, .block_down = 5},     // RGBA_ASTC_8x5_SRGB
    {.nvn = 141, .gpu = gpu::Format::kAstcSrgb, .block = 8, .bytes = 16, .block_down = 6},     // RGBA_ASTC_8x6_SRGB
    {.nvn = 142, .gpu = gpu::Format::kAstcSrgb, .block = 8, .bytes = 16},                      // RGBA_ASTC_8x8_SRGB
    {.nvn = 143, .gpu = gpu::Format::kAstcSrgb, .block = 10, .bytes = 16, .block_down = 5},    // RGBA_ASTC_10x5_SRGB
    {.nvn = 144, .gpu = gpu::Format::kAstcSrgb, .block = 10, .bytes = 16, .block_down = 6},    // RGBA_ASTC_10x6_SRGB
    {.nvn = 145, .gpu = gpu::Format::kAstcSrgb, .block = 10, .bytes = 16, .block_down = 8},    // RGBA_ASTC_10x8_SRGB
    {.nvn = 146, .gpu = gpu::Format::kAstcSrgb, .block = 10, .bytes = 16},                     // RGBA_ASTC_10x10_SRGB
    {.nvn = 147, .gpu = gpu::Format::kAstcSrgb, .block = 12, .bytes = 16, .block_down = 10},   // RGBA_ASTC_12x10_SRGB
    {.nvn = 148, .gpu = gpu::Format::kAstcSrgb, .block = 12, .bytes = 16},                     // RGBA_ASTC_12x12_SRGB
});
// An NVN format Biwa knows; stops at any other.
const FormatInfo& FormatOf(std::uint32_t format, std::string_view function) {
    const auto found = std::ranges::find(kFormats, format, &FormatInfo::nvn);
    if (found == kFormats.end()) {
        Stop(std::format("{}: texture format {} is not known yet", function, format));
    }
    return *found;
}
gpu::Format TextureFormat(std::uint32_t format, std::string_view function) { return FormatOf(format, function).gpu; }

// A texture's layers: its depth, but one for a 3D texture, whose depth is its slices.
std::uint32_t LayersOf(const TextureSettings& settings) {
    return settings.target == kTarget3D ? 1U : std::max(settings.depth, 1U);
}

// A multisampled texture's samples a texel (NVN's 2, 4 or 8); 1 for the other targets, which have no
// others whatever nvnTextureBuilderSetSamples says.
std::uint32_t SamplesOf(const TextureSettings& settings, std::string_view function) {
    if (settings.target != kTarget2DMultisample && settings.target != kTarget2DMultisampleArray) {
        return 1;
    }
    const std::uint32_t samples = std::max(settings.samples, 1U);
    if (!std::has_single_bit(samples) || samples > 8) {
        Stop(std::format("{}: a texture of {} samples a texel", function, samples));
    }
    return samples;
}

std::uint64_t AlignUp(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}
// A texture's layout in its pool, block-linear as the GPU reads it (gpu/block_linear.h,
// docs/notes/nvn-abi.md): level 0's block height is the package's, or the one fitted from 16 GOBs.
gpu::BlockLinear BlockLinearOf(const TextureSettings& settings, std::string_view function) {
    const FormatInfo& format = FormatOf(settings.format, function);
    const bool volume = settings.target == kTarget3D;
    if (volume && settings.packaged_block_height != 0) {
        Stop(std::format("{}: packaged 3D textures' layout is not known yet", function));
    }
    if ((settings.flags & kLinearRenderTargetFlag) != 0) {
        Stop(std::format("{}: linear render targets are not drawn to yet", function));
    }
    if ((settings.flags & kLinearFlag) != 0) {
        // Rows of blocks a stride apart: one level of a 2D texture (Biwa's layout holds its size).
        const std::uint64_t row_bytes =
            std::uint64_t{(settings.width + format.block - 1) / format.block} * format.bytes;
        if (settings.target != kTarget2D || std::max(settings.levels, 1U) != 1 || settings.stride < row_bytes ||
            settings.stride % kLinearStrideAlignment != 0) {
            Stop(std::format("{}: a linear texture of target {}, {} levels, {} x {} of format {}, stride {:#x}",
                             function, settings.target, settings.levels, settings.width, settings.height,
                             settings.format, settings.stride));
        }
        return {.width = settings.width,
                .height = settings.height,
                .block = format.block,
                .bytes = format.bytes,
                .block_down = format.block_down};
    }
    // A multisampled texture's samples are laid out as texels: 2 across for 2 a texel, 2 x 2 for 4, 4 x 2
    // for 8.
    const std::uint32_t samples = SamplesOf(settings, function);
    const std::uint32_t across = samples == 8 ? 4 : std::min(samples, 2U);
    const std::uint32_t width = settings.width * across;
    const std::uint32_t height = settings.height * (samples / across);
    const std::uint32_t down = format.block_down != 0 ? format.block_down : format.block;
    const std::uint64_t rows = (height + down - 1) / down;
    return {.width = width,
            .height = height,
            .levels = std::max(settings.levels, 1U),
            .layers = LayersOf(settings),
            .block = format.block,
            .bytes = format.bytes,
            .block_height = settings.packaged_block_height != 0
                                ? static_cast<std::uint8_t>(settings.packaged_block_height - 1)
                                : gpu::FitBlockHeight(kMaxBlockHeight, rows),
            .depth = volume ? std::max(settings.depth, 1U) : 1U,
            .block_depth = volume ? gpu::FitBlockDepth(kMaxBlockDepth, std::max(settings.depth, 1U)) : std::uint8_t{0},
            .block_down = format.block_down};
}
std::uint64_t TextureStorageSize(const TextureSettings& settings, std::string_view function) {
    const gpu::BlockLinear layout = BlockLinearOf(settings, function);
    if ((settings.flags & kLinearFlag) != 0) {
        return AlignUp(
            std::uint64_t{settings.stride} * ((layout.height + gpu::BlockDown(layout) - 1) / gpu::BlockDown(layout)),
            kTextureAlignment);
    }
    return AlignUp(gpu::LayoutOf(layout).size, kTextureAlignment);
}

std::uint64_t TextureBuilderGetStorageSize(Nvn& /*nvn*/, Address builder) {
    return TextureStorageSize(LoadTexture(builder), "nvnTextureBuilderGetStorageSize");
}
std::uint64_t TextureBuilderGetStorageAlignment(Nvn& /*nvn*/, Address /*builder*/) { return kTextureAlignment; }

std::int32_t TextureInitialize(Nvn& nvn, Address texture, Address builder) {
    const Lock lock(StateOf(nvn).mutex);
    BuilderDevice(StateOf(nvn), builder, "nvnTextureInitialize");
    const TextureSettings settings = LoadTexture(builder);
    const std::uint64_t size = TextureStorageSize(settings, "nvnTextureInitialize");
    const MemoryPool& pool = PoolRange(StateOf(nvn), settings.pool, settings.offset, size, "nvnTextureInitialize");
    const gpu::BlockLinear layout = BlockLinearOf(settings, "nvnTextureInitialize");
    const gpu::TextureDesc desc{.width = settings.width,
                                .height = settings.height,
                                .format = TextureFormat(settings.format, "nvnTextureInitialize"),
                                .levels = layout.levels,
                                .layers = layout.layers,
                                .depth = settings.target == kTarget3D ? layout.depth : 0U,
                                .storage = (settings.flags & kImageFlag) != 0,
                                .samples = SamplesOf(settings, "nvnTextureInitialize")};
    // A multisampled texture's texels are only the GPU's: its storage is never read.
    std::shared_ptr<gpu::Texture> made =
        desc.samples != 1
            ? std::make_shared<gpu::Texture>(desc)
            : std::make_shared<gpu::Texture>(
                  desc, gpu::TextureStorage{.pool = pool.gpu,
                                            .offset = settings.offset,
                                            .layout = layout,
                                            .pitch = (settings.flags & kLinearFlag) != 0 ? settings.stride : 0U});
    StateOf(nvn).Add(Kind::kTexture, texture,
                     Texture{.settings = settings, .address = pool.storage + settings.offset, .gpu = std::move(made)});
    return 1;
}
void TextureFinalize(Nvn& nvn, Address texture) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Remove(Kind::kTexture, texture, "nvnTextureFinalize");
}
// ZCull, the GPU's coarse depth culling, which Biwa does not do: a depth texture's ZCull data is a
// page (Biwa's choice: a retail game allocates memory of this size for it, which a size of 0 would
// make an empty allocation of); saving and restoring it record nothing (CommandBufferSaveZCullData).
std::uint64_t TextureGetZCullStorageSize(Nvn& nvn, Address texture) {
    constexpr std::uint64_t kPage = 0x1000;
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Get<Texture>(Kind::kTexture, texture, "nvnTextureGetZCullStorageSize");
    return kPage;
}
std::int32_t TextureGetWidth(Nvn& nvn, Address texture) {
    const Lock lock(StateOf(nvn).mutex);
    return static_cast<std::int32_t>(
        StateOf(nvn).Get<Texture>(Kind::kTexture, texture, "nvnTextureGetWidth").settings.width);
}
std::int32_t TextureGetHeight(Nvn& nvn, Address texture) {
    const Lock lock(StateOf(nvn).mutex);
    return static_cast<std::int32_t>(
        StateOf(nvn).Get<Texture>(Kind::kTexture, texture, "nvnTextureGetHeight").settings.height);
}
std::int32_t TextureGetDepth(Nvn& nvn, Address texture) {
    const Lock lock(StateOf(nvn).mutex);
    return static_cast<std::int32_t>(
        StateOf(nvn).Get<Texture>(Kind::kTexture, texture, "nvnTextureGetDepth").settings.depth);
}
std::int32_t TextureGetTarget(Nvn& nvn, Address texture) {
    const Lock lock(StateOf(nvn).mutex);
    return static_cast<std::int32_t>(
        StateOf(nvn).Get<Texture>(Kind::kTexture, texture, "nvnTextureGetTarget").settings.target);
}
std::int32_t TextureGetFormat(Nvn& nvn, Address texture) {
    const Lock lock(StateOf(nvn).mutex);
    return static_cast<std::int32_t>(
        StateOf(nvn).Get<Texture>(Kind::kTexture, texture, "nvnTextureGetFormat").settings.format);
}
void TextureGetSwizzle(Nvn& nvn, Address texture, Address r, Address g, Address b, Address a) {
    const Lock lock(StateOf(nvn).mutex);
    StoreSwizzle(SwizzleOf(StateOf(nvn).Get<Texture>(Kind::kTexture, texture, "nvnTextureGetSwizzle").settings), r, g,
                 b, a);
}

// ---- Samplers: builder settings are a SamplerSettings at 0x8

static_assert(sizeof(SamplerSettings) <= kSamplerBuilderSize - kBuilderSettings);

SamplerSettings LoadSampler(Address builder) { return Load<SamplerSettings>(builder + kBuilderSettings); }
void StoreSampler(Address builder, const SamplerSettings& settings) { Store(builder + kBuilderSettings, settings); }

// NVN's defaults are not measured yet: these are OpenGL's (docs/notes/nvn-abi.md).
void SamplerBuilderSetDefaults(Nvn& /*nvn*/, Address builder) {
    StoreSampler(builder, SamplerSettings{.min_filter = 4,    // NEAREST_MIPMAP_LINEAR
                                          .mag_filter = 1,    // LINEAR
                                          .wrap = {1, 1, 1},  // REPEAT
                                          .compare_func = 4,  // LEQUAL
                                          .min_lod = -1000,
                                          .max_lod = 1000,
                                          .max_anisotropy = 1});
}
// An NVN enum value Biwa keeps in a byte; every one it names fits.
std::uint8_t SamplerByte(std::int32_t value, std::string_view function) {
    if (value < 0 || value > 0xFF) {
        Stop(std::format("{}: value {} is not an NVN sampler setting", function, value));
    }
    return static_cast<std::uint8_t>(value);
}
void SamplerBuilderSetMinMagFilter(Nvn& /*nvn*/, Address builder, std::int32_t min, std::int32_t mag) {
    constexpr std::string_view kFunction = "nvnSamplerBuilderSetMinMagFilter";
    SamplerSettings settings = LoadSampler(builder);
    settings.min_filter = SamplerByte(min, kFunction);
    settings.mag_filter = SamplerByte(mag, kFunction);
    StoreSampler(builder, settings);
}
void SamplerBuilderGetMinMagFilter(Nvn& /*nvn*/, Address builder, Address min, Address mag) {
    const SamplerSettings settings = LoadSampler(builder);
    Store(min, std::uint32_t{settings.min_filter});
    Store(mag, std::uint32_t{settings.mag_filter});
}
void SamplerBuilderSetWrapMode(Nvn& /*nvn*/, Address builder, std::int32_t s, std::int32_t t, std::int32_t r) {
    constexpr std::string_view kFunction = "nvnSamplerBuilderSetWrapMode";
    SamplerSettings settings = LoadSampler(builder);
    settings.wrap = {SamplerByte(s, kFunction), SamplerByte(t, kFunction), SamplerByte(r, kFunction)};
    StoreSampler(builder, settings);
}
void SamplerBuilderGetWrapMode(Nvn& /*nvn*/, Address builder, Address s, Address t, Address r) {
    const SamplerSettings settings = LoadSampler(builder);
    Store(s, std::uint32_t{settings.wrap[0]});
    Store(t, std::uint32_t{settings.wrap[1]});
    Store(r, std::uint32_t{settings.wrap[2]});
}
void SamplerBuilderSetLodClamp(Nvn& /*nvn*/, Address builder, float min, float max) {
    SamplerSettings settings = LoadSampler(builder);
    settings.min_lod = min;
    settings.max_lod = max;
    StoreSampler(builder, settings);
}
void SamplerBuilderGetLodClamp(Nvn& /*nvn*/, Address builder, Address min, Address max) {
    const SamplerSettings settings = LoadSampler(builder);
    Store(min, settings.min_lod);
    Store(max, settings.max_lod);
}
void SamplerBuilderSetCompare(Nvn& /*nvn*/, Address builder, std::int32_t mode, std::int32_t func) {
    constexpr std::string_view kFunction = "nvnSamplerBuilderSetCompare";
    SamplerSettings settings = LoadSampler(builder);
    settings.compare_mode = SamplerByte(mode, kFunction);
    settings.compare_func = SamplerByte(func, kFunction);
    StoreSampler(builder, settings);
}
void SamplerBuilderGetCompare(Nvn& /*nvn*/, Address builder, Address mode, Address func) {
    const SamplerSettings settings = LoadSampler(builder);
    Store(mode, std::uint32_t{settings.compare_mode});
    Store(func, std::uint32_t{settings.compare_func});
}
// The border colour as four floats, ints or uints: Biwa keeps the bits the game gave.
void SamplerBuilderSetBorderColor(Nvn& /*nvn*/, Address builder, Address color) {
    SamplerSettings settings = LoadSampler(builder);
    settings.border_color = Load<std::array<std::uint32_t, 4>>(color);
    StoreSampler(builder, settings);
}
void SamplerBuilderGetBorderColor(Nvn& /*nvn*/, Address builder, Address color) {
    Store(color, LoadSampler(builder).border_color);
}
template <float SamplerSettings::* kSetting>
void SamplerBuilderSetFloat(Nvn& /*nvn*/, Address builder, float value) {
    SamplerSettings settings = LoadSampler(builder);
    settings.*kSetting = value;
    StoreSampler(builder, settings);
}
template <float SamplerSettings::* kSetting>
float SamplerBuilderGetFloat(Nvn& /*nvn*/, Address builder) {
    return LoadSampler(builder).*kSetting;
}
void SamplerBuilderSetReductionFilter(Nvn& /*nvn*/, Address builder, std::int32_t reduction) {
    SamplerSettings settings = LoadSampler(builder);
    settings.reduction = SamplerByte(reduction, "nvnSamplerBuilderSetReductionFilter");
    StoreSampler(builder, settings);
}
std::int32_t SamplerBuilderGetReductionFilter(Nvn& /*nvn*/, Address builder) { return LoadSampler(builder).reduction; }
std::int32_t SamplerInitialize(Nvn& nvn, Address sampler, Address builder) {
    const Lock lock(StateOf(nvn).mutex);
    BuilderDevice(StateOf(nvn), builder, "nvnSamplerInitialize");
    StateOf(nvn).Add(Kind::kSampler, sampler, Sampler{.settings = LoadSampler(builder)});
    return 1;
}
void SamplerFinalize(Nvn& nvn, Address sampler) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Remove(Kind::kSampler, sampler, "nvnSamplerFinalize");
}

// ---- Texture views (NVNtextureView, 0x10 bytes as a retail game allocates it; Biwa's layout): a
// ViewSettings, which records which of its settings are set. A getter answers whether its setting
// is set, and fills it in only then.

enum ViewSet : std::uint8_t {
    kViewLevels = 1,
    kViewLayers = 2,
    kViewFormat = 4,
    kViewSwizzle = 8,
    kViewDepthStencilMode = 16,
    kViewTarget = 32,
};
struct ViewSettings {
    std::uint8_t set = 0;  // ViewSet bits
    std::uint8_t base_level = 0;
    std::uint8_t levels = 0;
    std::uint8_t depth_stencil_mode = 0;
    std::uint16_t base_layer = 0;
    std::uint16_t layers = 0;
    std::uint16_t format = 0;
    std::uint8_t target = 0;
    std::uint8_t unused = 0;
    std::array<std::uint8_t, 4> swizzle{};  // NVNtextureSwizzle for R, G, B, A
};
static_assert(sizeof(ViewSettings) == 0x10);

ViewSettings LoadView(Address view) { return Load<ViewSettings>(view); }
bool ViewHas(Address view, ViewSet set) { return (LoadView(view).set & set) != 0; }
// A setting in its field's width; stops at one the field cannot hold.
template <class T>
T ViewField(std::int32_t value, std::string_view function) {
    if (value < 0 || value > std::numeric_limits<T>::max()) {
        Stop(std::format("{}: value {} is not one Biwa keeps in a view", function, value));
    }
    return static_cast<T>(value);
}
template <class F>
void UpdateView(Address view, ViewSet set, F&& change) {
    ViewSettings settings = LoadView(view);
    change(settings);
    settings.set = static_cast<std::uint8_t>(settings.set | set);
    Store(view, settings);
}

void TextureViewSetDefaults(Nvn& /*nvn*/, Address view) { Store(view, ViewSettings{}); }
void TextureViewSetLevels(Nvn& /*nvn*/, Address view, std::int32_t base, std::int32_t count) {
    constexpr std::string_view kFunction = "nvnTextureViewSetLevels";
    UpdateView(view, kViewLevels, [&](ViewSettings& settings) {
        settings.base_level = ViewField<std::uint8_t>(base, kFunction);
        settings.levels = ViewField<std::uint8_t>(count, kFunction);
    });
}
void TextureViewSetLayers(Nvn& /*nvn*/, Address view, std::int32_t base, std::int32_t count) {
    constexpr std::string_view kFunction = "nvnTextureViewSetLayers";
    UpdateView(view, kViewLayers, [&](ViewSettings& settings) {
        settings.base_layer = ViewField<std::uint16_t>(base, kFunction);
        settings.layers = ViewField<std::uint16_t>(count, kFunction);
    });
}
void TextureViewSetFormat(Nvn& /*nvn*/, Address view, std::int32_t format) {
    UpdateView(view, kViewFormat, [&](ViewSettings& settings) {
        settings.format = ViewField<std::uint16_t>(format, "nvnTextureViewSetFormat");
    });
}
void TextureViewSetSwizzle(Nvn& /*nvn*/, Address view, std::int32_t r, std::int32_t g, std::int32_t b, std::int32_t a) {
    constexpr std::string_view kFunction = "nvnTextureViewSetSwizzle";
    UpdateView(view, kViewSwizzle, [&](ViewSettings& settings) {
        settings.swizzle = {ViewField<std::uint8_t>(r, kFunction), ViewField<std::uint8_t>(g, kFunction),
                            ViewField<std::uint8_t>(b, kFunction), ViewField<std::uint8_t>(a, kFunction)};
    });
}
void TextureViewSetDepthStencilMode(Nvn& /*nvn*/, Address view, std::int32_t mode) {
    UpdateView(view, kViewDepthStencilMode, [&](ViewSettings& settings) {
        settings.depth_stencil_mode = ViewField<std::uint8_t>(mode, "nvnTextureViewSetDepthStencilMode");
    });
}
void TextureViewSetTarget(Nvn& /*nvn*/, Address view, std::int32_t target) {
    UpdateView(view, kViewTarget, [&](ViewSettings& settings) {
        settings.target = ViewField<std::uint8_t>(target, "nvnTextureViewSetTarget");
    });
}
std::int32_t TextureViewGetLevels(Nvn& /*nvn*/, Address view, Address base, Address count) {
    const ViewSettings settings = LoadView(view);
    if ((settings.set & kViewLevels) == 0) {
        return 0;
    }
    Store(base, std::int32_t{settings.base_level});
    Store(count, std::int32_t{settings.levels});
    return 1;
}
std::int32_t TextureViewGetLayers(Nvn& /*nvn*/, Address view, Address base, Address count) {
    const ViewSettings settings = LoadView(view);
    if ((settings.set & kViewLayers) == 0) {
        return 0;
    }
    Store(base, std::int32_t{settings.base_layer});
    Store(count, std::int32_t{settings.layers});
    return 1;
}
std::int32_t TextureViewGetFormat(Nvn& /*nvn*/, Address view, Address format) {
    const ViewSettings settings = LoadView(view);
    if ((settings.set & kViewFormat) == 0) {
        return 0;
    }
    Store(format, std::int32_t{settings.format});
    return 1;
}
std::int32_t TextureViewGetSwizzle(Nvn& /*nvn*/, Address view, Address r, Address g, Address b, Address a) {
    const ViewSettings settings = LoadView(view);
    if ((settings.set & kViewSwizzle) == 0) {
        return 0;
    }
    StoreSwizzle(settings.swizzle, r, g, b, a);
    return 1;
}
std::int32_t TextureViewGetDepthStencilMode(Nvn& /*nvn*/, Address view, Address mode) {
    const ViewSettings settings = LoadView(view);
    if ((settings.set & kViewDepthStencilMode) == 0) {
        return 0;
    }
    Store(mode, std::int32_t{settings.depth_stencil_mode});
    return 1;
}
std::int32_t TextureViewGetTarget(Nvn& /*nvn*/, Address view, Address target) {
    const ViewSettings settings = LoadView(view);
    if ((settings.set & kViewTarget) == 0) {
        return 0;
    }
    Store(target, std::int32_t{settings.target});
    return 1;
}
// Whether two views select the same: the same settings set, each to the same value.
std::int32_t TextureViewCompare(Nvn& /*nvn*/, Address view, Address other) {
    const ViewSettings a = LoadView(view);
    const ViewSettings b = LoadView(other);
    const auto same = [&](ViewSet bit, bool equal) { return (a.set & bit) == 0 || equal; };
    return a.set == b.set && same(kViewLevels, a.base_level == b.base_level && a.levels == b.levels) &&
                   same(kViewLayers, a.base_layer == b.base_layer && a.layers == b.layers) &&
                   same(kViewFormat, a.format == b.format) && same(kViewSwizzle, a.swizzle == b.swizzle) &&
                   same(kViewDepthStencilMode, a.depth_stencil_mode == b.depth_stencil_mode) &&
                   same(kViewTarget, a.target == b.target)
               ? 1
               : 0;
}
// What a view sets, for stops: "levels 0+1, format 37, ...".
std::string DescribeView(Address view) {
    const ViewSettings settings = LoadView(view);
    std::string text;
    const auto add = [&](std::string part) { text += (text.empty() ? "" : ", ") + std::move(part); };
    if ((settings.set & kViewLevels) != 0) {
        add(std::format("levels {}+{}", settings.base_level, settings.levels));
    }
    if ((settings.set & kViewLayers) != 0) {
        add(std::format("layers {}+{}", settings.base_layer, settings.layers));
    }
    if ((settings.set & kViewFormat) != 0) {
        add(std::format("format {}", settings.format));
    }
    if ((settings.set & kViewSwizzle) != 0) {
        add(std::format("swizzle {} {} {} {}", settings.swizzle[0], settings.swizzle[1], settings.swizzle[2],
                        settings.swizzle[3]));
    }
    if ((settings.set & kViewDepthStencilMode) != 0) {
        add(std::format("depth-stencil mode {}", settings.depth_stencil_mode));
    }
    if ((settings.set & kViewTarget) != 0) {
        add(std::format("target {}", settings.target));
    }
    return text;
}
// A view's swizzle: its own, or the identity.
std::array<std::uint8_t, 4> ViewSwizzle(Address view) {
    return view != 0 && ViewHas(view, kViewSwizzle) ? LoadView(view).swizzle : kIdentitySwizzle;
}
// Stops unless the view selects the whole texture: none, or one whose every setting is the
// texture's own (as the SDK's graphics library fills them in): all its levels and layers, its
// format, its target; any swizzle and depth-stencil mode.
void RequireWholeTexture(const TextureSettings& texture, Address view, std::string_view function) {
    if (view == 0) {
        return;
    }
    const ViewSettings settings = LoadView(view);
    const auto has = [&](ViewSet bit) { return (settings.set & bit) != 0; };
    const bool whole =
        (!has(kViewLevels) || (settings.base_level == 0 && settings.levels == std::max(texture.levels, 1U))) &&
        (!has(kViewLayers) || (settings.base_layer == 0 && settings.layers == LayersOf(texture))) &&
        (!has(kViewFormat) || settings.format == texture.format) &&
        (!has(kViewTarget) || settings.target == texture.target);
    if (!whole) {
        Stop(std::format("{}: texture views that select part of a texture are not handled yet ({})", function,
                         DescribeView(view)));
    }
}

// ---- Texture and sampler pools: descriptors in a memory pool, registered by ID

constexpr std::uint64_t kDescriptorSize = 32;

std::int32_t DescriptorPoolInitialize(Nvn& nvn, Kind kind, Address pool, Address memory_pool, std::int64_t offset,
                                      std::int32_t count, std::string_view function) {
    const Lock lock(StateOf(nvn).mutex);
    const MemoryPool& memory = PoolRange(StateOf(nvn), memory_pool, static_cast<std::uint64_t>(offset),
                                         static_cast<std::uint64_t>(count) * kDescriptorSize, function);
    StateOf(nvn).Add(kind, pool,
                     DescriptorPool{.address = memory.storage + static_cast<std::uint64_t>(offset),
                                    .count = static_cast<std::uint32_t>(count)});
    return 1;
}
std::int32_t TexturePoolInitialize(Nvn& nvn, Address pool, Address memory_pool, std::int64_t offset,
                                   std::int32_t count) {
    return DescriptorPoolInitialize(nvn, Kind::kTexturePool, pool, memory_pool, offset, count,
                                    "nvnTexturePoolInitialize");
}
std::int32_t SamplerPoolInitialize(Nvn& nvn, Address pool, Address memory_pool, std::int64_t offset,
                                   std::int32_t count) {
    return DescriptorPoolInitialize(nvn, Kind::kSamplerPool, pool, memory_pool, offset, count,
                                    "nvnSamplerPoolInitialize");
}
void TexturePoolFinalize(Nvn& nvn, Address pool) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Remove(Kind::kTexturePool, pool, "nvnTexturePoolFinalize");
}
void SamplerPoolFinalize(Nvn& nvn, Address pool) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Remove(Kind::kSamplerPool, pool, "nvnSamplerPoolFinalize");
}

void Register(State& state, Kind kind, Address pool, std::int32_t id, Kind object_kind, const Descriptor& descriptor,
              std::string_view function) {
    const Address object = descriptor.object;
    DescriptorPool& descriptors = state.Get<DescriptorPool>(kind, pool, function);
    if (id < 0 || static_cast<std::uint32_t>(id) >= descriptors.count) {
        Stop(std::format("{}: ID {} of a pool of {} descriptors", function, id, descriptors.count));
    }
    if (object_kind == Kind::kTexture) {
        state.Get<Texture>(object_kind, object, function);
    } else {
        state.Get<Sampler>(object_kind, object, function);
    }
    descriptors.registered[static_cast<std::uint32_t>(id)] = descriptor;
}
// What a shader sees of a texture through a view (none: all of it, as its target): its levels and
// layers, its target as a view type, its swizzle (the view's, else the texture's own). Stops at targets Biwa does not
// sample yet and at views that see a texture's texels in another format.
gpu::ViewDesc ViewDescOf(const TextureSettings& texture, Address view, std::string_view function) {
    const ViewSettings settings = view != 0 ? LoadView(view) : ViewSettings{};
    const auto has = [&](ViewSet bit) { return (settings.set & bit) != 0; };
    const std::uint32_t levels = std::max(texture.levels, 1U);
    const std::uint32_t layers = LayersOf(texture);
    const std::uint32_t target = has(kViewTarget) ? settings.target : texture.target;
    if ((target == kTarget3D) != (texture.target == kTarget3D)) {
        Stop(std::format("{}: a texture of target {} seen as target {}", function, texture.target, target));
    }
    if (has(kViewFormat) && settings.format != texture.format) {
        Stop(std::format("{}: a view of a texture in format {} as format {}", function, texture.format,
                         settings.format));
    }
    gpu::ViewDesc desc{.base_level = has(kViewLevels) ? settings.base_level : 0U,
                       .levels = has(kViewLevels) ? settings.levels : levels,
                       .base_layer = has(kViewLayers) ? settings.base_layer : 0U,
                       .layers = has(kViewLayers) ? settings.layers : layers};
    switch (target) {
        case kTarget2D:
            desc.type = gpu::ViewType::k2D;
            break;
        case kTarget2DArray:
            desc.type = gpu::ViewType::k2DArray;
            break;
        case kTarget3D:
            desc.type = gpu::ViewType::k3D;
            break;
        case kTargetCubemap:
            desc.type = gpu::ViewType::kCube;
            break;
        case kTargetCubemapArray:
            desc.type = gpu::ViewType::kCubeArray;
            break;
        default:
            Stop(std::format("{}: textures seen as target {} are not sampled yet", function, target));
    }
    // A view's levels and layers past the texture's end: the texture's own, as NVN's descriptors
    // clamp to its last level (games ask for a 7-level texture's levels 1+7).
    if (desc.base_level < levels) {
        desc.levels = std::min(desc.levels, levels - desc.base_level);
    }
    if (desc.base_layer < layers) {
        desc.layers = std::min(desc.layers, layers - desc.base_layer);
    }
    if (desc.base_level + desc.levels > levels || desc.levels == 0 || desc.base_layer + desc.layers > layers ||
        desc.layers == 0) {
        Stop(std::format("{}: a view of levels {}+{}, layers {}+{} of a texture of {} levels and {} layers", function,
                         desc.base_level, desc.levels, desc.base_layer, desc.layers, levels, layers));
    }
    // A depth-stencil texture's view sees its depth (NVN_TEXTURE_DEPTH_STENCIL_MODE_DEPTH, 0) or its
    // stencil (STENCIL, 1).
    if (has(kViewDepthStencilMode) && settings.depth_stencil_mode != 0) {
        constexpr std::uint32_t kDepth24Stencil8 = 53;
        if (settings.depth_stencil_mode != 1 || texture.format != kDepth24Stencil8) {
            Stop(std::format("{}: depth-stencil mode {} of a texture in format {}", function,
                             settings.depth_stencil_mode, texture.format));
        }
        desc.stencil = true;
    }
    const std::array<std::uint8_t, 4> swizzle = has(kViewSwizzle) ? settings.swizzle : SwizzleOf(texture);
    for (std::size_t i = 0; i < swizzle.size(); ++i) {
        if (swizzle.at(i) > kLastSwizzle) {
            Stop(std::format("{}: texture swizzle {}", function, swizzle.at(i)));
        }
        desc.swizzle.at(i) = static_cast<gpu::Swizzle>(swizzle.at(i));  // NVN's order, from ZERO
    }
    return desc;
}

// A sampler's settings as the GPU samples with them (NVNminFilter, NVNmagFilter, NVNwrapMode,
// NVNcompareMode and NVNcompareFunc). Stops at what Biwa does not sample with yet: reduction, the
// wrap modes GL's clamp and the mirrored clamps but MIRROR_CLAMP_TO_EDGE.
gpu::SamplerDesc SamplerDescOf(const SamplerSettings& settings, std::string_view function) {
    constexpr std::uint8_t kCompareRToTexture = 1;  // NVN_COMPARE_MODE_COMPARE_R_TO_TEXTURE
    constexpr std::uint8_t kCompareNever = 1;       // NVN_COMPARE_FUNC_NEVER .. ALWAYS (8): Vulkan's + 1
    constexpr std::uint8_t kCompareAlways = 8;
    if (settings.reduction != 0) {
        Stop(std::format("{}: samplers reducing (mode {}) are not handled yet", function, settings.reduction));
    }
    if (settings.compare_mode > kCompareRToTexture ||
        (settings.compare_mode == kCompareRToTexture &&
         (settings.compare_func < kCompareNever || settings.compare_func > kCompareAlways))) {
        Stop(std::format("{}: compare mode {} with function {}", function, settings.compare_mode,
                         settings.compare_func));
    }
    if (settings.min_filter > 5 || settings.mag_filter > 1) {
        Stop(std::format("{}: filters {} and {}", function, settings.min_filter, settings.mag_filter));
    }
    gpu::SamplerDesc desc{.min = settings.min_filter % 2 == 0 ? gpu::Filter::kNearest : gpu::Filter::kLinear,
                          .mag = settings.mag_filter == 0 ? gpu::Filter::kNearest : gpu::Filter::kLinear,
                          .min_lod = settings.min_lod,
                          .max_lod = settings.max_lod,
                          .lod_bias = settings.lod_bias,
                          .anisotropy = std::max(settings.max_anisotropy, 1.0F)};
    if (settings.min_filter >= 2) {  // NEAREST_MIPMAP_NEAREST … LINEAR_MIPMAP_LINEAR
        desc.mip = settings.min_filter >= 4 ? gpu::Filter::kLinear : gpu::Filter::kNearest;
    }
    for (std::size_t i = 0; i < 3; ++i) {
        switch (settings.wrap.at(i)) {
            case 1:  // REPEAT
                desc.wrap.at(i) = gpu::Wrap::kRepeat;
                break;
            case 3:  // MIRROR_CLAMP_TO_EDGE
                desc.wrap.at(i) = gpu::Wrap::kMirrorClampToEdge;
                break;
            case 5:  // CLAMP_TO_BORDER
                desc.wrap.at(i) = gpu::Wrap::kClampToBorder;
                break;
            case 6:  // MIRRORED_REPEAT
                desc.wrap.at(i) = gpu::Wrap::kMirroredRepeat;
                break;
            case 7:  // CLAMP_TO_EDGE
                desc.wrap.at(i) = gpu::Wrap::kClampToEdge;
                break;
            default:
                Stop(std::format("{}: wrap mode {} is not handled yet", function, settings.wrap.at(i)));
        }
    }
    for (std::size_t i = 0; i < 4; ++i) {
        desc.border.at(i) = std::bit_cast<float>(settings.border_color.at(i));
    }
    if (settings.compare_mode == kCompareRToTexture) {
        desc.compare = static_cast<gpu::CompareOp>(settings.compare_func - kCompareNever);
    }
    return desc;
}

// Textures and images are registered by ID alike, each a texture as a view sees it: an ID names
// one descriptor, which a game registers as a texture and binds as an image too (a retail game
// does), as long as its texture was made with NVN_TEXTURE_FLAGS_IMAGE.
void RegisterTexture(Nvn& nvn, Address pool, std::int32_t id, Address texture, Address view,
                     std::string_view function) {
    const Lock lock(StateOf(nvn).mutex);
    const Texture& registered = StateOf(nvn).Get<Texture>(Kind::kTexture, texture, function);
    Register(StateOf(nvn), Kind::kTexturePool, pool, id, Kind::kTexture,
             Descriptor{.object = texture,
                        .texture = registered.gpu,
                        .view = ViewDescOf(registered.settings, view, function),
                        .image = (registered.settings.flags & kImageFlag) != 0},
             function);
}
void TexturePoolRegisterImage(Nvn& nvn, Address pool, std::int32_t id, Address texture, Address view) {
    constexpr std::string_view kFunction = "nvnTexturePoolRegisterImage";
    {
        const Lock lock(StateOf(nvn).mutex);
        if ((StateOf(nvn).Get<Texture>(Kind::kTexture, texture, kFunction).settings.flags & kImageFlag) == 0) {
            Stop(std::format("{}: a texture made without NVN_TEXTURE_FLAGS_IMAGE", kFunction));
        }
    }
    RegisterTexture(nvn, pool, id, texture, view, kFunction);
}
void TexturePoolRegisterTexture(Nvn& nvn, Address pool, std::int32_t id, Address texture, Address view) {
    RegisterTexture(nvn, pool, id, texture, view, "nvnTexturePoolRegisterTexture");
}
void SamplerPoolRegisterSampler(Nvn& nvn, Address pool, std::int32_t id, Address sampler) {
    constexpr std::string_view kFunction = "nvnSamplerPoolRegisterSampler";
    const Lock lock(StateOf(nvn).mutex);
    const Sampler& registered = StateOf(nvn).Get<Sampler>(Kind::kSampler, sampler, kFunction);
    Register(StateOf(nvn), Kind::kSamplerPool, pool, id, Kind::kSampler,
             Descriptor{.object = sampler, .sampler = SamplerDescOf(registered.settings, kFunction)}, kFunction);
}

// ---- Windows: builder settings at 0x8 texture count, 0x10 the array of NVNtexture pointers, 0x18
// the native window (vi's), 0x20 the present interval. Biwa draws a window itself, headless for
// now: presenting makes a texture the GPU's last frame, and signals the display's vsync event.

constexpr std::int32_t kMostWindowTextures = 8;

void WindowBuilderSetTextures(Nvn& /*nvn*/, Address builder, std::int32_t count, Address textures) {
    Store(builder + 0x8, count);
    Store(builder + 0x10, textures);
}
void WindowBuilderSetNativeWindow(Nvn& /*nvn*/, Address builder, Address native) { Store(builder + 0x18, native); }
void WindowSetPresentInterval(Nvn& nvn, Address window, std::int32_t interval) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Get<Window>(Kind::kWindow, window, "nvnWindowSetPresentInterval").present_interval = interval;
}
std::int32_t WindowGetPresentInterval(Nvn& nvn, Address window) {
    const Lock lock(StateOf(nvn).mutex);
    return StateOf(nvn).Get<Window>(Kind::kWindow, window, "nvnWindowGetPresentInterval").present_interval;
}
void WindowBuilderSetPresentInterval(Nvn& /*nvn*/, Address builder, std::int32_t interval) {
    Store(builder + 0x20, interval);
}
void WindowBuilderSetDefaults(Nvn& nvn, Address builder) {
    BuilderSetDefaults<kBuilderSize>(nvn, builder);
    Store(builder + 0x20, std::int32_t{1});  // every vsync
}

std::int32_t WindowInitialize(Nvn& nvn, Address window, Address builder) {
    constexpr std::string_view kFunction = "nvnWindowInitialize";
    const Lock lock(StateOf(nvn).mutex);
    Window settings{.native_window = Load<Address>(builder + 0x18),
                    .device = BuilderDevice(StateOf(nvn), builder, kFunction),
                    .present_interval = Load<std::int32_t>(builder + 0x20)};
    const auto count = Load<std::int32_t>(builder + 0x8);
    if (count < 1 || count > kMostWindowTextures) {
        Stop(std::format("{}: a window of {} textures", kFunction, count));
    }
    const auto array = Load<Address>(builder + 0x10);
    for (std::int32_t i = 0; i < count; ++i) {
        const auto texture = Load<Address>(array + (8 * static_cast<std::uint64_t>(i)));
        settings.presented.push_back(StateOf(nvn).Get<Texture>(Kind::kTexture, texture, kFunction).gpu);
        settings.textures.push_back(texture);
    }
    StateOf(nvn).Add(Kind::kWindow, window, std::move(settings));
    return 1;
}
void WindowFinalize(Nvn& nvn, Address window) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Remove(Kind::kWindow, window, "nvnWindowFinalize");
}

// NVNwindowAcquireTextureResult: SUCCESS = 0 (pending confirmation).
constexpr std::int32_t kAcquired = 0;

// The window's textures in turn. The sync is signalled once the texture is free, which is when
// what the device runs now is done: the texture's last presentation among it. The call returns once
// the last presentation is shown (State::vsync), which paces the game at the console's rate whatever
// the host display's. It waits here, as the console does, and not in presenting: a game may take
// the time spent here for its spare time and all the rest for work, and present every second vsync
// when that is too much. For the same reason a frame begins a vsync later here when the host
// display's queue has filled (DisplayQueue), rather than each waiting for the display further on.
std::int32_t WindowAcquireTexture(Nvn& nvn, Address window, Address sync, Address index) {
    constexpr std::string_view kFunction = "nvnWindowAcquireTexture";
    State& state = StateOf(nvn);
    const auto sleep_until = [&](std::chrono::steady_clock::time_point shown) {
        if (const auto now = std::chrono::steady_clock::now(); shown > now) {
            std::this_thread::sleep_until(shown);  // without the lock: other threads go on
            const auto woke = std::chrono::steady_clock::now();
            state.vsync_sleep_ns += Waited::Ns(woke - now);
            if (CallTimes::Get().on()) {
                CallTimes::Wait({.timed = Waited::Ns(shown - now), .late = Waited::Ns(woke - shown), .times = 1});
            }
        }
    };
    std::chrono::steady_clock::time_point shown;
    Submissions* submissions = nullptr;
    {
        const Lock lock(state.mutex);
        shown = state.vsync;
        submissions = state.submissions.get();
    }
    sleep_until(shown);
    if (submissions != nullptr && submissions->TakeDisplayFilled()) {
        {
            const Lock lock(state.mutex);
            state.vsync = std::max(state.vsync, std::chrono::steady_clock::now()) + kVsyncPeriod;
            shown = state.vsync;
        }
        ++state.display_filled;
        sleep_until(shown);
    }
    const Lock lock(state.mutex);
    Window& acquired = state.Get<Window>(Kind::kWindow, window, kFunction);
    Sync& available = state.Get<Sync>(Kind::kSync, sync, kFunction);
    Store(index, static_cast<std::int32_t>(acquired.next));
    acquired.next = (acquired.next + 1) % acquired.presented.size();
    available = {.fenced = true, .submission = state.submissions ? state.submissions->last() : 0};
    return kAcquired;
}

// The device runs one queue in order: what a sync waits for is done before anything submitted
// after this, so the GPU has nothing to wait for.
void QueueWaitSync(Nvn& nvn, Address queue, Address sync) {
    constexpr std::string_view kFunction = "nvnQueueWaitSync";
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Get<Queue>(Kind::kQueue, queue, kFunction);
    if (!StateOf(nvn).Get<Sync>(Kind::kSync, sync, kFunction).fenced) {
        Stop(std::format("{}: the sync was never fenced, so nothing would signal it", kFunction));
    }
}

// The texture is shown at the window's next vsync on the host's clock (NextVsync), for which the
// next nvnWindowAcquireTexture waits; this returns at once (a swapchain in FIFO mode may wait for the
// host's display, but on the device's thread). The display's vsync event is signalled at every vsync, presented at or
// not (Kernel::StartVsync).
void QueuePresentTexture(Nvn& nvn, Address queue, Address window, std::int32_t index) {
    constexpr std::string_view kFunction = "nvnQueuePresentTexture";
    const auto called = std::chrono::steady_clock::now();
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    Queue& presenting = state.Get<Queue>(Kind::kQueue, queue, kFunction);
    const Window& presented_to = state.Get<Window>(Kind::kWindow, window, kFunction);
    if (index < 0 || static_cast<std::size_t>(index) >= presented_to.presented.size()) {
        Stop(std::format("{}: texture {} of a window of {}", kFunction, index, presented_to.presented.size()));
    }
    const bool lower_left = state.Get<Device>(Kind::kDevice, presented_to.device, kFunction).window_origin == 0;
    state.Gpu(kFunction);
    presenting.submitted = NumberOf(state.submissions->Present(
        presented_to.presented[static_cast<std::size_t>(index)],
        lower_left ? gpu::Device::Origin::kLowerLeft : gpu::Device::Origin::kUpperLeft, state.crop, kFunction));
    const auto now = std::chrono::steady_clock::now();
    const auto due = state.vsync + (std::max(presented_to.present_interval, 0) * kVsyncPeriod);
    state.vsync = NextVsync(state.vsync, now, presented_to.present_interval);
    state.frame_times.Shown(std::max(state.vsync, now));  // at the vsync, or late
    if (CallTimes::Get().on()) {
        const gpu::Device::HostTimes times = state.submissions->host_times();
        CallTimes::Taken calls = CallTimes::Get().Take();
        // From the end of the last presentation to this one's, as the calls are.
        const bool first = state.presented == std::chrono::steady_clock::time_point{};
        const auto took = first ? std::chrono::steady_clock::duration::zero() : now - state.presented;
        const auto late = first || presented_to.present_interval <= 0
                              ? std::chrono::steady_clock::duration::zero()
                              : std::max(now - due, std::chrono::steady_clock::duration::zero());
        state.presented = now;
        state.frame_parts.Add(took, now - called, calls, std::this_thread::get_id());
        if (state.slow_frames.Tells(now, took, late)) {
            std::fputs(SlowFrame(took, late, now - called, state.host_times, times, std::move(calls),
                                 std::this_thread::get_id())
                           .c_str(),
                       stderr);
        }
        state.host_times = times;
    }
    ++state.presents_by_interval.at(static_cast<std::size_t>(std::clamp(presented_to.present_interval, 0, 3)));
}

// ---- Programs: the game's shaders, translated (docs/design/07-shaders.md), or Biwa's own for its
// test programs (docs/notes/nvn-abi.md)

std::int32_t ProgramInitialize(Nvn& nvn, Address program, Address device) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Get<Device>(Kind::kDevice, device, "nvnProgramInitialize");
    StateOf(nvn).Add(Kind::kProgram, program, Program{.device = device});
    return 1;
}
void ProgramFinalize(Nvn& nvn, Address program) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Remove(Kind::kProgram, program, "nvnProgramFinalize");
}

// The control data of one of Biwa's shaders, where NVNshaderData's control points: "BIWASHDR", the
// stage, the shader.
struct ShaderControl {
    std::array<char, 8> magic{};
    std::uint32_t stage = 0;
    std::uint32_t shader = 0;
};
constexpr std::array<char, 8> kShaderMagic = {'B', 'I', 'W', 'A', 'S', 'H', 'D', 'R'};
constexpr std::uint64_t kShaderDataSize = 16;     // NVNshaderData: the code's GPU address, the control's address
constexpr std::uint64_t kShaderDataExtSize = 24;  // NVNshaderDataExt: an NVNshaderData, then 8 bytes Biwa skips
// A game's compiled shader in GPU memory is laid out as biwa::shader::StageCode says; bits 10-13 of
// its program header's first word are the stage.

std::string StageName(std::uint32_t type) {
    switch (type) {
        case 1:
            return "vertex";
        case 2:
            return "tessellation control";
        case 3:
            return "tessellation evaluation";
        case 4:
            return "geometry";
        case 5:
            return "fragment";
        default:
            return std::format("stage type {}", type);
    }
}

// A game's shader stage, as its control data places it (docs/notes/nvn-shader-control.md): the
// program header at 0x30 of the data, the code after it, and the compiler's constants, which the
// stage reads as constant buffer 1.
constexpr std::uint32_t kControlMagic = 0x9876'1234;
constexpr std::uint64_t kControlConstantsBegin = 0x700;
constexpr std::uint64_t kControlConstantsEnd = 0x704;
constexpr std::uint64_t kControlHeaderOffset = 0x708;  // a compute stage's: where its code starts
constexpr std::uint64_t kControlWorkgroup = 0x748;     // a compute stage's: its workgroups' size, 3 words
constexpr std::uint32_t kComputeDataMagic = 0x1234'5679;

struct GameStage {
    shader::StageCode code;
    State::PoolOffset data;  // where the code is
    std::uint32_t constants_offset = 0;
    std::uint32_t constants_size = 0;
};

GameStage ReadGameStage(State& state, Address data, Address control, std::string_view function) {
    if (const auto magic = Load<std::uint32_t>(control); magic != kControlMagic) {
        Stop(std::format("{}: control data starting {:#010x} is not one Biwa knows", function, magic));
    }
    // A compute stage: its data starts 0x12345679, it has no program header, its code starts where
    // 0x708 says, and its workgroups' size is at 0x748, 0x74c and 0x750 (docs/notes/nvn-shader-control.md).
    const State::PoolOffset first = state.PoolAt(data, sizeof(std::uint32_t), function);
    std::uint32_t word = 0;
    std::memcpy(&word, first.pool->storage().subspan(first.offset).data(), sizeof word);
    if (word == kComputeDataMagic) {
        const auto code = Load<std::uint32_t>(control + kControlHeaderOffset);
        const auto begin = Load<std::uint32_t>(control + kControlConstantsBegin);
        const auto end = Load<std::uint32_t>(control + kControlConstantsEnd);
        const std::array<std::uint32_t, 3> workgroup = {Load<std::uint32_t>(control + kControlWorkgroup),
                                                        Load<std::uint32_t>(control + kControlWorkgroup + 4),
                                                        Load<std::uint32_t>(control + kControlWorkgroup + 8)};
        if (code % 32 != 0 || begin < code || end < begin || std::ranges::find(workgroup, 0U) != workgroup.end()) {
            Stop(
                std::format("{}: a compute stage's code at {:#x}, constants from {:#x} to {:#x}, workgroups of {} x {} "
                            "x {}",
                            function, code, begin, end, workgroup[0], workgroup[1], workgroup[2]));
        }
        const State::PoolOffset at = state.PoolAt(data, end, function);
        return {.code = {.stage = shader::Stage::kCompute,
                         .bytes = at.pool->storage().subspan(at.offset, end),
                         .code_offset = code,
                         .workgroup = workgroup,
                         .constants = at.pool->storage().subspan(at.offset + begin, end - begin),
                         .extent = end},
                .data = at,
                .constants_offset = begin,
                .constants_size = end - begin};
    }
    if (const auto header = Load<std::uint32_t>(control + kControlHeaderOffset);
        header != shader::kProgramHeaderOffset) {
        Stop(std::format("{}: a program header at {:#x} of the shader's data, not {:#x}", function, header,
                         shader::kProgramHeaderOffset));
    }
    const auto begin = Load<std::uint32_t>(control + kControlConstantsBegin);
    const auto end = Load<std::uint32_t>(control + kControlConstantsEnd);
    if (end < begin || begin < shader::kCodeOffset) {
        Stop(
            std::format("{}: the compiler's constants from {:#x} to {:#x} of the shader's data", function, begin, end));
    }
    const State::PoolOffset code = state.PoolAt(data, end, function);
    constexpr std::uint32_t kStageShift = 10;
    constexpr std::uint32_t kStageMask = 0xF;
    constexpr std::uint32_t kVertexType = 1;
    constexpr std::uint32_t kFragmentType = 5;
    const std::uint32_t type = (Load<std::uint32_t>(data + shader::kProgramHeaderOffset) >> kStageShift) & kStageMask;
    if (type != kVertexType && type != kFragmentType) {
        Stop(std::format("{}: {} shaders are not translated yet", function, StageName(type)));
    }
    return {.code = {.stage = type == kVertexType ? shader::Stage::kVertex : shader::Stage::kFragment,
                     .bytes = code.pool->storage().subspan(code.offset),
                     .constants = code.pool->storage().subspan(code.offset + begin, end - begin),
                     .extent = end},
            .data = code,
            .constants_offset = begin,
            .constants_size = end - begin};
}

// The constant buffer a stage's uniform buffer 0 is, the others following it.
constexpr std::uint32_t kFirstUniformBuffer = 3;

// The index a shader's storage buffer is bound at: NVN's driver keeps a stage's 16 bytes apart from
// the stage's base (shader::StorageBufferBase).
std::uint32_t StorageBufferIndex(shader::Stage stage, std::uint32_t offset) {
    return (offset - shader::StorageBufferBase(stage)) / shader::kStorageBufferStride;
}
gpu::Stage GpuStage(shader::Stage stage) {
    switch (stage) {
        case shader::Stage::kFragment:
            return gpu::Stage::kFragment;
        case shader::Stage::kCompute:
            return gpu::Stage::kCompute;
        case shader::Stage::kVertex:
            break;
    }
    return gpu::Stage::kVertex;
}

// The index a shader's bound texture is bound at: NVN's driver keeps a stage's bound texture
// handles 8 bytes apart from 0x20 of its constant buffer (docs/notes/nvn-abi.md).
constexpr std::uint32_t kFirstTextureHandle = 0x20;
constexpr std::uint32_t kTextureHandleStride = 8;
std::uint32_t BoundTextureIndex(std::uint32_t offset, std::string_view function) {
    constexpr std::uint32_t kFirst = kFirstTextureHandle;
    constexpr std::uint32_t kStride = kTextureHandleStride;
    if (offset < kFirst || (offset - kFirst) % kStride != 0 || (offset - kFirst) / kStride >= 32) {
        Stop(std::format("{}: a shader samples a bound texture whose handle is at {:#x}, where NVN binds none",
                         function, offset));
    }
    return (offset - kFirst) / kStride;
}
// The index a shader's bound image is bound at: NVN keeps a stage's bound image handles 8 bytes
// apart from 0x120 of the handles' constant buffer (docs/notes/nvn-abi.md).
constexpr std::uint32_t kFirstImageHandle = 0x120;
std::uint32_t BoundImageIndex(std::uint32_t offset, std::string_view function) {
    constexpr std::uint32_t kStride = 8;
    if (offset < kFirstImageHandle || (offset - kFirstImageHandle) % kStride != 0 ||
        (offset - kFirstImageHandle) / kStride >= gpu::kImagesPerStage) {
        Stop(std::format("{}: a shader uses a bound image whose handle is at {:#x}, where NVN binds none", function,
                         offset));
    }
    return (offset - kFirstImageHandle) / kStride;
}
gpu::ViewType ViewTypeOf(shader::TextureType type) {
    switch (type) {
        case shader::TextureType::k2DArray:
            return gpu::ViewType::k2DArray;
        case shader::TextureType::k3D:
            return gpu::ViewType::k3D;
        case shader::TextureType::kCube:
            return gpu::ViewType::kCube;
        case shader::TextureType::kCubeArray:
            return gpu::ViewType::kCubeArray;
        case shader::TextureType::k2D:
            break;
    }
    return gpu::ViewType::k2D;
}

// How a game program is translated again for a variant (gpu::ProgramVariant): from copies of its
// stages' code and constants (the fragment stage reads what the vertex stage writes), with each
// location's type as the draw's attributes give it and each stage's textures that are sampled as
// unsigned integers (bound texture i's handle at 0x20 + 8 i), and the fragment stage's alpha test,
// through the translation cache if there is one.
gpu::Program::Retranslate Retranslation(const std::vector<shader::StageCode>& codes, shader::DepthMode depth,
                                        const shader::FloatControls& floats,
                                        std::shared_ptr<shader::TranslationCache> cache) {
    struct Saved {
        std::vector<shader::StageCode> codes;
        std::vector<std::vector<std::byte>> bytes;
        std::vector<std::vector<std::byte>> constants;
        shader::DepthMode depth;
        shader::FloatControls floats;
        std::shared_ptr<shader::TranslationCache> cache;
    };
    auto saved = std::make_shared<Saved>(Saved{
        .codes = codes, .bytes = {}, .constants = {}, .depth = depth, .floats = floats, .cache = std::move(cache)});
    saved->bytes.reserve(codes.size());
    saved->constants.reserve(codes.size());
    for (shader::StageCode& code : saved->codes) {
        const std::span<const std::byte> own =
            code.extent == 0 ? code.bytes : code.bytes.first(std::min(code.extent, code.bytes.size()));
        saved->bytes.emplace_back(own.begin(), own.end());
        saved->constants.emplace_back(code.constants.begin(), code.constants.end());
        code.bytes = saved->bytes.back();
        code.constants = saved->constants.back();
    }
    return [saved](const gpu::ProgramVariant& variant) -> Result<std::vector<std::vector<std::uint32_t>>> {
        std::vector<shader::StageCode> codes = saved->codes;
        for (std::size_t i = 0; i < codes.size() && i < variant.integer_textures.size(); ++i) {
            codes[i].integer_textures.clear();
            for (const std::uint32_t index : variant.integer_textures.at(i)) {
                codes[i].integer_textures.push_back(kFirstTextureHandle + (kTextureHandleStride * index));
            }
        }
        const bool graphics = codes.front().stage == shader::Stage::kVertex;
        if (graphics && variant.alpha_test) {
            // Both have NVN's functions, in its order.
            codes.back().alpha_test = {.function = static_cast<shader::AlphaFunction>(variant.alpha_test->compare),
                                       .reference = std::bit_cast<float>(variant.alpha_test->reference)};
        }
        const gpu::InputKinds& kinds = variant.inputs;
        for (std::size_t i = 0; graphics && i < kinds.size(); ++i) {
            switch (kinds.at(i)) {
                case gpu::InputKind::kFloat:
                    codes.front().inputs.at(i) = shader::InputType::kFloat;
                    break;
                case gpu::InputKind::kSignedInt:
                    codes.front().inputs.at(i) = shader::InputType::kSignedInt;
                    break;
                case gpu::InputKind::kUnsignedInt:
                    codes.front().inputs.at(i) = shader::InputType::kUnsignedInt;
                    break;
                case gpu::InputKind::kNone:
                    codes.front().inputs.at(i) = shader::InputType::kNone;
                    break;
            }
        }
        Result<std::vector<shader::Translated>> program =
            shader::TranslateProgramCached(saved->cache.get(), codes, saved->depth, saved->floats);
        if (!program) {
            return std::unexpected(std::move(program).error());
        }
        std::vector<std::vector<std::uint32_t>> spirv;
        for (shader::Translated& stage : *program) {
            spirv.push_back(std::move(stage.spirv));
        }
        return spirv;
    };
}

// The game's own shaders, translated: a vertex and a fragment stage. A stage reads its compiler's
// constants as constant buffer 1; the other constant buffers are the game's uniform buffers, whose
// slots are not known yet, so a stage reading one stops. Every generic attribute the vertex stage
// reads is a float one, translated again for draws whose attributes are integers.
std::shared_ptr<gpu::Program> GameProgram(State& state, Address device, std::int32_t count, Address stages,
                                          std::uint64_t stride, std::string_view function) {
    std::vector<GameStage> game;
    std::vector<shader::StageCode> codes;
    for (std::int32_t i = 0; i < count; ++i) {
        const Address stage = stages + (stride * static_cast<std::uint64_t>(i));
        game.push_back(ReadGameStage(state, Load<Address>(stage), Load<Address>(stage + 8), function));
    }
    std::ranges::sort(game, {}, [](const GameStage& stage) { return stage.code.stage; });
    const bool compute = game.size() == 1 && game[0].code.stage == shader::Stage::kCompute;
    if (!compute && (game.size() != 2 || game[0].code.stage != shader::Stage::kVertex ||
                     game[1].code.stage != shader::Stage::kFragment)) {
        Stop(std::format("{}: a program needs a vertex and a fragment shader, or a compute shader", function));
    }
    for (GameStage& stage : game) {
        if (stage.code.stage == shader::Stage::kVertex) {
            stage.code.inputs.fill(shader::InputType::kFloat);
        }
        codes.push_back(stage.code);
    }
    constexpr std::uint32_t kNearIsZero = 1;
    const shader::DepthMode depth = state.Get<Device>(Kind::kDevice, device, function).depth_mode == kNearIsZero
                                        ? shader::DepthMode::kNearIsZero
                                        : shader::DepthMode::kNearIsMinusW;
    // Translated for the device's float controls, or none without one (it would never run).
    shader::FloatControls floats;
    if (const gpu::Device* made = state.GpuIfAny(); made != nullptr) {
        const gpu::FloatControls& controls = made->float_controls();
        floats = {.denorm_flush_32 = controls.denorm_flush_32,
                  .denorm_preserve_32 = controls.denorm_preserve_32,
                  .signed_zero_inf_nan_32 = controls.signed_zero_inf_nan_32,
                  .separate_denorms = controls.separate_denorms,
                  .separate_rounding = controls.separate_rounding};
    }
    Result<std::vector<shader::Translated>> program =
        shader::TranslateProgramCached(state.shader_cache.get(), codes, depth, floats);
    if (!program) {
        Stop(std::format("{}: {}", function, program.error().message()));
    }
    std::vector<gpu::TranslatedStage> translated(game.size());
    for (std::size_t i = 0; i < game.size(); ++i) {
        shader::Translated& stage = (*program)[i];
        const GameStage& source = game[i];
        gpu::TranslatedStage& out = translated.at(i);
        const shader::Stage which = source.code.stage;
        const std::string_view name = which == shader::Stage::kVertex     ? "vertex"
                                      : which == shader::Stage::kFragment ? "fragment"
                                                                          : "compute";
        // A compute stage's uniform buffers past its constant buffers are read as storage buffers.
        for (const shader::StorageBuffer& buffer : stage.storage_buffers) {
            out.storage.push_back({.index = buffer.uniform ? (buffer.offset - shader::kComputeUniformBufferBase) /
                                                                 shader::kStorageBufferStride
                                                           : StorageBufferIndex(which, buffer.offset),
                                   .binding = buffer.binding,
                                   .written = buffer.written,
                                   .uniform = buffer.uniform});
        }
        for (const shader::Image& image : stage.images) {
            out.images.push_back({.index = BoundImageIndex(image.offset, function),
                                  .binding = image.binding,
                                  .type = ViewTypeOf(image.type),
                                  .written = image.written});
        }
        // A texture whose handle is an image's is the image bound there, as a game's shader queries
        // an image's size through its handle.
        for (const shader::Texture& texture : stage.textures) {
            const bool image = texture.offset >= kFirstImageHandle;
            out.textures.push_back({.index = image ? BoundImageIndex(texture.offset, function)
                                                   : BoundTextureIndex(texture.offset, function),
                                    .binding = texture.binding,
                                    .type = ViewTypeOf(texture.type),
                                    .image = image,
                                    .depth = texture.depth});
        }
        for (const shader::ConstantBuffer& buffer : stage.constant_buffers) {
            if (buffer.index == 0) {  // the driver's: the stage's storage buffers' addresses and sizes
                out.constants.push_back({.binding = buffer.binding,
                                         .pool = state.DriverPool(GpuStage(which)),
                                         .offset = 0,
                                         .size = kDriverConstantsSize});
                continue;
            }
            // Constant buffers from 3 are the uniform buffers bound at the stage's indices from 0;
            // 2 holds the handles of its bound textures and images, which no shader reads as data
            // (docs/notes/nvn-abi.md).
            if (buffer.index >= kFirstUniformBuffer) {
                const std::uint32_t index = buffer.index - kFirstUniformBuffer;
                if (index >= gpu::kUniformBuffersPerStage) {
                    Stop(std::format("{}: the {} shader reads constant buffer {}, past the uniform buffers", function,
                                     name, buffer.index));
                }
                out.uniforms.push_back({.index = index, .binding = buffer.binding});
                continue;
            }
            if (buffer.index != 1) {
                Stop(std::format("{}: the {} shader reads constant buffer {}, its bound handles, as data", function,
                                 name, buffer.index));
            }
            if (source.constants_size == 0) {
                Stop(std::format("{}: the {} shader reads its compiler's constants, and has none", function, name));
            }
            out.constants.push_back({.binding = buffer.binding,
                                     .pool = source.data.pool,
                                     .offset = source.data.offset + source.constants_offset,
                                     .size = source.constants_size});
        }
        out.spirv = std::move(stage.spirv);
        out.inputs = std::move(stage.inputs);
    }
    if (compute) {
        return std::make_shared<gpu::Program>(std::move(translated[0]),
                                              Retranslation(codes, depth, floats, state.shader_cache));
    }
    return std::make_shared<gpu::Program>(std::move(translated[0]), std::move(translated[1]),
                                          Retranslation(codes, depth, floats, state.shader_cache));
}

// nvnProgramSetShaders and SetShadersExt: `count` stages, each `stride` bytes.
std::int32_t SetShaders(Nvn& nvn, Address program, std::int32_t count, Address stages, std::uint64_t stride,
                        std::string_view function) {
    const Lock lock(StateOf(nvn).mutex);
    Program& entry = StateOf(nvn).Get<Program>(Kind::kProgram, program, function);
    if (count < 0) {
        Stop(std::format("{}: {} stages", function, count));
    }
    const auto control_of = [&](std::int32_t i) {
        return Load<ShaderControl>(Load<Address>(stages + (stride * static_cast<std::uint64_t>(i)) + 8));
    };
    for (std::int32_t i = 0; i < count; ++i) {
        if (control_of(i).magic != kShaderMagic) {
            entry.gpu = GameProgram(StateOf(nvn), entry.device, count, stages, stride, function);
            if (gpu::Device* const device = StateOf(nvn).GpuIfAny(); device != nullptr) {
                device->MakeAhead(*entry.gpu);
            }
            return 1;
        }
    }
    std::optional<gpu::Shader> vertex;
    std::optional<gpu::Shader> fragment;
    for (std::int32_t i = 0; i < count; ++i) {
        const ShaderControl control = control_of(i);
        const auto shader = static_cast<gpu::Shader>(control.shader);
        const std::optional<gpu::Stage> stage =
            control.shader <= std::numeric_limits<std::uint8_t>::max() ? gpu::StageOf(shader) : std::nullopt;
        if (!stage || static_cast<std::uint32_t>(*stage) != control.stage) {
            Stop(std::format("{}: Biwa has no shader {} for stage {}", function, control.shader, control.stage));
        }
        (*stage == gpu::Stage::kVertex ? vertex : fragment) = shader;
    }
    if (!vertex || !fragment) {
        Stop(std::format("{}: a program needs a vertex and a fragment shader", function));
    }
    entry.gpu = std::make_shared<gpu::Program>(*vertex, *fragment);
    return 1;
}
std::int32_t ProgramSetShaders(Nvn& nvn, Address program, std::int32_t count, Address stages) {
    return SetShaders(nvn, program, count, stages, kShaderDataSize, "nvnProgramSetShaders");
}
std::int32_t ProgramSetShadersExt(Nvn& nvn, Address program, std::int32_t count, Address stages) {
    return SetShaders(nvn, program, count, stages, kShaderDataExtSize, "nvnProgramSetShadersExt");
}

// ---- Command buffers

std::int32_t CommandBufferInitialize(Nvn& nvn, Address buffer, Address device) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Get<Device>(Kind::kDevice, device, "nvnCommandBufferInitialize");
    StateOf(nvn).Add(Kind::kCommandBuffer, buffer, CommandBuffer{});
    return 1;
}
void CommandBufferFinalize(Nvn& nvn, Address buffer) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Remove(Kind::kCommandBuffer, buffer, "nvnCommandBufferFinalize");
}
void CommandBufferAddCommandMemory(Nvn& nvn, Address buffer, Address pool, std::int64_t offset, std::uint64_t size) {
    const Lock lock(StateOf(nvn).mutex);
    PoolRange(StateOf(nvn), pool, static_cast<std::uint64_t>(offset), size, "nvnCommandBufferAddCommandMemory");
    StateOf(nvn).Get<CommandBuffer>(Kind::kCommandBuffer, buffer, "nvnCommandBufferAddCommandMemory").command_memory +=
        size;
}
void CommandBufferAddControlMemory(Nvn& nvn, Address buffer, Address /*memory*/, std::uint64_t size) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Get<CommandBuffer>(Kind::kCommandBuffer, buffer, "nvnCommandBufferAddControlMemory").control_memory +=
        size;
}
void CommandBufferSetMemoryCallback(Nvn& nvn, Address buffer, Address callback) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn).Get<CommandBuffer>(Kind::kCommandBuffer, buffer, "nvnCommandBufferSetMemoryCallback").memory_callback =
        callback;
}
void CommandBufferSetMemoryCallbackData(Nvn& nvn, Address buffer, Address data) {
    const Lock lock(StateOf(nvn).mutex);
    StateOf(nvn)
        .Get<CommandBuffer>(Kind::kCommandBuffer, buffer, "nvnCommandBufferSetMemoryCallbackData")
        .memory_callback_data = data;
}
Address CommandBufferGetMemoryCallback(Nvn& nvn, Address buffer) {
    const Lock lock(StateOf(nvn).mutex);
    return StateOf(nvn)
        .Get<CommandBuffer>(Kind::kCommandBuffer, buffer, "nvnCommandBufferGetMemoryCallback")
        .memory_callback;
}
Address CommandBufferGetMemoryCallbackData(Nvn& nvn, Address buffer) {
    const Lock lock(StateOf(nvn).mutex);
    return StateOf(nvn)
        .Get<CommandBuffer>(Kind::kCommandBuffer, buffer, "nvnCommandBufferGetMemoryCallbackData")
        .memory_callback_data;
}
void CommandBufferBeginRecording(Nvn& nvn, Address buffer) {
    const Lock lock(StateOf(nvn).mutex);
    CommandBuffer& commands =
        StateOf(nvn).Get<CommandBuffer>(Kind::kCommandBuffer, buffer, "nvnCommandBufferBeginRecording");
    if (commands.recording) {
        Stop("nvnCommandBufferBeginRecording: the command buffer is recording already");
    }
    commands.recording = true;  // with no commands: EndRecording took the last ones
}
std::uint64_t CommandBufferEndRecording(Nvn& nvn, Address buffer) {
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    CommandBuffer& commands = state.Get<CommandBuffer>(Kind::kCommandBuffer, buffer, "nvnCommandBufferEndRecording");
    if (!commands.recording) {
        Stop("nvnCommandBufferEndRecording: the command buffer is not recording");
    }
    commands.recording = false;
    const std::uint64_t handle = state.next_handle++;
    state.lists.emplace(handle, std::make_shared<const gpu::CommandList>(std::move(commands.commands)));
    commands.commands = {};
    commands.handles.push_back(handle);
    return handle;
}

// A list the game is done with. Its command buffer's finalisation may have freed it already; the
// GPU keeps what it still runs.
void DeviceFinalizeCommandHandle(Nvn& nvn, Address device, std::uint64_t handle) {
    constexpr std::string_view kFunction = "nvnDeviceFinalizeCommandHandle";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    state.Get<Device>(Kind::kDevice, device, kFunction);
    if (handle == 0 || handle >= state.next_handle) {
        Stop(std::format("{}: {:#x} is not a handle a command buffer gave", kFunction, handle));
    }
    state.lists.erase(handle);
}

// The list `buffer` records (Stop when it is not recording); under the state's lock.
gpu::CommandList& Recording(State& state, Address buffer, std::string_view function) {
    CommandBuffer& commands = state.Get<CommandBuffer>(Kind::kCommandBuffer, buffer, function);
    if (!commands.recording) {
        Stop(std::format("{}: the command buffer is not recording", function));
    }
    return commands.commands;
}

// Recording resolves what a call names to the objects it is (NVNtexture to its gpu::Texture, a GPU
// address to its pool, a command handle to its list) and copies what the caller's memory holds, so
// the list depends on neither once the call returns.

void CommandBufferSetRenderTargets(Nvn& nvn, Address buffer, std::int32_t count, Address colors, Address color_views,
                                   Address depth, Address depth_view) {
    constexpr std::string_view kFunction = "nvnCommandBufferSetRenderTargets";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    if (count < 0 || count > kColorTargets) {
        Stop(std::format("{}: {} colour targets", kFunction, count));
    }
    gpu::SetRenderTargets targets;
    if (depth != 0) {
        const Texture& target = state.Get<Texture>(Kind::kTexture, depth, kFunction);
        if (target.gpu->desc().format != gpu::Format::kDepth24Stencil8) {
            Stop(std::format("{}: a depth target in format {}, not a depth-stencil one", kFunction,
                             target.settings.format));
        }
        RequireWholeTexture(target.settings, depth_view, kFunction);
        targets.depth_stencil = target.gpu;
    } else if (depth_view != 0) {
        Stop(std::format("{}: a depth target's view with no depth target", kFunction));
    }
    for (std::int32_t i = 0; i < count; ++i) {
        const auto texture = Load<Address>(colors + (8 * static_cast<std::uint64_t>(i)));
        if (texture == 0) {
            Stop(std::format("{}: colour target {} is none, which is not handled yet", kFunction, i));
        }
        const Texture& target = state.Get<Texture>(Kind::kTexture, texture, kFunction);
        if (color_views != 0) {
            const auto view = Load<Address>(color_views + (8 * static_cast<std::uint64_t>(i)));
            RequireWholeTexture(target.settings, view, kFunction);
            if (ViewSwizzle(view) != kIdentitySwizzle) {
                Stop(std::format("{}: render targets with a swizzle are not handled yet ({})", kFunction,
                                 DescribeView(view)));
            }
        }
        targets.colors.push_back(target.gpu);
    }
    list.commands.emplace_back(std::move(targets));
}
void CommandBufferClearColor(Nvn& nvn, Address buffer, std::int32_t index, Address color, std::int32_t mask) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, "nvnCommandBufferClearColor")
        .commands.emplace_back(gpu::ClearColor{.index = static_cast<std::uint32_t>(index),
                                               .color = Load<std::array<float, 4>>(color),
                                               .mask = static_cast<std::uint32_t>(mask)});
}
void CommandBufferClearDepthStencil(Nvn& nvn, Address buffer, float depth, std::int32_t write_depth,
                                    std::int32_t stencil, std::int32_t stencil_mask) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, "nvnCommandBufferClearDepthStencil")
        .commands.emplace_back(gpu::ClearDepthStencil{.depth = depth,
                                                      .write_depth = write_depth != 0,
                                                      .stencil = static_cast<std::uint32_t>(stencil),
                                                      .stencil_mask = static_cast<std::uint32_t>(stencil_mask)});
}
void CommandBufferUpdateUniformBuffer(Nvn& nvn, Address buffer, Address uniforms, std::uint64_t size,
                                      std::int64_t offset, std::uint64_t data_size, Address data) {
    constexpr std::string_view kFunction = "nvnCommandBufferUpdateUniformBuffer";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    const auto start = static_cast<std::uint64_t>(offset);
    if (offset < 0 || start > size || data_size > size - start) {
        Stop(std::format("{}: {:#x} bytes at {:#x} of a uniform buffer of {:#x} bytes", kFunction, data_size, start,
                         size));
    }
    State::PoolOffset target = state.PoolAt(uniforms + start, data_size, kFunction);
    gpu::UpdateBuffer update{.pool = std::move(target.pool), .offset = target.offset};
    update.data.resize(data_size);
    std::memcpy(update.data.data(), sem_host(data), data_size);
    list.commands.emplace_back(std::move(update));
}
// Memory for shaders' spills: checked, then not kept, as Biwa's shaders spill into their own.
void CommandBufferSetShaderScratchMemory(Nvn& nvn, Address buffer, Address pool, std::int64_t offset,
                                         std::uint64_t size) {
    constexpr std::string_view kFunction = "nvnCommandBufferSetShaderScratchMemory";
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, kFunction);
    if (offset < 0) {
        Stop(std::format("{}: offset {}", kFunction, offset));
    }
    PoolRange(StateOf(nvn), pool, static_cast<std::uint64_t>(offset), size, kFunction);
}
template <Kind kKind, std::uint64_t CommandBuffer::* kBound, const char* kName>
void CommandBufferSetPool(Nvn& nvn, Address buffer, Address pool) {
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    Recording(state, buffer, kName);
    state.Get<DescriptorPool>(kKind, pool, kName);
    state.Get<CommandBuffer>(Kind::kCommandBuffer, buffer, kName).*kBound = pool;
    (kKind == Kind::kTexturePool ? state.last_texture_pool : state.last_sampler_pool) = pool;
}
// The pool a command buffer's handles name descriptors of: the one it set, else, as the pools are
// the queue's state when the commands run, the one set last by any command buffer, if it is the
// only pool of its kind (a game records commands that bind textures into command buffers it calls
// from others, which set the pools).
const DescriptorPool& PoolOf(State& state, Kind kind, Address set, std::string_view function) {
    if (set != 0) {
        return state.Get<DescriptorPool>(kind, set, function);
    }
    const bool textures = kind == Kind::kTexturePool;
    const std::string_view what = textures ? "texture" : "sampler";
    const std::uint64_t last = textures ? state.last_texture_pool : state.last_sampler_pool;
    if (last == 0) {
        Stop(std::format("{}: a handle with no {} pool set", function, what));
    }
    if (const std::size_t live = (textures ? state.texture_pools : state.sampler_pools).live(); live != 1) {
        Stop(std::format("{}: a handle with no {} pool set in its command buffer, of {} {} pools", function, what, live,
                         what));
    }
    return state.Get<DescriptorPool>(kind, last, function);
}
// A counter's report: 16 bytes, its value and a timestamp, written when the GPU reaches it. Biwa
// reports 0 for both until it counts them (docs/notes/nvn-abi.md).
void CommandBufferReportCounter(Nvn& nvn, Address buffer, std::int32_t counter, Address address) {
    constexpr std::string_view kFunction = "nvnCommandBufferReportCounter";
    constexpr std::int32_t kTimestamp = 0;
    constexpr std::int32_t kSamplesPassed = 1;
    constexpr std::uint64_t kReportSize = 16;
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    if (counter != kTimestamp && counter != kSamplesPassed) {
        Stop(std::format("{}: counter {} is not handled yet", kFunction, counter));
    }
    State::PoolOffset target = state.PoolAt(address, kReportSize, kFunction);
    list.commands.emplace_back(gpu::UpdateBuffer{
        .pool = std::move(target.pool), .offset = target.offset, .data = std::vector<std::byte>(kReportSize)});
}
void CommandBufferBindProgram(Nvn& nvn, Address buffer, Address program, std::int32_t /*stages*/) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindProgram";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    const Program& bound = state.Get<Program>(Kind::kProgram, program, kFunction);
    if (!bound.gpu) {
        Stop(std::format("{}: the program has no shaders", kFunction));
    }
    list.commands.emplace_back(gpu::BindProgram{.program = bound.gpu});
}

// NVNshaderStage: VERTEX = 0, FRAGMENT = 1, COMPUTE = 5; Biwa translates no other stage yet
// (docs/notes/nvn-abi.md).
gpu::Stage StageOf(std::int32_t stage, std::string_view function) {
    constexpr std::int32_t kVertex = 0;
    constexpr std::int32_t kFragment = 1;
    constexpr std::int32_t kCompute = 5;
    switch (stage) {
        case kVertex:
            return gpu::Stage::kVertex;
        case kFragment:
            return gpu::Stage::kFragment;
        case kCompute:
            return gpu::Stage::kCompute;
        default:
            Stop(std::format("{}: shader stage {} is not handled yet", function, stage));
    }
}

// A buffer's entry in a stage's driver constant buffer at `offset`: its address, its size, 0.
gpu::UpdateBuffer DriverEntry(State& state, gpu::Stage stage, std::uint64_t offset, std::uint64_t address,
                              std::uint64_t size, std::string_view function) {
    gpu::UpdateBuffer entry{.pool = state.DriverPool(stage),
                            .offset = offset,
                            .data = std::vector<std::byte>(shader::kStorageBufferStride)};
    const auto entry_size = static_cast<std::uint32_t>(size);
    if (entry_size != size) {
        Stop(std::format("{}: a buffer of {:#x} bytes", function, size));
    }
    std::memcpy(entry.data.data(), &address, sizeof address);
    std::memcpy(entry.data.data() + sizeof address, &entry_size, sizeof entry_size);
    return entry;
}

void CommandBufferBindUniformBuffer(Nvn& nvn, Address buffer, std::int32_t stage, std::int32_t index, Address address,
                                    std::uint64_t size) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindUniformBuffer";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    const gpu::Stage which = StageOf(stage, kFunction);
    if (index < 0 || static_cast<std::uint32_t>(index) >= gpu::kUniformBuffersPerStage) {
        Stop(std::format("{}: uniform buffer {} of {}", kFunction, index, gpu::kUniformBuffersPerStage));
    }
    State::PoolOffset uniforms = state.PoolAt(address, size, kFunction);
    if (which == gpu::Stage::kCompute) {  // and its address and size where the driver keeps them
        list.commands.emplace_back(DriverEntry(
            state, which,
            shader::kComputeUniformBufferBase + (shader::kStorageBufferStride * static_cast<std::uint64_t>(index)),
            address, size, kFunction));
    }
    list.commands.emplace_back(gpu::BindUniformBuffer{.stage = which,
                                                      .index = static_cast<std::uint32_t>(index),
                                                      .pool = std::move(uniforms.pool),
                                                      .offset = uniforms.offset,
                                                      .size = size});
}

void CommandBufferSetViewport(Nvn& nvn, Address buffer, std::int32_t x, std::int32_t y, std::int32_t width,
                              std::int32_t height) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, "nvnCommandBufferSetViewport")
        .commands.emplace_back(gpu::SetViewport{.x = x, .y = y, .width = width, .height = height});
}
void CommandBufferSetScissor(Nvn& nvn, Address buffer, std::int32_t x, std::int32_t y, std::int32_t width,
                             std::int32_t height) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, "nvnCommandBufferSetScissor")
        .commands.emplace_back(gpu::SetScissor{.x = x, .y = y, .width = width, .height = height});
}

// NVNdrawPrimitive (the SDK's): LINES 1, LINE_STRIP 3, TRIANGLES 4, TRIANGLE_STRIP 5, TRIANGLE_FAN 6
// are drawn; POINTS 0, LINE_LOOP 2, quads, polygons, adjacency and patches are not yet.
gpu::Primitive PrimitiveOf(std::int32_t mode, std::string_view function) {
    switch (mode) {
        case 1:
            return gpu::Primitive::kLines;
        case 3:
            return gpu::Primitive::kLineStrip;
        case 4:
            return gpu::Primitive::kTriangles;
        case 5:
            return gpu::Primitive::kTriangleStrip;
        case 6:
            return gpu::Primitive::kTriangleFan;
        default:
            Stop(std::format("{}: draw primitive {} is not handled yet", function, mode));
    }
}

void DrawArrays(Nvn& nvn, Address buffer, std::int32_t mode, std::int32_t first, std::int32_t count,
                std::int32_t base_instance, std::int32_t instances, std::string_view function) {
    const Lock lock(StateOf(nvn).mutex);
    gpu::CommandList& list = Recording(StateOf(nvn), buffer, function);
    const gpu::Primitive primitive = PrimitiveOf(mode, function);
    if (first < 0 || count < 0 || base_instance < 0 || instances < 0) {
        Stop(std::format("{}: {} vertices from {}, {} instances from {}", function, count, first, instances,
                         base_instance));
    }
    list.commands.emplace_back(gpu::Draw{.primitive = primitive,
                                         .first = static_cast<std::uint32_t>(first),
                                         .count = static_cast<std::uint32_t>(count),
                                         .instances = static_cast<std::uint32_t>(instances),
                                         .first_instance = static_cast<std::uint32_t>(base_instance)});
}
void CommandBufferDrawArrays(Nvn& nvn, Address buffer, std::int32_t mode, std::int32_t first, std::int32_t count) {
    DrawArrays(nvn, buffer, mode, first, count, 0, 1, "nvnCommandBufferDrawArrays");
}
void CommandBufferDrawArraysInstanced(Nvn& nvn, Address buffer, std::int32_t mode, std::int32_t first,
                                      std::int32_t count, std::int32_t base_instance, std::int32_t instances) {
    DrawArrays(nvn, buffer, mode, first, count, base_instance, instances, "nvnCommandBufferDrawArraysInstanced");
}

// NVNindexType: UNSIGNED_BYTE = 0, UNSIGNED_SHORT = 1, UNSIGNED_INT = 2.
void DrawElements(Nvn& nvn, Address buffer, std::int32_t mode, std::int32_t type, std::int32_t count, Address indices,
                  std::int32_t base_vertex, std::int32_t base_instance, std::int32_t instances,
                  std::string_view function) {
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, function);
    const gpu::Primitive primitive = PrimitiveOf(mode, function);
    if (type < 0 || type > 2 || count < 0) {
        Stop(std::format("{}: {} indices of type {}", function, count, type));
    }
    if (base_instance < 0 || instances < 0) {
        Stop(std::format("{}: {} instances from {}", function, instances, base_instance));
    }
    const std::uint64_t size = std::uint64_t{static_cast<std::uint32_t>(count)} << static_cast<unsigned>(type);
    State::PoolOffset at = state.PoolAt(indices, size, function);
    list.commands.emplace_back(gpu::DrawIndexed{.primitive = primitive,
                                                .type = static_cast<gpu::IndexType>(type),
                                                .count = static_cast<std::uint32_t>(count),
                                                .pool = std::move(at.pool),
                                                .offset = at.offset,
                                                .base_vertex = base_vertex,
                                                .instances = static_cast<std::uint32_t>(instances),
                                                .first_instance = static_cast<std::uint32_t>(base_instance)});
}
void CommandBufferDrawElements(Nvn& nvn, Address buffer, std::int32_t mode, std::int32_t type, std::int32_t count,
                               Address indices) {
    DrawElements(nvn, buffer, mode, type, count, indices, 0, 0, 1, "nvnCommandBufferDrawElements");
}
void CommandBufferDrawElementsBaseVertex(Nvn& nvn, Address buffer, std::int32_t mode, std::int32_t type,
                                         std::int32_t count, Address indices, std::int32_t base_vertex) {
    DrawElements(nvn, buffer, mode, type, count, indices, base_vertex, 0, 1, "nvnCommandBufferDrawElementsBaseVertex");
}
void CommandBufferDrawElementsInstanced(Nvn& nvn, Address buffer, std::int32_t mode, std::int32_t type,
                                        std::int32_t count, Address indices, std::int32_t base_vertex,
                                        std::int32_t base_instance, std::int32_t instances) {
    DrawElements(nvn, buffer, mode, type, count, indices, base_vertex, base_instance, instances,
                 "nvnCommandBufferDrawElementsInstanced");
}
// A draw whose NVNdrawElementsIndirectData (count, instances, first index, base vertex and base
// instance, 32 bits each) the GPU reads from a buffer as it draws: how many indices is not known here,
// only where they start.
void CommandBufferDrawElementsIndirect(Nvn& nvn, Address buffer, std::int32_t mode, std::int32_t type, Address indices,
                                       Address arguments) {
    constexpr std::string_view kFunction = "nvnCommandBufferDrawElementsIndirect";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    const gpu::Primitive primitive = PrimitiveOf(mode, kFunction);
    if (type < 0 || type > 2) {
        Stop(std::format("{}: indices of type {}", kFunction, type));
    }
    if (arguments % 4 != 0) {
        Stop(std::format("{}: arguments at {:#x}", kFunction, arguments));
    }
    State::PoolOffset at = state.PoolAt(indices, std::uint64_t{1} << static_cast<unsigned>(type), kFunction);
    State::PoolOffset from = state.PoolAt(arguments, gpu::kIndirectDrawBytes, kFunction);
    list.commands.emplace_back(gpu::DrawIndexedIndirect{.primitive = primitive,
                                                        .type = static_cast<gpu::IndexType>(type),
                                                        .pool = std::move(at.pool),
                                                        .offset = at.offset,
                                                        .arguments_pool = std::move(from.pool),
                                                        .arguments = from.offset});
}

// Textures, bound per stage and index by handle (docs/notes/nvn-abi.md): the descriptors the
// command buffer's texture and sampler pools hold for its IDs as the call is recorded.
constexpr std::int32_t kTexturesPerStage = 32;

void BindTexture(State& state, Address buffer, std::int32_t stage, std::int32_t index, std::uint64_t handle,
                 std::string_view function) {
    gpu::CommandList& list = Recording(state, buffer, function);
    const CommandBuffer& commands = state.Get<CommandBuffer>(Kind::kCommandBuffer, buffer, function);
    const gpu::Stage which = StageOf(stage, function);
    if (index < 0 || index >= kTexturesPerStage) {
        Stop(std::format("{}: texture {} of stage {}", function, index, stage));
    }
    const auto id = static_cast<std::uint32_t>(handle & ((1U << kTextureIdBits) - 1));
    const auto sampler_id = static_cast<std::uint32_t>(handle >> kTextureIdBits);
    const auto descriptor = [&](Kind kind, Address pool, std::uint32_t at, std::string_view what) -> const Descriptor& {
        const DescriptorPool& descriptors = PoolOf(state, kind, pool, function);
        const auto found = descriptors.registered.find(at);
        if (found == descriptors.registered.end()) {
            Stop(std::format("{}: {} ID {} is not registered", function, what, at));
        }
        return found->second;
    };
    const Descriptor& texture = descriptor(Kind::kTexturePool, commands.texture_pool, id, "texture");
    const Descriptor& sampler = descriptor(Kind::kSamplerPool, commands.sampler_pool, sampler_id, "sampler");
    list.commands.emplace_back(gpu::BindTexture{.stage = which,
                                                .index = static_cast<std::uint32_t>(index),
                                                .texture = texture.texture,
                                                .view = texture.view,
                                                .sampler = sampler.sampler});
}
void CommandBufferBindTexture(Nvn& nvn, Address buffer, std::int32_t stage, std::int32_t index, std::uint64_t handle) {
    const Lock lock(StateOf(nvn).mutex);
    BindTexture(StateOf(nvn), buffer, stage, index, handle, "nvnCommandBufferBindTexture");
}
void CommandBufferBindTextures(Nvn& nvn, Address buffer, std::int32_t stage, std::int32_t first, std::int32_t count,
                               Address handles) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindTextures";
    const Lock lock(StateOf(nvn).mutex);
    if (first < 0 || count < 0 || count > kTexturesPerStage - first) {
        Stop(std::format("{}: {} textures from {}", kFunction, count, first));
    }
    for (std::int32_t i = 0; i < count; ++i) {
        BindTexture(StateOf(nvn), buffer, stage, first + i,
                    Load<std::uint64_t>(handles + (8 * static_cast<std::uint64_t>(i))), kFunction);
    }
}

// Images, bound per stage and index by handle (docs/notes/nvn-abi.md): the texture the command
// buffer's texture pool holds for its ID as the call is recorded; handle 0 unbinds.
void BindImage(State& state, Address buffer, std::int32_t stage, std::int32_t index, std::uint64_t handle,
               std::string_view function) {
    gpu::CommandList& list = Recording(state, buffer, function);
    const CommandBuffer& commands = state.Get<CommandBuffer>(Kind::kCommandBuffer, buffer, function);
    const gpu::Stage which = StageOf(stage, function);
    if (index < 0 || static_cast<std::uint32_t>(index) >= gpu::kImagesPerStage) {
        Stop(std::format("{}: image {} of stage {}", function, index, stage));
    }
    gpu::BindImage bind{.stage = which, .index = static_cast<std::uint32_t>(index)};
    if (handle != 0) {
        const DescriptorPool& descriptors = PoolOf(state, Kind::kTexturePool, commands.texture_pool, function);
        const auto found = handle <= UINT32_MAX ? descriptors.registered.find(static_cast<std::uint32_t>(handle))
                                                : descriptors.registered.end();
        if (found == descriptors.registered.end()) {
            Stop(std::format("{}: image ID {:#x} is not registered", function, handle));
        }
        if (!found->second.image) {
            Stop(std::format("{}: ID {:#x} is a texture made without NVN_TEXTURE_FLAGS_IMAGE", function, handle));
        }
        bind.texture = found->second.texture;
        bind.view = found->second.view;
    }
    list.commands.emplace_back(std::move(bind));
}
void CommandBufferBindImage(Nvn& nvn, Address buffer, std::int32_t stage, std::int32_t index, std::uint64_t handle) {
    const Lock lock(StateOf(nvn).mutex);
    BindImage(StateOf(nvn), buffer, stage, index, handle, "nvnCommandBufferBindImage");
}
void CommandBufferBindImages(Nvn& nvn, Address buffer, std::int32_t stage, std::int32_t first, std::int32_t count,
                             Address handles) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindImages";
    const Lock lock(StateOf(nvn).mutex);
    if (first < 0 || count < 0 || count > static_cast<std::int32_t>(gpu::kImagesPerStage) - first) {
        Stop(std::format("{}: {} images from {}", kFunction, count, first));
    }
    for (std::int32_t i = 0; i < count; ++i) {
        BindImage(StateOf(nvn), buffer, stage, first + i,
                  Load<std::uint64_t>(handles + (8 * static_cast<std::uint64_t>(i))), kFunction);
    }
}

// Storage buffers, bound per stage and index by GPU address and size: NVN's driver writes both to
// the stage's driver constant buffer, 16 bytes each from the stage's base, where the game's
// shaders read them (docs/notes/nvn-abi.md); the buffer Biwa binds starts where the shaders' own
// accesses count from, the address rounded down to 16 bytes. A buffer of no bytes unbinds: its
// entry reads 0, and the shaders' accesses through it go nowhere.
void BindStorageBuffer(State& state, Address buffer, std::int32_t stage, std::int32_t index, std::uint64_t address,
                       std::uint64_t size, std::string_view function) {
    gpu::CommandList& list = Recording(state, buffer, function);
    const gpu::Stage which = StageOf(stage, function);
    if (index < 0 || static_cast<std::uint32_t>(index) >= gpu::kStorageBuffersPerStage) {
        Stop(std::format("{}: storage buffer {} of {}", function, index, gpu::kStorageBuffersPerStage));
    }
    const shader::Stage translated = which == gpu::Stage::kVertex     ? shader::Stage::kVertex
                                     : which == gpu::Stage::kFragment ? shader::Stage::kFragment
                                                                      : shader::Stage::kCompute;
    if (address == 0 || size == 0) {
        address = 0;
        size = 0;
    }
    list.commands.emplace_back(DriverEntry(
        state, which,
        shader::StorageBufferBase(translated) + (shader::kStorageBufferStride * static_cast<std::uint64_t>(index)),
        address, size, function));
    if (size == 0) {
        return;
    }
    constexpr std::uint64_t kShaderAlignment = 16;  // the translator's: shader::Profile's min_ssbo_alignment
    const std::uint64_t start = address & ~(kShaderAlignment - 1);
    State::PoolOffset at = state.PoolAt(start, size + (address - start), function);
    list.commands.emplace_back(gpu::BindStorageBuffer{.stage = which,
                                                      .index = static_cast<std::uint32_t>(index),
                                                      .pool = std::move(at.pool),
                                                      .offset = at.offset,
                                                      .size = size + (address - start)});
}
void CommandBufferBindStorageBuffer(Nvn& nvn, Address buffer, std::int32_t stage, std::int32_t index, Address address,
                                    std::uint64_t size) {
    const Lock lock(StateOf(nvn).mutex);
    BindStorageBuffer(StateOf(nvn), buffer, stage, index, address, size, "nvnCommandBufferBindStorageBuffer");
}
// NVNbufferRange: a GPU address, then a size, 8 bytes each.
void CommandBufferBindStorageBuffers(Nvn& nvn, Address buffer, std::int32_t stage, std::int32_t first,
                                     std::int32_t count, Address ranges) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindStorageBuffers";
    constexpr std::uint64_t kRangeSize = 16;
    const Lock lock(StateOf(nvn).mutex);
    if (first < 0 || count < 0 || count > static_cast<std::int32_t>(gpu::kStorageBuffersPerStage) - first) {
        Stop(std::format("{}: {} storage buffers from {}", kFunction, count, first));
    }
    for (std::int32_t i = 0; i < count; ++i) {
        const Address range = ranges + (kRangeSize * static_cast<std::uint64_t>(i));
        BindStorageBuffer(StateOf(nvn), buffer, stage, first + i, Load<std::uint64_t>(range),
                          Load<std::uint64_t>(range + 8), kFunction);
    }
}
// Saving and restoring a depth target's ZCull data: nothing to record (TextureGetZCullStorageSize).
void CommandBufferSaveZCullData(Nvn& nvn, Address buffer, Address /*address*/, std::uint64_t /*size*/) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, "nvnCommandBufferSaveZCullData");
}
void CommandBufferRestoreZCullData(Nvn& nvn, Address buffer, Address /*address*/, std::uint64_t /*size*/) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, "nvnCommandBufferRestoreZCullData");
}
void CommandBufferDispatchCompute(Nvn& nvn, Address buffer, std::int32_t x, std::int32_t y, std::int32_t z) {
    constexpr std::string_view kFunction = "nvnCommandBufferDispatchCompute";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    if (x < 0 || y < 0 || z < 0) {
        Stop(std::format("{}: {} x {} x {} workgroups", kFunction, x, y, z));
    }
    // The count, where NVN's driver keeps it for the compute stage's shaders.
    gpu::UpdateBuffer count{.pool = state.DriverPool(gpu::Stage::kCompute),
                            .offset = shader::kWorkgroupCountOffset,
                            .data = std::vector<std::byte>(shader::kWorkgroupCountSize)};
    const std::array<std::int32_t, 3> counts = {x, y, z};
    std::memcpy(count.data.data(), counts.data(), shader::kWorkgroupCountSize);
    list.commands.emplace_back(std::move(count));
    list.commands.emplace_back(gpu::Dispatch{
        .x = static_cast<std::uint32_t>(x), .y = static_cast<std::uint32_t>(y), .z = static_cast<std::uint32_t>(z)});
}

// Vertex attributes (NVNvertexAttribState, as the state objects below lay it out) and streams
// (NVNvertexStreamState), bound by index from 0, and vertex buffers per stream.
constexpr std::int32_t kVertexAttributes = 16;
constexpr std::int32_t kVertexStreams = 16;

std::optional<gpu::VertexFormat> VertexFormatOf(std::uint32_t format) {
    switch (format) {
        case 0x0A:  // NVN_FORMAT_R32F
            return gpu::VertexFormat::kFloat1;
        case 0x16:  // NVN_FORMAT_RG32F
            return gpu::VertexFormat::kFloat2;
        case 0x22:  // NVN_FORMAT_RGB32F
            return gpu::VertexFormat::kFloat3;
        case 0x2E:  // NVN_FORMAT_RGBA32F
            return gpu::VertexFormat::kFloat4;
        case 0x25:  // NVN_FORMAT_RGBA8
            return gpu::VertexFormat::kRgba8Unorm;
        case 0x0D:  // NVN_FORMAT_RG8
            return gpu::VertexFormat::kRg8Unorm;
        case 0x11:  // NVN_FORMAT_RG16F
            return gpu::VertexFormat::kRg16Float;
        case 0x12:  // NVN_FORMAT_RG16
            return gpu::VertexFormat::kRg16Unorm;
        case 0x13:  // NVN_FORMAT_RG16SN
            return gpu::VertexFormat::kRg16Snorm;
        case 0x26:  // NVN_FORMAT_RGBA8SN
            return gpu::VertexFormat::kRgba8Snorm;
        case 0x29:  // NVN_FORMAT_RGBA16F
            return gpu::VertexFormat::kRgba16Float;
        case 0x2A:  // NVN_FORMAT_RGBA16
            return gpu::VertexFormat::kRgba16Unorm;
        case 0x69:  // NVN_FORMAT_RGB10A2SN
            return gpu::VertexFormat::kRgb10A2Snorm;
        case 0x03:  // NVN_FORMAT_R8UI
            return gpu::VertexFormat::kR8Uint;
        case 0x0F:  // NVN_FORMAT_RG8UI
            return gpu::VertexFormat::kRg8Uint;
        case 0x27:  // NVN_FORMAT_RGBA8UI
            return gpu::VertexFormat::kRgba8Uint;
        case 0x0E:  // NVN_FORMAT_RG8SN
            return gpu::VertexFormat::kRg8Snorm;
        case 0x0B:  // NVN_FORMAT_R32UI
            return gpu::VertexFormat::kR32Uint;
        case 0x17:  // NVN_FORMAT_RG32UI
            return gpu::VertexFormat::kRg32Uint;
        case 0x23:  // NVN_FORMAT_RGB32UI
            return gpu::VertexFormat::kRgb32Uint;
        case 0x2F:  // NVN_FORMAT_RGBA32UI
            return gpu::VertexFormat::kRgba32Uint;
        default:
            return std::nullopt;
    }
}

void CommandBufferBindVertexAttribState(Nvn& nvn, Address buffer, std::int32_t count, Address states) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindVertexAttribState";
    const Lock lock(StateOf(nvn).mutex);
    gpu::CommandList& list = Recording(StateOf(nvn), buffer, kFunction);
    if (count < 0 || count > kVertexAttributes) {
        Stop(std::format("{}: {} vertex attributes", kFunction, count));
    }
    gpu::SetVertexAttributes set;
    for (std::int32_t i = 0; i < count; ++i) {
        const auto bits = Load<std::uint32_t>(states + (4 * static_cast<std::uint64_t>(i)));
        const std::uint32_t format = bits & 0xFFF;
        if (format == 0) {  // NVN_FORMAT_NONE: the attribute is off
            continue;
        }
        const std::optional<gpu::VertexFormat> vertex = VertexFormatOf(format);
        if (!vertex) {
            Stop(std::format("{}: vertex attribute {} in format {:#x}, which Biwa does not read yet", kFunction, i,
                             format));
        }
        set.attributes.push_back({.location = static_cast<std::uint32_t>(i),
                                  .stream = (bits >> 12) & 0x1F,
                                  .offset = bits >> 17,
                                  .format = *vertex});
    }
    list.commands.emplace_back(std::move(set));
}

void CommandBufferBindVertexStreamState(Nvn& nvn, Address buffer, std::int32_t count, Address states) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindVertexStreamState";
    const Lock lock(StateOf(nvn).mutex);
    gpu::CommandList& list = Recording(StateOf(nvn), buffer, kFunction);
    if (count < 0 || count > kVertexStreams) {
        Stop(std::format("{}: {} vertex streams", kFunction, count));
    }
    gpu::SetVertexStreams set;
    for (std::int32_t i = 0; i < count; ++i) {
        const Address state = states + (8 * static_cast<std::uint64_t>(i));
        // The divisor: 0 a vertex each stride, 1 an instance each; more is not drawn yet.
        const auto divisor = Load<std::int32_t>(state + 0x4);
        if (divisor < 0 || divisor > 1) {
            Stop(std::format("{}: vertex stream {} read once each {} instances, which is not drawn yet", kFunction, i,
                             divisor));
        }
        set.streams.push_back({.stride = Load<std::uint32_t>(state), .divisor = static_cast<std::uint32_t>(divisor)});
    }
    list.commands.emplace_back(std::move(set));
}

void BindVertexBuffer(State& state, gpu::CommandList& list, std::int32_t stream, Address address, std::uint64_t size,
                      std::string_view function) {
    if (stream < 0 || stream >= kVertexStreams) {
        Stop(std::format("{}: vertex buffer {}", function, stream));
    }
    State::PoolOffset at = state.PoolAt(address, size, function);
    list.commands.emplace_back(gpu::BindVertexBuffer{
        .stream = static_cast<std::uint32_t>(stream), .pool = std::move(at.pool), .offset = at.offset, .size = size});
}
void CommandBufferBindVertexBuffer(Nvn& nvn, Address buffer, std::int32_t stream, Address address, std::uint64_t size) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindVertexBuffer";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    BindVertexBuffer(state, Recording(state, buffer, kFunction), stream, address, size, kFunction);
}
// NVNbufferRange: the address, then the size.
void CommandBufferBindVertexBuffers(Nvn& nvn, Address buffer, std::int32_t first, std::int32_t count, Address ranges) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindVertexBuffers";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    if (first < 0 || count < 0 || count > kVertexStreams - first) {
        Stop(std::format("{}: {} vertex buffers from {}", kFunction, count, first));
    }
    for (std::int32_t i = 0; i < count; ++i) {
        const Address range = ranges + (16 * static_cast<std::uint64_t>(i));
        BindVertexBuffer(state, list, first + i, Load<Address>(range), Load<std::uint64_t>(range + 8), kFunction);
    }
}

// Viewports, scissors and depth ranges past the first are for shaders that pick one, which are not translated
// yet; Biwa keeps the first.
void CommandBufferSetViewports(Nvn& nvn, Address buffer, std::int32_t first, std::int32_t count, Address values) {
    constexpr std::string_view kFunction = "nvnCommandBufferSetViewports";
    const Lock lock(StateOf(nvn).mutex);
    gpu::CommandList& list = Recording(StateOf(nvn), buffer, kFunction);
    if (first < 0 || count < 0) {
        Stop(std::format("{}: {} viewports from {}", kFunction, count, first));
    }
    if (first != 0 || count == 0) {
        return;
    }
    const auto viewport = Load<std::array<float, 4>>(values);
    std::array<std::int32_t, 4> whole{};
    for (std::size_t i = 0; i < 4; ++i) {
        whole.at(i) = static_cast<std::int32_t>(viewport.at(i));
        if (static_cast<float>(whole.at(i)) != viewport.at(i)) {
            Stop(std::format("{}: a viewport of {} x {} at ({}, {}), not in whole texels", kFunction, viewport[2],
                             viewport[3], viewport[0], viewport[1]));
        }
    }
    list.commands.emplace_back(gpu::SetViewport{.x = whole[0], .y = whole[1], .width = whole[2], .height = whole[3]});
}
void CommandBufferSetScissors(Nvn& nvn, Address buffer, std::int32_t first, std::int32_t count, Address values) {
    constexpr std::string_view kFunction = "nvnCommandBufferSetScissors";
    const Lock lock(StateOf(nvn).mutex);
    gpu::CommandList& list = Recording(StateOf(nvn), buffer, kFunction);
    if (first < 0 || count < 0) {
        Stop(std::format("{}: {} scissors from {}", kFunction, count, first));
    }
    if (first != 0 || count == 0) {
        return;
    }
    const auto scissor = Load<std::array<std::int32_t, 4>>(values);
    list.commands.emplace_back(
        gpu::SetScissor{.x = scissor[0], .y = scissor[1], .width = scissor[2], .height = scissor[3]});
}
void CommandBufferSetDepthRange(Nvn& nvn, Address buffer, float near_depth, float far_depth) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, "nvnCommandBufferSetDepthRange")
        .commands.emplace_back(gpu::SetDepthRange{.min_depth = near_depth, .max_depth = far_depth});
}
// A depth range for each viewport: the near and far depths, as floats.
void CommandBufferSetDepthRanges(Nvn& nvn, Address buffer, std::int32_t first, std::int32_t count, Address values) {
    constexpr std::string_view kFunction = "nvnCommandBufferSetDepthRanges";
    const Lock lock(StateOf(nvn).mutex);
    gpu::CommandList& list = Recording(StateOf(nvn), buffer, kFunction);
    if (first < 0 || count < 0) {
        Stop(std::format("{}: {} depth ranges from {}", kFunction, count, first));
    }
    if (first != 0 || count == 0) {
        return;
    }
    const auto range = Load<std::array<float, 2>>(values);
    list.commands.emplace_back(gpu::SetDepthRange{.min_depth = range[0], .max_depth = range[1]});
}

// Fixed-function state Biwa does not draw with yet: a call that leaves it off is recorded as
// nothing; one that turns it on stops, saying what. The values that only matter while it is on
// (the polygon offset clamp) are taken as they come.
void Unsupported(Nvn& nvn, Address buffer, bool on, std::string_view function, std::string_view what) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, function);
    if (on) {
        Stop(std::format("{}: {} {} not drawn yet", function, what, what.ends_with('s') ? "are" : "is"));
    }
}
void CommandBufferSetDepthBounds(Nvn& nvn, Address buffer, std::int32_t enable, float /*min*/, float /*max*/) {
    Unsupported(nvn, buffer, enable != 0, "nvnCommandBufferSetDepthBounds", "the depth bounds test");
}
void CommandBufferSetDepthClamp(Nvn& nvn, Address buffer, std::int32_t enable) {
    constexpr std::string_view kFunction = "nvnCommandBufferSetDepthClamp";
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, kFunction).commands.emplace_back(gpu::SetDepthClamp{.clamp = enable != 0});
}
void CommandBufferSetRasterizerDiscard(Nvn& nvn, Address buffer, std::int32_t enable) {
    Unsupported(nvn, buffer, enable != 0, "nvnCommandBufferSetRasterizerDiscard", "rasterizer discard");
}
void CommandBufferSetConservativeRasterEnable(Nvn& nvn, Address buffer, std::int32_t enable) {
    Unsupported(nvn, buffer, enable != 0, "nvnCommandBufferSetConservativeRasterEnable", "conservative rasterization");
}
// The samples of multisampled targets drawn into, a bit each.
void CommandBufferSetSampleMask(Nvn& nvn, Address buffer, std::uint32_t mask) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, "nvnCommandBufferSetSampleMask")
        .commands.emplace_back(gpu::SetSampleMask{.mask = mask});
}
// What the alpha test compares with.
void CommandBufferSetAlphaRef(Nvn& nvn, Address buffer, float ref) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, "nvnCommandBufferSetAlphaRef")
        .commands.emplace_back(gpu::SetAlphaReference{.reference = ref});
}
// The vertices of a patch: they matter only to draws of patches, which stop.
void CommandBufferSetPatchSize(Nvn& nvn, Address buffer, std::int32_t /*size*/) {
    Unsupported(nvn, buffer, false, "nvnCommandBufferSetPatchSize", "patches");
}
// Debug groups and markers, for the console's GPU tools: recorded as nothing (the command buffer
// must be recording, as for every command).
void DebugNote(Nvn& nvn, Address buffer, std::string_view function) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, function);
}
template <const std::string_view& kName>
void CommandBufferDebugNote(Nvn& nvn, Address buffer) {
    DebugNote(nvn, buffer, kName);
}
template <const std::string_view& kName>
void CommandBufferDebugNoteWith(Nvn& nvn, Address buffer, Address /*text*/) {
    DebugNote(nvn, buffer, kName);
}
template <const std::string_view& kName>
void CommandBufferDebugNoteWithId(Nvn& nvn, Address buffer, std::uint32_t /*domain*/) {
    DebugNote(nvn, buffer, kName);
}
template <const std::string_view& kName>
void CommandBufferDebugNoteWithIdAnd(Nvn& nvn, Address buffer, std::uint32_t /*domain*/, Address /*text*/) {
    DebugNote(nvn, buffer, kName);
}
constexpr std::string_view kPushDebugGroupStatic = "nvnCommandBufferPushDebugGroupStatic";
constexpr std::string_view kPushDebugGroupDynamic = "nvnCommandBufferPushDebugGroupDynamic";
constexpr std::string_view kPushDebugGroup = "nvnCommandBufferPushDebugGroup";
constexpr std::string_view kPopDebugGroup = "nvnCommandBufferPopDebugGroup";
constexpr std::string_view kPopDebugGroupId = "nvnCommandBufferPopDebugGroupId";
constexpr std::string_view kInsertDebugMarkerStatic = "nvnCommandBufferInsertDebugMarkerStatic";
constexpr std::string_view kInsertDebugMarkerDynamic = "nvnCommandBufferInsertDebugMarkerDynamic";
constexpr std::string_view kInsertDebugMarker = "nvnCommandBufferInsertDebugMarker";
void CommandBufferSetBlendColor(Nvn& nvn, Address buffer, Address color) {
    constexpr std::string_view kFunction = "nvnCommandBufferSetBlendColor";
    const auto rgba = Load<std::array<float, 4>>(color);
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, kFunction).commands.emplace_back(gpu::SetBlendColor{.color = rgba});
}
// Polygon offsets as GL's: `factor` times the depth slope plus `units` of the depth target's
// smallest step, clamped to `clamp`.
void CommandBufferSetPolygonOffsetClamp(Nvn& nvn, Address buffer, float factor, float units, float clamp) {
    constexpr std::string_view kFunction = "nvnCommandBufferSetPolygonOffsetClamp";
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, kFunction)
        .commands.emplace_back(gpu::SetDepthBias{.constant = units, .slope = factor, .clamp = clamp});
}
// NVNcopyRegion: x, y, z, width, height, depth.
struct CopyRegion {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t z = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t depth = 0;
};

// A region of a texture as a rectangle; stops unless it is in the texture's first layer.
gpu::Rect RegionRect(const TextureSettings& texture, Address region, std::string_view function) {
    const auto copy = Load<CopyRegion>(region);
    if (copy.x < 0 || copy.y < 0 || copy.z != 0 || copy.width <= 0 || copy.height <= 0 || copy.depth != 1 ||
        copy.x + std::int64_t{copy.width} > std::int64_t{texture.width} ||
        copy.y + std::int64_t{copy.height} > std::int64_t{texture.height}) {
        Stop(std::format("{}: a region of {} x {} x {} at ({}, {}, {}) of a texture of {} x {}", function, copy.width,
                         copy.height, copy.depth, copy.x, copy.y, copy.z, texture.width, texture.height));
    }
    return {.x = static_cast<std::uint32_t>(copy.x),
            .y = static_cast<std::uint32_t>(copy.y),
            .width = static_cast<std::uint32_t>(copy.width),
            .height = static_cast<std::uint32_t>(copy.height)};
}
// The CPU writes to a texture's storage (gpu::Pool::Written), all of it for a region of it.
void StorageWritten(const Texture& texture) {
    if (const auto& storage = texture.gpu->storage(); storage && storage->pool) {
        storage->pool->Written(storage->offset, storage->pitch != 0
                                                    ? std::uint64_t{storage->pitch} * storage->layout.height
                                                    : gpu::LayoutOf(storage->layout).size);
    }
}
// nvnTextureWriteTexels(Strided): the CPU writes a region of texels into a texture's storage,
// tiled as the GPU reads it (a draw that samples it then uploads it, as its storage changed). The
// data's rows are `row_stride` bytes apart and its images (a 3D texture's slices, or layers)
// `image_stride` apart, each packed when 0. The view picks the level and the first layer; the
// region's z is a 3D texture's first slice, or a layer from the view's.
void WriteTexels(Nvn& nvn, Address texture, Address view, Address region, Address data, std::int64_t row_stride,
                 std::int64_t image_stride, std::string_view function) {
    const Lock lock(StateOf(nvn).mutex);
    const Texture& target = StateOf(nvn).Get<Texture>(Kind::kTexture, texture, function);
    const ViewSettings chosen = view != 0 ? LoadView(view) : ViewSettings{};
    const std::uint32_t level = (chosen.set & kViewLevels) != 0 ? chosen.base_level : 0U;
    const std::uint32_t base_layer = (chosen.set & kViewLayers) != 0 ? chosen.base_layer : 0U;
    const auto copy = Load<CopyRegion>(region);
    if (!target.gpu->storage()) {
        Stop(std::format("{}: a texture with no storage", function));
    }
    const gpu::TextureStorage& storage = *target.gpu->storage();
    const gpu::BlockLinear& tiled = storage.layout;
    const std::uint32_t block = tiled.block;  // texels across a format block
    const std::uint32_t down = gpu::BlockDown(tiled);
    const bool volume = tiled.depth > 1 || target.settings.target == kTarget3D;
    const auto past = [&] {
        Stop(std::format(
            "{}: a region of {} x {} x {} at ({}, {}, {}) of level {}, layer {} of a texture of {} x {} x {}", function,
            copy.width, copy.height, copy.depth, copy.x, copy.y, copy.z, level, base_layer, target.settings.width,
            target.settings.height, target.settings.depth));
    };
    if (copy.x < 0 || copy.y < 0 || copy.z < 0 || copy.width <= 0 || copy.height <= 0 || copy.depth <= 0) {
        past();
    }
    const auto x = static_cast<std::uint32_t>(copy.x);
    const auto y = static_cast<std::uint32_t>(copy.y);
    const auto z = static_cast<std::uint32_t>(copy.z);
    const auto images = static_cast<std::uint32_t>(copy.depth);
    if (x % block != 0 || y % down != 0 || level >= tiled.levels ||
        (!volume && std::uint64_t{base_layer} + z + images > tiled.layers)) {
        past();
    }
    if (row_stride < 0 || image_stride < 0) {
        Stop(std::format("{}: row stride {}, image stride {}", function, row_stride, image_stride));
    }
    const std::uint64_t columns = (static_cast<std::uint64_t>(copy.width) + block - 1) / block;
    const std::uint64_t rows = (static_cast<std::uint64_t>(copy.height) + down - 1) / down;
    const std::uint64_t row_bytes = columns * tiled.bytes;
    const std::uint64_t row_step = row_stride != 0 ? static_cast<std::uint64_t>(row_stride) : row_bytes;
    const std::uint64_t image_step = image_stride != 0 ? static_cast<std::uint64_t>(image_stride) : row_step * rows;
    if (row_step < row_bytes || image_step < row_step * (rows - 1) + row_bytes) {
        Stop(std::format("{}: rows of {:#x} bytes {:#x} apart, in images {:#x} apart", function, row_bytes, row_step,
                         image_step));
    }
    // The data packed, image after image, as Tile reads it.
    std::vector<std::byte> linear(row_bytes * rows * images);
    for (std::uint32_t image = 0; image < images; ++image) {
        for (std::uint64_t row = 0; row < rows; ++row) {
            std::memcpy(linear.data() + ((image * rows) + row) * row_bytes,
                        sem_host(data + (image * image_step) + (row * row_step)), row_bytes);
        }
    }
    StorageWritten(target);
    const std::span<std::byte> bytes = storage.pool->storage().subspan(storage.offset);
    if (storage.pitch != 0) {  // a linear texture's rows, a pitch apart (one level, one layer)
        const std::uint64_t start = (std::uint64_t{x} / block * tiled.bytes);
        const std::uint64_t texture_columns = (tiled.width + block - 1) / block;
        const std::uint64_t texture_rows = (tiled.height + down - 1) / down;
        if ((x / block) + columns > texture_columns || (y / down) + rows > texture_rows) {
            past();
        }
        for (std::uint64_t row = 0; row < rows; ++row) {
            std::memcpy(bytes.data() + ((y / down) + row) * storage.pitch + start, linear.data() + (row * row_bytes),
                        row_bytes);
        }
        return;
    }
    const gpu::Layout layout = gpu::LayoutOf(tiled);
    gpu::Region box{.x = x / block,
                    .y = y / down,
                    .width = static_cast<std::uint32_t>(columns),
                    .height = static_cast<std::uint32_t>(rows)};
    if (volume) {
        box.z = z;
        box.depth = images;
        if (!gpu::Tile(tiled, layout, level, 0, box, linear, bytes)) {
            past();
        }
        return;
    }
    const std::uint64_t image_bytes = row_bytes * rows;
    for (std::uint32_t image = 0; image < images; ++image) {
        if (!gpu::Tile(tiled, layout, level, base_layer + z + image, box,
                       std::span(linear).subspan(image * image_bytes, image_bytes), bytes)) {
            past();
        }
    }
}
// nvnTextureFlushTexels: makes the CPU's writes of a region visible to the GPU; Biwa's storage is
// seen as soon as it is written, so a flush says only that the game wrote there.
void TextureFlushTexels(Nvn& nvn, Address texture, Address /*view*/, Address /*region*/) {
    const Lock lock(StateOf(nvn).mutex);
    StorageWritten(StateOf(nvn).Get<Texture>(Kind::kTexture, texture, "nvnTextureFlushTexels"));
}
void TextureWriteTexels(Nvn& nvn, Address texture, Address view, Address region, Address data) {
    WriteTexels(nvn, texture, view, region, data, 0, 0, "nvnTextureWriteTexels");
}
void TextureWriteTexelsStrided(Nvn& nvn, Address texture, Address view, Address region, Address data,
                               std::int64_t row_stride, std::int64_t image_stride) {
    WriteTexels(nvn, texture, view, region, data, row_stride, image_stride, "nvnTextureWriteTexelsStrided");
}
// Clears a region of a texture; only all of it, all channels, for now.
void CommandBufferClearTexture(Nvn& nvn, Address buffer, Address texture, Address view, Address region, Address color,
                               std::int32_t mask) {
    constexpr std::string_view kFunction = "nvnCommandBufferClearTexture";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    const Texture& target = state.Get<Texture>(Kind::kTexture, texture, kFunction);
    RequireWholeTexture(target.settings, view, kFunction);
    const gpu::Rect rect = RegionRect(target.settings, region, kFunction);
    if (rect.x != 0 || rect.y != 0 || rect.width != target.settings.width || rect.height != target.settings.height ||
        mask != 0xF) {
        Stop(std::format(
            "{}: clears of part of a texture are not handled yet ({} x {} at ({}, {}) of {} x {}, mask "
            "{:#x})",
            kFunction, rect.width, rect.height, rect.x, rect.y, target.settings.width, target.settings.height, mask));
    }
    list.commands.emplace_back(gpu::ClearTexture{.texture = target.gpu, .color = Load<std::array<float, 4>>(color)});
}
// The part of a texture a copy reads or writes (one image, whole texels): the rectangle in one of
// its levels and layers. A view picks the level, and the first layer, to which the region's z adds
// (a 2D array's or cube's); a view's format must be one of the same bytes a texel (copies move
// bytes) or, with `same_format`, the texture's own, and its swizzle and target change nothing a
// copy does.
struct TexturePart {
    const Texture* texture = nullptr;
    gpu::Rect rect{};
    std::uint32_t level = 0;
    std::uint32_t layer = 0;
};
TexturePart PartOf(State& state, Address texture, Address view, Address region, bool same_format,
                   std::string_view function) {
    TexturePart part;
    part.texture = &state.Get<Texture>(Kind::kTexture, texture, function);
    const FormatInfo& format = FormatOf(part.texture->settings.format, function);
    if (format.block != 1) {
        Stop(std::format("{}: copies of compressed textures are not handled yet", function));
    }
    const ViewSettings chosen = view != 0 ? LoadView(view) : ViewSettings{};
    if ((chosen.set & kViewFormat) != 0 && chosen.format != part.texture->settings.format) {
        const FormatInfo& as = FormatOf(chosen.format, function);
        if (same_format || as.block != 1 || as.bytes != format.bytes) {
            Stop(std::format("{}: a view of format {} on a texture of format {} (texels of {} and {} bytes)", function,
                             chosen.format, part.texture->settings.format, as.bytes, format.bytes));
        }
    }
    if ((chosen.set & kViewDepthStencilMode) != 0) {
        Stop(std::format("{}: a view with a depth-stencil mode", function));
    }
    part.level = (chosen.set & kViewLevels) != 0 ? chosen.base_level : 0U;
    const std::uint32_t base_layer = (chosen.set & kViewLayers) != 0 ? chosen.base_layer : 0U;
    const auto where = Load<CopyRegion>(region);
    const std::uint32_t level_width = std::max(part.texture->settings.width >> std::min(part.level, 31U), 1U);
    const std::uint32_t level_height = std::max(part.texture->settings.height >> std::min(part.level, 31U), 1U);
    const std::uint32_t layers = part.texture->gpu->desc().layers;
    if (where.x < 0 || where.y < 0 || where.z < 0 || where.width <= 0 || where.height <= 0 || where.depth != 1 ||
        where.x + std::int64_t{where.width} > std::int64_t{level_width} ||
        where.y + std::int64_t{where.height} > std::int64_t{level_height} ||
        part.level >= part.texture->gpu->desc().levels || base_layer + std::int64_t{where.z} >= std::int64_t{layers}) {
        Stop(
            std::format("{}: a region of {} x {} x {} at ({}, {}, {}) of level {} ({} x {}), from layer {}, of a "
                        "texture of {} levels and {} layers",
                        function, where.width, where.height, where.depth, where.x, where.y, where.z, part.level,
                        level_width, level_height, base_layer, part.texture->gpu->desc().levels, layers));
    }
    part.layer = base_layer + static_cast<std::uint32_t>(where.z);
    part.rect = {.x = static_cast<std::uint32_t>(where.x),
                 .y = static_cast<std::uint32_t>(where.y),
                 .width = static_cast<std::uint32_t>(where.width),
                 .height = static_cast<std::uint32_t>(where.height)};
    return part;
}

// Copies a region of one texture to a region of another, scaling and converting as a blit: each a
// part of its texture (PartOf; a view's format must be the texture's, as a blit converts between
// formats). NVN_COPY_FLAGS_LINEAR_FILTER_BIT (1) filters linearly; NVN_COPY_FLAGS_MIRROR_Y_BIT (8)
// lands the source's rows in the opposite order (docs/notes/nvn-abi.md); no other flag is handled.
void CommandBufferCopyTextureToTexture(Nvn& nvn, Address buffer, Address source, Address source_view,
                                       Address source_region, Address destination, Address destination_view,
                                       Address destination_region, std::int32_t flags) {
    constexpr std::string_view kFunction = "nvnCommandBufferCopyTextureToTexture";
    constexpr std::int32_t kLinearFilter = 1;
    constexpr std::int32_t kMirrorY = 8;
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    if ((flags & ~(kLinearFilter | kMirrorY)) != 0) {
        Stop(std::format("{}: copy flags {:#x} are not handled yet", kFunction, flags));
    }
    const TexturePart from = PartOf(state, source, source_view, source_region, true, kFunction);
    const TexturePart to = PartOf(state, destination, destination_view, destination_region, true, kFunction);
    list.commands.emplace_back(gpu::BlitTexture{.source = from.texture->gpu,
                                                .from = from.rect,
                                                .destination = to.texture->gpu,
                                                .to = to.rect,
                                                .linear = (flags & kLinearFilter) != 0,
                                                .from_level = from.level,
                                                .from_layer = from.layer,
                                                .to_level = to.level,
                                                .to_layer = to.layer,
                                                .mirror_y = (flags & kMirrorY) != 0});
}
// Resolves a multisampled texture into one of the same size with a sample a texel: what a blit of all
// of it does (a copy, where the source has one sample too).
void CommandBufferDownsample(Nvn& nvn, Address buffer, Address source, Address destination) {
    constexpr std::string_view kFunction = "nvnCommandBufferDownsample";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    const Texture& from = state.Get<Texture>(Kind::kTexture, source, kFunction);
    const Texture& to = state.Get<Texture>(Kind::kTexture, destination, kFunction);
    if (from.settings.width != to.settings.width || from.settings.height != to.settings.height) {
        Stop(std::format("{}: a texture of {} x {} into one of {} x {}", kFunction, from.settings.width,
                         from.settings.height, to.settings.width, to.settings.height));
    }
    const gpu::Rect whole{.width = from.settings.width, .height = from.settings.height};
    list.commands.emplace_back(
        gpu::BlitTexture{.source = from.gpu, .from = whole, .destination = to.gpu, .to = whole, .linear = false});
}
// The command buffer's copy strides: the buffer side of the copies between buffers and textures
// recorded after, rows (and images) that many bytes apart; 0 packs them.
void CommandBufferSetCopyRowStride(Nvn& nvn, Address buffer, std::int64_t stride) {
    constexpr std::string_view kFunction = "nvnCommandBufferSetCopyRowStride";
    const Lock lock(StateOf(nvn).mutex);
    if (stride < 0) {
        Stop(std::format("{}: a stride of {}", kFunction, stride));
    }
    StateOf(nvn).Get<CommandBuffer>(Kind::kCommandBuffer, buffer, kFunction).copy_row_stride = stride;
}
void CommandBufferSetCopyImageStride(Nvn& nvn, Address buffer, std::int64_t stride) {
    constexpr std::string_view kFunction = "nvnCommandBufferSetCopyImageStride";
    const Lock lock(StateOf(nvn).mutex);
    if (stride < 0) {
        Stop(std::format("{}: a stride of {}", kFunction, stride));
    }
    StateOf(nvn).Get<CommandBuffer>(Kind::kCommandBuffer, buffer, kFunction).copy_image_stride = stride;
}
std::int64_t CommandBufferGetCopyRowStride(Nvn& nvn, Address buffer) {
    const Lock lock(StateOf(nvn).mutex);
    return StateOf(nvn)
        .Get<CommandBuffer>(Kind::kCommandBuffer, buffer, "nvnCommandBufferGetCopyRowStride")
        .copy_row_stride;
}
std::int64_t CommandBufferGetCopyImageStride(Nvn& nvn, Address buffer) {
    const Lock lock(StateOf(nvn).mutex);
    return StateOf(nvn)
        .Get<CommandBuffer>(Kind::kCommandBuffer, buffer, "nvnCommandBufferGetCopyImageStride")
        .copy_image_stride;
}

// A copy between a buffer and a part of a texture (PartOf), and the buffer's rows as texels apart
// (0: packed), from the command buffer's row stride, which must hold whole texels and at least a
// row.
struct BufferCopy {
    const Texture* texture = nullptr;
    gpu::Rect rect{};
    std::uint32_t level = 0;
    std::uint32_t layer = 0;
    std::uint32_t row_length = 0;
    State::PoolOffset buffer{};
};
BufferCopy BufferCopyOf(State& state, Address commands, Address texture, Address view, Address region, Address address,
                        std::int32_t flags, std::string_view function) {
    const CommandBuffer& recording = state.Get<CommandBuffer>(Kind::kCommandBuffer, commands, function);
    if (flags != 0) {
        Stop(std::format("{}: copy flags ({:#x}) are not handled yet", function, flags));
    }
    const TexturePart part = PartOf(state, texture, view, region, false, function);
    BufferCopy copy{.texture = part.texture, .rect = part.rect, .level = part.level, .layer = part.layer};
    const FormatInfo& format = FormatOf(copy.texture->settings.format, function);
    const std::uint64_t row_bytes = std::uint64_t{format.bytes} * copy.rect.width;
    const auto stride = static_cast<std::uint64_t>(recording.copy_row_stride);
    if (stride != 0 && (stride % format.bytes != 0 || stride < row_bytes || stride / format.bytes > 0xFFFF'FFFFU)) {
        Stop(std::format("{}: rows of {:#x} bytes {:#x} bytes apart, in texels of {} bytes", function, row_bytes,
                         stride, format.bytes));
    }
    copy.row_length = static_cast<std::uint32_t>(stride / format.bytes);
    const std::uint64_t pitch = stride != 0 ? stride : row_bytes;
    const std::uint64_t size = (pitch * (copy.rect.height - 1)) + row_bytes;
    copy.buffer = state.PoolAt(address, size, function);
    return copy;
}

void CommandBufferCopyTextureToBuffer(Nvn& nvn, Address buffer, Address texture, Address view, Address region,
                                      Address destination, std::int32_t flags) {
    constexpr std::string_view kFunction = "nvnCommandBufferCopyTextureToBuffer";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    BufferCopy copy = BufferCopyOf(state, buffer, texture, view, region, destination, flags, kFunction);
    list.commands.emplace_back(gpu::CopyTextureToBuffer{.texture = copy.texture->gpu,
                                                        .x = copy.rect.x,
                                                        .y = copy.rect.y,
                                                        .width = copy.rect.width,
                                                        .height = copy.rect.height,
                                                        .pool = std::move(copy.buffer.pool),
                                                        .offset = copy.buffer.offset,
                                                        .row_length = copy.row_length,
                                                        .level = copy.level,
                                                        .layer = copy.layer});
}
void CommandBufferCopyBufferToTexture(Nvn& nvn, Address buffer, Address source, Address texture, Address view,
                                      Address region, std::int32_t flags) {
    constexpr std::string_view kFunction = "nvnCommandBufferCopyBufferToTexture";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    BufferCopy copy = BufferCopyOf(state, buffer, texture, view, region, source, flags, kFunction);
    list.commands.emplace_back(gpu::CopyBufferToTexture{.pool = std::move(copy.buffer.pool),
                                                        .offset = copy.buffer.offset,
                                                        .row_length = copy.row_length,
                                                        .texture = copy.texture->gpu,
                                                        .x = copy.rect.x,
                                                        .y = copy.rect.y,
                                                        .width = copy.rect.width,
                                                        .height = copy.rect.height,
                                                        .level = copy.level,
                                                        .layer = copy.layer});
}
void CommandBufferBarrier(Nvn& nvn, Address buffer, std::int32_t /*barriers*/) {
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, "nvnCommandBufferBarrier").commands.emplace_back(gpu::Barrier{});
}
void CommandBufferCallCommands(Nvn& nvn, Address buffer, std::int32_t count, Address handles) {
    constexpr std::string_view kFunction = "nvnCommandBufferCallCommands";
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    gpu::CommandList& list = Recording(state, buffer, kFunction);
    for (std::int32_t i = 0; i < count; ++i) {
        const auto handle = Load<std::uint64_t>(handles + (8 * static_cast<std::uint64_t>(i)));
        const auto found = state.lists.find(handle);
        if (found == state.lists.end()) {
            Stop(std::format("{}: {:#x} is not a recorded command list", kFunction, handle));
        }
        list.commands.emplace_back(gpu::Call{.list = found->second});
    }
}

// ---- State objects: plain data in the game's memory (layouts Biwa's, docs/notes/nvn-abi.md)

// NVNblendState (8 bytes): 0x0 the colour target, 0x1-0x4 the source and destination functions of
// colour, then of alpha, 0x5 the colour equation (low 4 bits) and the alpha equation, 0x6 the
// advanced mode, 0x7 the advanced overlap (bits 0-1), premultiplied source (bit 2) and normalized
// destination (bit 3). Every NVNblendFunc, equation and mode fits a byte.
constexpr std::uint8_t kBlendFuncOne = 2;
constexpr std::uint8_t kBlendFuncZero = 1;
constexpr std::uint8_t kBlendEquationAdd = 1;
constexpr std::uint8_t kBlendPremultipliedSource = 4;
constexpr std::uint8_t kBlendNormalizedDestination = 8;

std::uint8_t BlendByte(std::int32_t value, std::string_view function) {
    if (value < 0 || value > 0xFF) {
        Stop(std::format("{}: value {} is not an NVN blend setting", function, value));
    }
    return static_cast<std::uint8_t>(value);
}
void BlendStateSetDefaults(Nvn& /*nvn*/, Address state) {
    Store(state, std::array<std::uint8_t, 8>{0, kBlendFuncOne, kBlendFuncZero, kBlendFuncOne, kBlendFuncZero,
                                             kBlendEquationAdd | (kBlendEquationAdd << 4), 0,
                                             kBlendPremultipliedSource | kBlendNormalizedDestination});
}
void BlendStateSetBlendTarget(Nvn& /*nvn*/, Address state, std::int32_t target) {
    Store(state, BlendByte(target, "nvnBlendStateSetBlendTarget"));
}
std::int32_t BlendStateGetBlendTarget(Nvn& /*nvn*/, Address state) { return Load<std::uint8_t>(state); }
void BlendStateSetBlendFunc(Nvn& /*nvn*/, Address state, std::int32_t source, std::int32_t destination,
                            std::int32_t source_alpha, std::int32_t destination_alpha) {
    constexpr std::string_view kFunction = "nvnBlendStateSetBlendFunc";
    Store(state + 0x1,
          std::array<std::uint8_t, 4>{BlendByte(source, kFunction), BlendByte(destination, kFunction),
                                      BlendByte(source_alpha, kFunction), BlendByte(destination_alpha, kFunction)});
}
void BlendStateGetBlendFunc(Nvn& /*nvn*/, Address state, Address source, Address destination, Address source_alpha,
                            Address destination_alpha) {
    const auto functions = Load<std::array<std::uint8_t, 4>>(state + 0x1);
    Store(source, std::int32_t{functions[0]});
    Store(destination, std::int32_t{functions[1]});
    Store(source_alpha, std::int32_t{functions[2]});
    Store(destination_alpha, std::int32_t{functions[3]});
}
void BlendStateSetBlendEquation(Nvn& /*nvn*/, Address state, std::int32_t color, std::int32_t alpha) {
    if (color < 0 || color > 0xF || alpha < 0 || alpha > 0xF) {
        Stop(std::format("nvnBlendStateSetBlendEquation: equations {} and {}", color, alpha));
    }
    Store(state + 0x5, static_cast<std::uint8_t>(color | (alpha << 4)));
}
void BlendStateGetBlendEquation(Nvn& /*nvn*/, Address state, Address color, Address alpha) {
    const auto equations = Load<std::uint8_t>(state + 0x5);
    Store(color, static_cast<std::int32_t>(equations & 0xF));
    Store(alpha, static_cast<std::int32_t>(equations >> 4));
}
void BlendStateSetAdvancedMode(Nvn& /*nvn*/, Address state, std::int32_t mode) {
    Store(state + 0x6, BlendByte(mode, "nvnBlendStateSetAdvancedMode"));
}
std::int32_t BlendStateGetAdvancedMode(Nvn& /*nvn*/, Address state) { return Load<std::uint8_t>(state + 0x6); }
void BlendStateSetAdvancedOverlap(Nvn& /*nvn*/, Address state, std::int32_t overlap) {
    if (overlap < 0 || overlap > 3) {
        Stop(std::format("nvnBlendStateSetAdvancedOverlap: overlap {}", overlap));
    }
    Store(state + 0x7,
          static_cast<std::uint8_t>((Load<std::uint8_t>(state + 0x7) & ~3U) | static_cast<unsigned>(overlap)));
}
std::int32_t BlendStateGetAdvancedOverlap(Nvn& /*nvn*/, Address state) { return Load<std::uint8_t>(state + 0x7) & 3; }
template <std::uint8_t kBit>
void BlendStateSetAdvancedFlag(Nvn& /*nvn*/, Address state, std::int32_t enable) {
    const auto flags = Load<std::uint8_t>(state + 0x7);
    Store(state + 0x7, static_cast<std::uint8_t>(enable != 0 ? flags | kBit : flags & ~kBit));
}
template <std::uint8_t kBit>
std::int32_t BlendStateGetAdvancedFlag(Nvn& /*nvn*/, Address state) {
    return (Load<std::uint8_t>(state + 0x7) & kBit) != 0 ? 1 : 0;
}

// NVNpolygonState (4 bytes): 0x0 the faces culled, 0x1 the front face, 0x2 the polygon mode, 0x3
// the polygon offset enables (bits: point, line, fill).
constexpr std::uint8_t kFrontFaceCcw = 1;
constexpr std::uint8_t kPolygonModeFill = 2;

std::uint8_t PolygonByte(std::int32_t value, std::int32_t most, std::string_view function) {
    if (value < 0 || value > most) {
        Stop(std::format("{}: value {}", function, value));
    }
    return static_cast<std::uint8_t>(value);
}
void PolygonStateSetDefaults(Nvn& /*nvn*/, Address state) {
    Store(state, std::array<std::uint8_t, 4>{0, kFrontFaceCcw, kPolygonModeFill, 0});
}
void PolygonStateSetCullFace(Nvn& /*nvn*/, Address state, std::int32_t face) {
    Store(state, PolygonByte(face, 3, "nvnPolygonStateSetCullFace"));
}
std::int32_t PolygonStateGetCullFace(Nvn& /*nvn*/, Address state) { return Load<std::uint8_t>(state); }
void PolygonStateSetFrontFace(Nvn& /*nvn*/, Address state, std::int32_t face) {
    Store(state + 0x1, PolygonByte(face, 1, "nvnPolygonStateSetFrontFace"));
}
std::int32_t PolygonStateGetFrontFace(Nvn& /*nvn*/, Address state) { return Load<std::uint8_t>(state + 0x1); }
void PolygonStateSetPolygonMode(Nvn& /*nvn*/, Address state, std::int32_t mode) {
    Store(state + 0x2, PolygonByte(mode, 2, "nvnPolygonStateSetPolygonMode"));
}
std::int32_t PolygonStateGetPolygonMode(Nvn& /*nvn*/, Address state) { return Load<std::uint8_t>(state + 0x2); }
void PolygonStateSetPolygonOffsetEnables(Nvn& /*nvn*/, Address state, std::int32_t enables) {
    Store(state + 0x3, PolygonByte(enables, 7, "nvnPolygonStateSetPolygonOffsetEnables"));
}
std::int32_t PolygonStateGetPolygonOffsetEnables(Nvn& /*nvn*/, Address state) {
    return Load<std::uint8_t>(state + 0x3);
}

// NVNmultisampleState (0x18 bytes): flags at 0x0 multisampling, 0x1 alpha to coverage, 0x2 its
// dither, 0x3 coverage to colour, 0x4 sample locations, 0x5 the sample locations grid; 0x6 the
// coverage modulation mode; ints at 0x8 samples, 0xC raster samples, 0x10 the coverage-to-colour
// output. (Programmable sample locations, a table of floats, are not handled yet.)
template <Address kAt>
void MultisampleFlagSet(Nvn& /*nvn*/, Address state, std::int32_t enable) {
    Store(state + kAt, static_cast<std::uint8_t>(enable != 0 ? 1 : 0));
}
template <Address kAt>
std::int32_t MultisampleFlagGet(Nvn& /*nvn*/, Address state) {
    return Load<std::uint8_t>(state + kAt);
}
template <Address kAt>
void MultisampleIntSet(Nvn& /*nvn*/, Address state, std::int32_t value) {
    Store(state + kAt, value);
}
template <Address kAt>
std::int32_t MultisampleIntGet(Nvn& /*nvn*/, Address state) {
    return Load<std::int32_t>(state + kAt);
}
void MultisampleStateSetDefaults(Nvn& /*nvn*/, Address state) {
    Zero(state, 0x18);
    Store(state, std::uint8_t{1});        // multisampling on
    Store(state + 0x2, std::uint8_t{1});  // alpha to coverage dithers (when on)
}
void MultisampleStateSetCoverageModulationMode(Nvn& /*nvn*/, Address state, std::int32_t mode) {
    if (mode < 0 || mode > 3) {
        Stop(std::format("nvnMultisampleStateSetCoverageModulationMode: mode {}", mode));
    }
    Store(state + 0x6, static_cast<std::uint8_t>(mode));
}
std::int32_t MultisampleStateGetCoverageModulationMode(Nvn& /*nvn*/, Address state) {
    return Load<std::uint8_t>(state + 0x6);
}

// NVNcolorState (4 bytes): bit i, blending of colour target i; the logic op and the alpha test's
// function in the next two bytes, each as its difference from the default (NVNlogicOp COPY 3 and
// NVNalphaFunc ALWAYS 8, which change nothing drawn).
constexpr std::uint8_t kLogicOpCopy = 3;
constexpr std::uint8_t kAlphaFuncAlways = 8;
void ColorStateSetDefaults(Nvn& /*nvn*/, Address state) { Store(state, std::uint32_t{0}); }
void ColorStateSetLogicOp(Nvn& /*nvn*/, Address state, std::int32_t op) {
    if (op < 0 || op > 15) {
        Stop(std::format("nvnColorStateSetLogicOp: logic op {}", op));
    }
    Store(state + 0x1, static_cast<std::uint8_t>(static_cast<std::uint8_t>(op) ^ kLogicOpCopy));
}
void ColorStateSetAlphaTest(Nvn& /*nvn*/, Address state, std::int32_t function) {
    if (function < 1 || function > 8) {
        Stop(std::format("nvnColorStateSetAlphaTest: alpha function {}", function));
    }
    Store(state + 0x2, static_cast<std::uint8_t>(static_cast<std::uint8_t>(function) ^ kAlphaFuncAlways));
}
void ColorStateSetBlendEnable(Nvn& /*nvn*/, Address state, std::int32_t index, std::int32_t enable) {
    const std::uint32_t bit = 1U << (static_cast<std::uint32_t>(index) & 7);
    const auto bits = Load<std::uint32_t>(state);
    Store(state, enable != 0 ? bits | bit : bits & ~bit);
}
std::int32_t ColorStateGetBlendEnable(Nvn& /*nvn*/, Address state, std::int32_t index) {
    return static_cast<std::int32_t>((Load<std::uint32_t>(state) >> (static_cast<std::uint32_t>(index) & 7)) & 1);
}

// NVNchannelMaskState (4 bytes): 4 bits for each colour target, red in the lowest.
void ChannelMaskStateSetDefaults(Nvn& /*nvn*/, Address state) { Store(state, ~std::uint32_t{0}); }
void ChannelMaskStateSetChannelMask(Nvn& /*nvn*/, Address state, std::int32_t index, std::int32_t r, std::int32_t g,
                                    std::int32_t b, std::int32_t a) {
    const std::uint32_t shift = 4 * (static_cast<std::uint32_t>(index) & 7);
    const std::uint32_t mask = (r != 0 ? 1U : 0U) | (g != 0 ? 2U : 0U) | (b != 0 ? 4U : 0U) | (a != 0 ? 8U : 0U);
    Store(state, (Load<std::uint32_t>(state) & ~(0xFU << shift)) | (mask << shift));
}
void ChannelMaskStateGetChannelMask(Nvn& /*nvn*/, Address state, std::int32_t index, Address r, Address g, Address b,
                                    Address a) {
    const std::uint32_t mask = (Load<std::uint32_t>(state) >> (4 * (static_cast<std::uint32_t>(index) & 7))) & 0xF;
    Store(r, static_cast<std::int32_t>(mask & 1));
    Store(g, static_cast<std::int32_t>((mask >> 1) & 1));
    Store(b, static_cast<std::int32_t>((mask >> 2) & 1));
    Store(a, static_cast<std::int32_t>((mask >> 3) & 1));
}

// NVNdepthStencilState (8 bytes): 0x0 depth test, 0x1 depth write, 0x2 the depth function, 0x3
// stencil test; then nibbles, low first: 0x4 the front and back stencil functions, 0x5 the front
// fail and depth-fail ops, 0x6 the front depth-pass and back fail ops, 0x7 the back depth-fail and
// depth-pass ops. NVNdepthFunc, NVNstencilFunc and NVNstencilOp all lie in 1..8.
constexpr std::uint8_t kDepthFuncLess = 2;
constexpr std::uint8_t kStencilFuncAlways = 8;
constexpr std::uint8_t kStencilOpKeep = 1;
constexpr std::int32_t kFaceFront = 1;
constexpr std::int32_t kFaceBack = 2;

// A stencil setting as a nibble: 1..8, else a stop.
std::uint8_t StencilNibble(std::int32_t value, std::string_view function) {
    if (value < 1 || value > 8) {
        Stop(std::format("{}: value {} is not an NVN stencil function or op", function, value));
    }
    return static_cast<std::uint8_t>(value);
}
// The faces a setter changes: front, back or both; a getter's face must be one of them.
std::int32_t StencilFaces(std::int32_t face, std::string_view function) {
    if (face < kFaceFront || face > (kFaceFront | kFaceBack)) {
        Stop(std::format("{}: face {}", function, face));
    }
    return face;
}
// Nibble `index` (0 = 0x4's low, 7 = 0x7's high) of the state.
std::uint8_t StencilGet(Address state, unsigned index) {
    return static_cast<std::uint8_t>((Load<std::uint32_t>(state + 0x4) >> (4 * index)) & 0xF);
}
void StencilSet(Address state, unsigned index, std::uint8_t value) {
    const std::uint32_t shift = 4 * index;
    Store(state + 0x4, (Load<std::uint32_t>(state + 0x4) & ~(0xFU << shift)) | (std::uint32_t{value} << shift));
}

void DepthStencilStateSetDefaults(Nvn& /*nvn*/, Address state) {
    Store(state, std::array<std::uint8_t, 4>{0, 1, kDepthFuncLess, 0});
    for (unsigned index = 0; index < 2; ++index) {
        StencilSet(state, index, kStencilFuncAlways);
    }
    for (unsigned index = 2; index < 8; ++index) {
        StencilSet(state, index, kStencilOpKeep);
    }
}
void DepthStencilStateSetDepthTestEnable(Nvn& /*nvn*/, Address state, std::int32_t enable) {
    Store(state, static_cast<std::uint8_t>(enable != 0 ? 1 : 0));
}
std::int32_t DepthStencilStateGetDepthTestEnable(Nvn& /*nvn*/, Address state) { return Load<std::uint8_t>(state); }
void DepthStencilStateSetDepthWriteEnable(Nvn& /*nvn*/, Address state, std::int32_t enable) {
    Store(state + 0x1, static_cast<std::uint8_t>(enable != 0 ? 1 : 0));
}
std::int32_t DepthStencilStateGetDepthWriteEnable(Nvn& /*nvn*/, Address state) {
    return Load<std::uint8_t>(state + 0x1);
}
void DepthStencilStateSetDepthFunc(Nvn& /*nvn*/, Address state, std::int32_t function) {
    Store(state + 0x2, StencilNibble(function, "nvnDepthStencilStateSetDepthFunc"));
}
std::int32_t DepthStencilStateGetDepthFunc(Nvn& /*nvn*/, Address state) { return Load<std::uint8_t>(state + 0x2); }
void DepthStencilStateSetStencilTestEnable(Nvn& /*nvn*/, Address state, std::int32_t enable) {
    Store(state + 0x3, static_cast<std::uint8_t>(enable != 0 ? 1 : 0));
}
std::int32_t DepthStencilStateGetStencilTestEnable(Nvn& /*nvn*/, Address state) {
    return Load<std::uint8_t>(state + 0x3);
}
void DepthStencilStateSetStencilFunc(Nvn& /*nvn*/, Address state, std::int32_t face, std::int32_t function) {
    constexpr std::string_view kFunction = "nvnDepthStencilStateSetStencilFunc";
    const std::int32_t faces = StencilFaces(face, kFunction);
    const std::uint8_t value = StencilNibble(function, kFunction);
    if ((faces & kFaceFront) != 0) {
        StencilSet(state, 0, value);
    }
    if ((faces & kFaceBack) != 0) {
        StencilSet(state, 1, value);
    }
}
std::int32_t DepthStencilStateGetStencilFunc(Nvn& /*nvn*/, Address state, std::int32_t face) {
    return StencilGet(state, StencilFaces(face, "nvnDepthStencilStateGetStencilFunc") == kFaceBack ? 1 : 0);
}
void DepthStencilStateSetStencilOp(Nvn& /*nvn*/, Address state, std::int32_t face, std::int32_t fail,
                                   std::int32_t depth_fail, std::int32_t depth_pass) {
    constexpr std::string_view kFunction = "nvnDepthStencilStateSetStencilOp";
    const std::int32_t faces = StencilFaces(face, kFunction);
    const std::array<std::uint8_t, 3> ops = {StencilNibble(fail, kFunction), StencilNibble(depth_fail, kFunction),
                                             StencilNibble(depth_pass, kFunction)};
    for (unsigned i = 0; i < 3; ++i) {
        if ((faces & kFaceFront) != 0) {
            StencilSet(state, 2 + i, ops[i]);
        }
        if ((faces & kFaceBack) != 0) {
            StencilSet(state, 5 + i, ops[i]);
        }
    }
}
void DepthStencilStateGetStencilOp(Nvn& /*nvn*/, Address state, std::int32_t face, Address fail, Address depth_fail,
                                   Address depth_pass) {
    const unsigned first = StencilFaces(face, "nvnDepthStencilStateGetStencilOp") == kFaceBack ? 5 : 2;
    Store(fail, std::int32_t{StencilGet(state, first)});
    Store(depth_fail, std::int32_t{StencilGet(state, first + 1)});
    Store(depth_pass, std::int32_t{StencilGet(state, first + 2)});
}

// NVNvertexAttribState (4 bytes): format in bits 0-11, stream in 12-16, relative offset in 17-31.
void VertexAttribStateSetDefaults(Nvn& /*nvn*/, Address state) { Store(state, std::uint32_t{0}); }
void VertexAttribStateSetFormat(Nvn& /*nvn*/, Address state, std::int32_t format, std::int64_t offset) {
    const auto bits = Load<std::uint32_t>(state);
    Store(state, (bits & (0x1FU << 12)) | (static_cast<std::uint32_t>(format) & 0xFFF) |
                     (static_cast<std::uint32_t>(offset) << 17));
}
void VertexAttribStateGetFormat(Nvn& /*nvn*/, Address state, Address format, Address offset) {
    const auto bits = Load<std::uint32_t>(state);
    Store(format, static_cast<std::int32_t>(bits & 0xFFF));
    Store(offset, static_cast<std::int64_t>(bits >> 17));
}
void VertexAttribStateSetStreamIndex(Nvn& /*nvn*/, Address state, std::int32_t stream) {
    Store(state, (Load<std::uint32_t>(state) & ~(0x1FU << 12)) | ((static_cast<std::uint32_t>(stream) & 0x1F) << 12));
}
std::int32_t VertexAttribStateGetStreamIndex(Nvn& /*nvn*/, Address state) {
    return static_cast<std::int32_t>((Load<std::uint32_t>(state) >> 12) & 0x1F);
}

// NVNvertexStreamState (8 bytes): 0x0 stride, 0x4 divisor.
void VertexStreamStateSetDefaults(Nvn& /*nvn*/, Address state) { Store(state, std::uint64_t{0}); }
void VertexStreamStateSetStride(Nvn& /*nvn*/, Address state, std::int64_t stride) {
    Store(state, static_cast<std::uint32_t>(stride));
}
std::int64_t VertexStreamStateGetStride(Nvn& /*nvn*/, Address state) { return Load<std::uint32_t>(state); }
void VertexStreamStateSetDivisor(Nvn& /*nvn*/, Address state, std::int32_t divisor) { Store(state + 0x4, divisor); }
std::int32_t VertexStreamStateGetDivisor(Nvn& /*nvn*/, Address state) { return Load<std::int32_t>(state + 0x4); }

// Binding the state objects, read as they are laid out above.
// An NVNblendFunc as the GPU's factor (ZERO 1 … SRC_ALPHA_SATURATE 11, the constant colour's 0x61
// to 0x64); the second source's (0x10 to 0x13) stop: dual-source blending is not drawn yet.
gpu::BlendFactor BlendFactorOf(std::uint8_t function, std::string_view where) {
    using gpu::BlendFactor;
    constexpr std::array<BlendFactor, 11> kFactors = {BlendFactor::kZero,
                                                      BlendFactor::kOne,
                                                      BlendFactor::kSrcColor,
                                                      BlendFactor::kOneMinusSrcColor,
                                                      BlendFactor::kSrcAlpha,
                                                      BlendFactor::kOneMinusSrcAlpha,
                                                      BlendFactor::kDstAlpha,
                                                      BlendFactor::kOneMinusDstAlpha,
                                                      BlendFactor::kDstColor,
                                                      BlendFactor::kOneMinusDstColor,
                                                      BlendFactor::kSrcAlphaSaturate};
    constexpr std::array<BlendFactor, 4> kConstants = {BlendFactor::kConstantColor, BlendFactor::kOneMinusConstantColor,
                                                       BlendFactor::kConstantAlpha,
                                                       BlendFactor::kOneMinusConstantAlpha};
    if (function >= 1 && function <= kFactors.size()) {
        return kFactors.at(function - 1U);
    }
    if (function >= 0x61 && function <= 0x64) {
        return kConstants.at(function - 0x61U);
    }
    Stop(std::format("{}: blend function {:#x} is not drawn yet", where, function));
}
// An NVNblendEquation (ADD 1, SUB 2, REVERSE_SUB 3, MIN 4, MAX 5) as the GPU's operation.
gpu::BlendOp BlendOpOf(std::uint8_t equation, std::string_view where) {
    if (equation < 1 || equation > 5) {
        Stop(std::format("{}: blend equation {}", where, equation));
    }
    return static_cast<gpu::BlendOp>(equation - 1);
}
// How a colour target blends, while the colour state has its blending on; advanced blend modes
// are not drawn yet.
void CommandBufferBindBlendState(Nvn& nvn, Address buffer, Address state) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindBlendState";
    const auto bytes = Load<std::array<std::uint8_t, 8>>(state);
    Unsupported(nvn, buffer, bytes[6] != 0, kFunction, "advanced blend modes");
    if (bytes[0] >= gpu::kColorTargets) {
        Stop(std::format("{}: colour target {}", kFunction, bytes[0]));
    }
    const gpu::BlendFunction function{.src_color = BlendFactorOf(bytes[1], kFunction),
                                      .dst_color = BlendFactorOf(bytes[2], kFunction),
                                      .color = BlendOpOf(bytes[5] & 0xF, kFunction),
                                      .src_alpha = BlendFactorOf(bytes[3], kFunction),
                                      .dst_alpha = BlendFactorOf(bytes[4], kFunction),
                                      .alpha = BlendOpOf(bytes[5] >> 4, kFunction)};
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, kFunction)
        .commands.emplace_back(gpu::SetBlendFunction{.target = bytes[0], .function = function});
}
// The colour targets blended into, the logic op (NVNlogicOp, GL's order and Vulkan's; COPY, the
// default, changes nothing) and the alpha test's function (NVNalphaFunc, NEVER 1 to ALWAYS 8, the
// default).
void CommandBufferBindColorState(Nvn& nvn, Address buffer, Address state) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindColorState";
    const auto bytes = Load<std::array<std::uint8_t, 4>>(state);
    gpu::SetColorState color{.blended = bytes[0],
                             .alpha_test = static_cast<gpu::CompareOp>((bytes[2] ^ kAlphaFuncAlways) - 1)};
    if (bytes[1] != 0) {
        color.logic_op = static_cast<gpu::LogicOp>(bytes[1] ^ kLogicOpCopy);
    }
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, kFunction).commands.emplace_back(color);
}
void CommandBufferBindChannelMaskState(Nvn& nvn, Address buffer, Address state) {
    const auto bits = Load<std::uint32_t>(state);
    gpu::SetChannelMasks channels;
    for (std::uint32_t i = 0; i < gpu::kColorTargets; ++i) {
        channels.masks.at(i) = static_cast<std::uint8_t>((bits >> (4 * i)) & gpu::SetChannelMasks::kAll);
    }
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, "nvnCommandBufferBindChannelMaskState").commands.emplace_back(channels);
}
// The depth test, write and function, and the stencil test with each face's function and ops
// (NVNdepthFunc and NVNstencilFunc: NEVER = 1 … ALWAYS = 8; NVNstencilOp: KEEP = 1 … DECR_WRAP = 8;
// each in Vulkan's order from 1).
void CommandBufferBindDepthStencilState(Nvn& nvn, Address buffer, Address state) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindDepthStencilState";
    const auto bytes = Load<std::array<std::uint8_t, 4>>(state);
    if (bytes[2] < 1 || bytes[2] > 8) {
        Stop(std::format("{}: depth function {}", kFunction, bytes[2]));
    }
    const auto setting = [&](unsigned index) {
        const std::uint8_t value = StencilGet(state, index);
        if (value < 1 || value > 8) {
            Stop(std::format("{}: stencil setting {} is {}", kFunction, index, value));
        }
        return static_cast<std::uint8_t>(value - 1);
    };
    const auto face = [&](unsigned compare, unsigned ops) {
        return gpu::StencilFace{.compare = static_cast<gpu::CompareOp>(setting(compare)),
                                .fail = static_cast<gpu::StencilOp>(setting(ops)),
                                .depth_fail = static_cast<gpu::StencilOp>(setting(ops + 1)),
                                .pass = static_cast<gpu::StencilOp>(setting(ops + 2))};
    };
    const gpu::SetStencilState stencil{.test = bytes[3] != 0, .front = face(0, 2), .back = face(1, 5)};
    const Lock lock(StateOf(nvn).mutex);
    std::vector<gpu::Command>& commands = Recording(StateOf(nvn), buffer, kFunction).commands;
    commands.emplace_back(gpu::SetDepthState{
        .test = bytes[0] != 0, .write = bytes[1] != 0, .compare = static_cast<gpu::CompareOp>(bytes[2] - 1)});
    commands.emplace_back(stencil);
}
// A face's (NVNface: FRONT 1, BACK 2, FRONT_AND_BACK 3) stencil compare mask (kWhich 0), write
// mask (1) or reference (2).
template <int kWhich>
void CommandBufferSetStencilValue(Nvn& nvn, Address buffer, std::int32_t face, std::int32_t value) {
    constexpr std::string_view kNames[] = {"nvnCommandBufferSetStencilValueMask", "nvnCommandBufferSetStencilMask",
                                           "nvnCommandBufferSetStencilRef"};
    const std::int32_t faces = StencilFaces(face, kNames[kWhich]);
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, kNames[kWhich])
        .commands.emplace_back(gpu::SetStencilValue{.which = static_cast<gpu::SetStencilValue::Which>(kWhich),
                                                    .front = (faces & kFaceFront) != 0,
                                                    .back = (faces & kFaceBack) != 0,
                                                    .value = static_cast<std::uint32_t>(value)});
}
// The faces culled (NVNface: NONE 0, FRONT 1, BACK 2, FRONT_AND_BACK 3) and the front face
// (NVNfrontFace: CW 0, CCW 1), as the GPU takes them; polygons other than filled ones and polygon
// offsets are not drawn yet.
void CommandBufferBindPolygonState(Nvn& nvn, Address buffer, Address state) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindPolygonState";
    const auto bytes = Load<std::array<std::uint8_t, 4>>(state);
    Unsupported(nvn, buffer, bytes[2] != kPolygonModeFill, kFunction, "polygons other than filled ones");
    if (bytes[0] > 3 || bytes[1] > 1) {
        Stop(std::format("{}: faces culled {}, front face {}", kFunction, bytes[0], bytes[1]));
    }
    // Polygon offset enables (NVNpolygonOffsetEnable): POINT 1, LINE 2, FILL 4 (points are not drawn).
    constexpr std::uint8_t kOffsetLine = 2;
    constexpr std::uint8_t kOffsetFill = 4;
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, kFunction)
        .commands.emplace_back(gpu::SetCullState{.cull = static_cast<gpu::CullFace>(bytes[0]),
                                                 .front_counter_clockwise = bytes[1] == kFrontFaceCcw,
                                                 .offset = (bytes[3] & kOffsetFill) != 0,
                                                 .offset_lines = (bytes[3] & kOffsetLine) != 0});
}
// Draws have the samples of their targets, whatever the state's say (NVN has them the same). Alpha to
// coverage dithers as the device does. With multisampling off, polygons still cover samples each on
// its own (Vulkan has no such switch): their edges are smooth where the console's would not be.
void CommandBufferBindMultisampleState(Nvn& nvn, Address buffer, Address state) {
    constexpr std::string_view kFunction = "nvnCommandBufferBindMultisampleState";
    const auto flags = Load<std::array<std::uint8_t, 6>>(state);
    Unsupported(nvn, buffer, flags[3] != 0, kFunction, "coverage to colour");
    Unsupported(nvn, buffer, flags[4] != 0, kFunction, "programmable sample locations");
    const auto samples = Load<std::int32_t>(state + 0x8);
    const auto raster = Load<std::int32_t>(state + 0xC);
    Unsupported(nvn, buffer, raster > 1 && raster != samples, kFunction,
                "rasterization at samples other than the targets'");
    const Lock lock(StateOf(nvn).mutex);
    Recording(StateOf(nvn), buffer, kFunction)
        .commands.emplace_back(gpu::SetAlphaToCoverage{.enable = flags[0] != 0 && flags[1] != 0});
}

// What only records commands is not timed (CallTimes), a game calling it tens of thousands of times a
// frame, nor what ends the frame.
consteval bool TimesCalls(std::string_view name) {
    return !name.starts_with("nvnCommandBuffer") && name != "nvnQueuePresentTexture";
}
#define BIWA_NVN(name, function) \
    Function { name, TimesCalls(name) ? BIWA_TIMED(name, function) : &Adapter<&(function)>::Call }
#define BIWA_TIMED(name, function)          \
    +[](BiwaCpu* c, std::uint64_t ret) {    \
        const CallTimer timer(name);        \
        Adapter<&(function)>::Call(c, ret); \
    }

constexpr auto kFunctions = std::to_array<Function>({
    BIWA_NVN("nvnDeviceBuilderSetDefaults", DeviceBuilderSetDefaults),
    BIWA_NVN("nvnDeviceBuilderSetFlags", DeviceBuilderSetFlags),
    BIWA_NVN("nvnDeviceBuilderGetFlags", DeviceBuilderGetFlags),
    BIWA_NVN("nvnDeviceInitialize", DeviceInitialize),
    BIWA_NVN("nvnDeviceFinalize", DeviceFinalize),
    BIWA_NVN("nvnDeviceGetProcAddress", DeviceGetProcAddress),
    BIWA_NVN("nvnDeviceGetInteger", DeviceGetInteger),
    BIWA_NVN("nvnDeviceSetDepthMode", DeviceSetDepthMode),
    BIWA_NVN("nvnDeviceSetWindowOriginMode", DeviceSetWindowOriginMode),
    BIWA_NVN("nvnDeviceGetWindowOriginMode", DeviceGetWindowOriginMode),
    BIWA_NVN("nvnDeviceGetDepthMode", DeviceGetDepthMode),
    BIWA_NVN("nvnDeviceGetTextureHandle", DeviceGetTextureHandle),
    BIWA_NVN("nvnDeviceGetImageHandle", DeviceGetImageHandle),
    BIWA_NVN("nvnQueueBuilderSetDevice", BuilderSetDevice),
    BIWA_NVN("nvnQueueBuilderSetDefaults", BuilderSetDefaults<kBuilderSize>),
    BIWA_NVN("nvnQueueBuilderSetFlags", QueueBuilderSetFlags),
    BIWA_NVN("nvnQueueBuilderSetCommandMemorySize", QueueBuilderSetCommandMemorySize),
    BIWA_NVN("nvnQueueBuilderSetComputeMemorySize", QueueBuilderSetComputeMemorySize),
    BIWA_NVN("nvnQueueBuilderSetControlMemorySize", QueueBuilderSetControlMemorySize),
    BIWA_NVN("nvnQueueBuilderSetQueueMemory", QueueBuilderSetQueueMemory),
    BIWA_NVN("nvnQueueBuilderSetCommandFlushThreshold", QueueBuilderSetCommandFlushThreshold),
    BIWA_NVN("nvnQueueInitialize", QueueInitialize),
    BIWA_NVN("nvnQueueFinalize", QueueFinalize),
    BIWA_NVN("nvnQueueSubmitCommands", QueueSubmitCommands),
    BIWA_NVN("nvnQueueFlush", QueueFlush),
    BIWA_NVN("nvnQueueFinish", QueueFinish),
    BIWA_NVN("nvnQueueFenceSync", QueueFenceSync),
    BIWA_NVN("nvnSyncInitialize", SyncInitialize),
    BIWA_NVN("nvnSyncFinalize", SyncFinalize),
    BIWA_NVN("nvnSyncWait", SyncWait),
    BIWA_NVN("nvnMemoryPoolBuilderSetDevice", BuilderSetDevice),
    BIWA_NVN("nvnMemoryPoolBuilderSetDefaults", BuilderSetDefaults<kBuilderSize>),
    BIWA_NVN("nvnMemoryPoolBuilderSetStorage", MemoryPoolBuilderSetStorage),
    BIWA_NVN("nvnMemoryPoolBuilderSetFlags", MemoryPoolBuilderSetFlags),
    BIWA_NVN("nvnMemoryPoolBuilderGetFlags", MemoryPoolBuilderGetFlags),
    BIWA_NVN("nvnMemoryPoolBuilderGetMemory", MemoryPoolBuilderGetMemory),
    BIWA_NVN("nvnMemoryPoolBuilderGetSize", MemoryPoolBuilderGetSize),
    BIWA_NVN("nvnMemoryPoolInitialize", MemoryPoolInitialize),
    BIWA_NVN("nvnMemoryPoolFinalize", MemoryPoolFinalize),
    BIWA_NVN("nvnMemoryPoolMap", MemoryPoolMap),
    BIWA_NVN("nvnMemoryPoolGetBufferAddress", MemoryPoolGetBufferAddress),
    BIWA_NVN("nvnMemoryPoolGetSize", MemoryPoolGetSize),
    BIWA_NVN("nvnDeviceSetDebugLabel", (SetDebugLabel<Device, Kind::kDevice, kDeviceLabel>)),
    BIWA_NVN("nvnQueueSetDebugLabel", (SetDebugLabel<Queue, Kind::kQueue, kQueueLabel>)),
    BIWA_NVN("nvnWindowSetDebugLabel", (SetDebugLabel<Window, Kind::kWindow, kWindowLabel>)),
    BIWA_NVN("nvnProgramSetDebugLabel", (SetDebugLabel<Program, Kind::kProgram, kProgramLabel>)),
    BIWA_NVN("nvnMemoryPoolSetDebugLabel", (SetDebugLabel<MemoryPool, Kind::kMemoryPool, kMemoryPoolLabel>)),
    BIWA_NVN("nvnTexturePoolSetDebugLabel", (SetDebugLabel<DescriptorPool, Kind::kTexturePool, kTexturePoolLabel>)),
    BIWA_NVN("nvnSamplerPoolSetDebugLabel", (SetDebugLabel<DescriptorPool, Kind::kSamplerPool, kSamplerPoolLabel>)),
    BIWA_NVN("nvnBufferSetDebugLabel", (SetDebugLabel<Buffer, Kind::kBuffer, kBufferLabel>)),
    BIWA_NVN("nvnTextureSetDebugLabel", (SetDebugLabel<Texture, Kind::kTexture, kTextureLabel>)),
    BIWA_NVN("nvnSamplerSetDebugLabel", (SetDebugLabel<Sampler, Kind::kSampler, kSamplerLabel>)),
    BIWA_NVN("nvnCommandBufferSetDebugLabel",
             (SetDebugLabel<CommandBuffer, Kind::kCommandBuffer, kCommandBufferLabel>)),
    BIWA_NVN("nvnSyncSetDebugLabel", (SetDebugLabel<Sync, Kind::kSync, kSyncLabel>)),
    BIWA_NVN("nvnMemoryPoolGetFlags", MemoryPoolGetFlags),
    BIWA_NVN("nvnBufferBuilderSetDevice", BuilderSetDevice),
    BIWA_NVN("nvnBufferBuilderSetDefaults", BuilderSetDefaults<kBuilderSize>),
    BIWA_NVN("nvnBufferBuilderSetStorage", BufferBuilderSetStorage),
    BIWA_NVN("nvnBufferInitialize", BufferInitialize),
    BIWA_NVN("nvnBufferFinalize", BufferFinalize),
    BIWA_NVN("nvnBufferMap", BufferMap),
    BIWA_NVN("nvnBufferGetAddress", BufferGetAddress),
    BIWA_NVN("nvnBufferGetSize", BufferGetSize),
    BIWA_NVN("nvnBufferFlushMappedRange", BufferFlushMappedRange),
    BIWA_NVN("nvnBufferInvalidateMappedRange", BufferInvalidateMappedRange),
    BIWA_NVN("nvnTextureViewSetDefaults", TextureViewSetDefaults),
    BIWA_NVN("nvnTextureViewSetLevels", TextureViewSetLevels),
    BIWA_NVN("nvnTextureViewSetLayers", TextureViewSetLayers),
    BIWA_NVN("nvnTextureViewSetFormat", TextureViewSetFormat),
    BIWA_NVN("nvnTextureViewSetSwizzle", TextureViewSetSwizzle),
    BIWA_NVN("nvnTextureViewSetDepthStencilMode", TextureViewSetDepthStencilMode),
    BIWA_NVN("nvnTextureViewSetTarget", TextureViewSetTarget),
    BIWA_NVN("nvnTextureViewGetLevels", TextureViewGetLevels),
    BIWA_NVN("nvnTextureViewGetLayers", TextureViewGetLayers),
    BIWA_NVN("nvnTextureViewGetFormat", TextureViewGetFormat),
    BIWA_NVN("nvnTextureViewGetSwizzle", TextureViewGetSwizzle),
    BIWA_NVN("nvnTextureViewGetDepthStencilMode", TextureViewGetDepthStencilMode),
    BIWA_NVN("nvnTextureViewGetTarget", TextureViewGetTarget),
    BIWA_NVN("nvnTextureViewCompare", TextureViewCompare),
    BIWA_NVN("nvnTextureBuilderSetDevice", BuilderSetDevice),
    BIWA_NVN("nvnTextureBuilderSetDefaults", TextureBuilderSetDefaults),
    BIWA_NVN("nvnTextureBuilderSetTarget", TextureBuilderSetTarget),
    BIWA_NVN("nvnTextureBuilderSetFormat", TextureBuilderSetFormat),
    BIWA_NVN("nvnTextureBuilderSetSize2D", TextureBuilderSetSize2D),
    BIWA_NVN("nvnTextureBuilderSetSize1D", TextureBuilderSetSize1D),
    BIWA_NVN("nvnTextureBuilderSetSamples", TextureBuilderSetSamples),
    BIWA_NVN("nvnTextureBuilderGetFlags", TextureBuilderGet<&TextureSettings::flags>),
    BIWA_NVN("nvnTextureBuilderGetTarget", TextureBuilderGet<&TextureSettings::target>),
    BIWA_NVN("nvnTextureBuilderGetWidth", TextureBuilderGet<&TextureSettings::width>),
    BIWA_NVN("nvnTextureBuilderGetHeight", TextureBuilderGet<&TextureSettings::height>),
    BIWA_NVN("nvnTextureBuilderGetDepth", TextureBuilderGet<&TextureSettings::depth>),
    BIWA_NVN("nvnTextureBuilderGetLevels", TextureBuilderGet<&TextureSettings::levels>),
    BIWA_NVN("nvnTextureBuilderGetFormat", TextureBuilderGet<&TextureSettings::format>),
    BIWA_NVN("nvnTextureBuilderGetSamples", TextureBuilderGet<&TextureSettings::samples>),
    BIWA_NVN("nvnTextureBuilderGetMemoryPool", TextureBuilderGetMemoryPool),
    BIWA_NVN("nvnTextureBuilderGetMemoryOffset", TextureBuilderGetMemoryOffset),
    BIWA_NVN("nvnTextureBuilderSetSize3D", TextureBuilderSetSize3D),
    BIWA_NVN("nvnTextureBuilderSetWidth", TextureBuilderSetDimension<&TextureSettings::width>),
    BIWA_NVN("nvnTextureBuilderSetHeight", TextureBuilderSetDimension<&TextureSettings::height>),
    BIWA_NVN("nvnTextureBuilderSetDepth", TextureBuilderSetDimension<&TextureSettings::depth>),
    BIWA_NVN("nvnTextureBuilderSetLevels", TextureBuilderSetLevels),
    BIWA_NVN("nvnTextureBuilderSetFlags", TextureBuilderSetFlags),
    BIWA_NVN("nvnTextureBuilderSetPackagedTextureLayout", TextureBuilderSetPackagedTextureLayout),
    BIWA_NVN("nvnTextureBuilderSetStorage", TextureBuilderSetStorage),
    BIWA_NVN("nvnTextureBuilderSetStride", TextureBuilderSetStride),
    BIWA_NVN("nvnTextureBuilderGetStride", TextureBuilderGetStride),
    BIWA_NVN("nvnTextureBuilderSetSwizzle", TextureBuilderSetSwizzle),
    BIWA_NVN("nvnTextureBuilderGetSwizzle", TextureBuilderGetSwizzle),
    BIWA_NVN("nvnTextureBuilderGetStorageSize", TextureBuilderGetStorageSize),
    BIWA_NVN("nvnTextureBuilderGetStorageAlignment", TextureBuilderGetStorageAlignment),
    BIWA_NVN("nvnTextureInitialize", TextureInitialize),
    BIWA_NVN("nvnTextureFinalize", TextureFinalize),
    BIWA_NVN("nvnTextureGetWidth", TextureGetWidth),
    BIWA_NVN("nvnTextureGetZCullStorageSize", TextureGetZCullStorageSize),
    BIWA_NVN("nvnTextureFlushTexels", TextureFlushTexels),
    BIWA_NVN("nvnTextureWriteTexels", TextureWriteTexels),
    BIWA_NVN("nvnTextureWriteTexelsStrided", TextureWriteTexelsStrided),
    BIWA_NVN("nvnTextureGetHeight", TextureGetHeight),
    BIWA_NVN("nvnTextureGetFormat", TextureGetFormat),
    BIWA_NVN("nvnTextureGetSwizzle", TextureGetSwizzle),
    BIWA_NVN("nvnTextureGetDepth", TextureGetDepth),
    BIWA_NVN("nvnTextureGetTarget", TextureGetTarget),
    BIWA_NVN("nvnSamplerBuilderSetDevice", BuilderSetDevice),
    BIWA_NVN("nvnSamplerBuilderSetDefaults", SamplerBuilderSetDefaults),
    BIWA_NVN("nvnSamplerBuilderSetMinMagFilter", SamplerBuilderSetMinMagFilter),
    BIWA_NVN("nvnSamplerBuilderGetMinMagFilter", SamplerBuilderGetMinMagFilter),
    BIWA_NVN("nvnSamplerBuilderSetWrapMode", SamplerBuilderSetWrapMode),
    BIWA_NVN("nvnSamplerBuilderGetWrapMode", SamplerBuilderGetWrapMode),
    BIWA_NVN("nvnSamplerBuilderSetLodClamp", SamplerBuilderSetLodClamp),
    BIWA_NVN("nvnSamplerBuilderGetLodClamp", SamplerBuilderGetLodClamp),
    BIWA_NVN("nvnSamplerBuilderSetLodBias", SamplerBuilderSetFloat<&SamplerSettings::lod_bias>),
    BIWA_NVN("nvnSamplerBuilderGetLodBias", SamplerBuilderGetFloat<&SamplerSettings::lod_bias>),
    BIWA_NVN("nvnSamplerBuilderSetCompare", SamplerBuilderSetCompare),
    BIWA_NVN("nvnSamplerBuilderGetCompare", SamplerBuilderGetCompare),
    BIWA_NVN("nvnSamplerBuilderSetBorderColor", SamplerBuilderSetBorderColor),
    BIWA_NVN("nvnSamplerBuilderSetBorderColori", SamplerBuilderSetBorderColor),
    BIWA_NVN("nvnSamplerBuilderSetBorderColorui", SamplerBuilderSetBorderColor),
    BIWA_NVN("nvnSamplerBuilderGetBorderColor", SamplerBuilderGetBorderColor),
    BIWA_NVN("nvnSamplerBuilderGetBorderColori", SamplerBuilderGetBorderColor),
    BIWA_NVN("nvnSamplerBuilderGetBorderColorui", SamplerBuilderGetBorderColor),
    BIWA_NVN("nvnSamplerBuilderSetMaxAnisotropy", SamplerBuilderSetFloat<&SamplerSettings::max_anisotropy>),
    BIWA_NVN("nvnSamplerBuilderGetMaxAnisotropy", SamplerBuilderGetFloat<&SamplerSettings::max_anisotropy>),
    BIWA_NVN("nvnSamplerBuilderSetReductionFilter", SamplerBuilderSetReductionFilter),
    BIWA_NVN("nvnSamplerBuilderGetReductionFilter", SamplerBuilderGetReductionFilter),
    BIWA_NVN("nvnSamplerBuilderSetLodSnap", SamplerBuilderSetFloat<&SamplerSettings::lod_snap>),
    BIWA_NVN("nvnSamplerBuilderGetLodSnap", SamplerBuilderGetFloat<&SamplerSettings::lod_snap>),
    BIWA_NVN("nvnSamplerInitialize", SamplerInitialize),
    BIWA_NVN("nvnSamplerFinalize", SamplerFinalize),
    BIWA_NVN("nvnTexturePoolInitialize", TexturePoolInitialize),
    BIWA_NVN("nvnTexturePoolFinalize", TexturePoolFinalize),
    BIWA_NVN("nvnTexturePoolRegisterTexture", TexturePoolRegisterTexture),
    BIWA_NVN("nvnTexturePoolRegisterImage", TexturePoolRegisterImage),
    BIWA_NVN("nvnSamplerPoolInitialize", SamplerPoolInitialize),
    BIWA_NVN("nvnSamplerPoolFinalize", SamplerPoolFinalize),
    BIWA_NVN("nvnSamplerPoolRegisterSampler", SamplerPoolRegisterSampler),
    BIWA_NVN("nvnWindowBuilderSetDevice", BuilderSetDevice),
    BIWA_NVN("nvnWindowBuilderSetDefaults", WindowBuilderSetDefaults),
    BIWA_NVN("nvnWindowBuilderSetTextures", WindowBuilderSetTextures),
    BIWA_NVN("nvnWindowBuilderSetNativeWindow", WindowBuilderSetNativeWindow),
    BIWA_NVN("nvnWindowBuilderSetPresentInterval", WindowBuilderSetPresentInterval),
    BIWA_NVN("nvnWindowSetPresentInterval", WindowSetPresentInterval),
    BIWA_NVN("nvnWindowGetPresentInterval", WindowGetPresentInterval),
    BIWA_NVN("nvnWindowInitialize", WindowInitialize),
    BIWA_NVN("nvnWindowFinalize", WindowFinalize),
    BIWA_NVN("nvnWindowAcquireTexture", WindowAcquireTexture),
    BIWA_NVN("nvnQueueWaitSync", QueueWaitSync),
    BIWA_NVN("nvnQueuePresentTexture", QueuePresentTexture),
    BIWA_NVN("nvnProgramInitialize", ProgramInitialize),
    BIWA_NVN("nvnProgramFinalize", ProgramFinalize),
    BIWA_NVN("nvnProgramSetShaders", ProgramSetShaders),
    BIWA_NVN("nvnProgramSetShadersExt", ProgramSetShadersExt),
    BIWA_NVN("nvnDeviceFinalizeCommandHandle", DeviceFinalizeCommandHandle),
    BIWA_NVN("nvnCommandBufferInitialize", CommandBufferInitialize),
    BIWA_NVN("nvnCommandBufferFinalize", CommandBufferFinalize),
    BIWA_NVN("nvnCommandBufferAddCommandMemory", CommandBufferAddCommandMemory),
    BIWA_NVN("nvnCommandBufferAddControlMemory", CommandBufferAddControlMemory),
    BIWA_NVN("nvnCommandBufferSetMemoryCallback", CommandBufferSetMemoryCallback),
    BIWA_NVN("nvnCommandBufferSetMemoryCallbackData", CommandBufferSetMemoryCallbackData),
    BIWA_NVN("nvnCommandBufferGetMemoryCallback", CommandBufferGetMemoryCallback),
    BIWA_NVN("nvnCommandBufferGetMemoryCallbackData", CommandBufferGetMemoryCallbackData),
    BIWA_NVN("nvnCommandBufferBeginRecording", CommandBufferBeginRecording),
    BIWA_NVN("nvnCommandBufferEndRecording", CommandBufferEndRecording),
    BIWA_NVN("nvnCommandBufferSetRenderTargets", CommandBufferSetRenderTargets),
    BIWA_NVN("nvnCommandBufferClearColor", CommandBufferClearColor),
    BIWA_NVN("nvnCommandBufferClearDepthStencil", CommandBufferClearDepthStencil),
    BIWA_NVN("nvnCommandBufferUpdateUniformBuffer", CommandBufferUpdateUniformBuffer),
    BIWA_NVN("nvnCommandBufferCallCommands", CommandBufferCallCommands),
    BIWA_NVN("nvnCommandBufferCopyTextureToBuffer", CommandBufferCopyTextureToBuffer),
    BIWA_NVN("nvnCommandBufferCopyBufferToTexture", CommandBufferCopyBufferToTexture),
    BIWA_NVN("nvnCommandBufferSetCopyRowStride", CommandBufferSetCopyRowStride),
    BIWA_NVN("nvnCommandBufferSetCopyImageStride", CommandBufferSetCopyImageStride),
    BIWA_NVN("nvnCommandBufferGetCopyRowStride", CommandBufferGetCopyRowStride),
    BIWA_NVN("nvnCommandBufferGetCopyImageStride", CommandBufferGetCopyImageStride),
    BIWA_NVN("nvnCommandBufferBarrier", CommandBufferBarrier),
    BIWA_NVN("nvnCommandBufferBindProgram", CommandBufferBindProgram),
    BIWA_NVN("nvnCommandBufferSetShaderScratchMemory", CommandBufferSetShaderScratchMemory),
    BIWA_NVN("nvnCommandBufferSetTexturePool",
             (CommandBufferSetPool<Kind::kTexturePool, &CommandBuffer::texture_pool, kSetTexturePool>)),
    BIWA_NVN("nvnCommandBufferSetSamplerPool",
             (CommandBufferSetPool<Kind::kSamplerPool, &CommandBuffer::sampler_pool, kSetSamplerPool>)),
    BIWA_NVN("nvnCommandBufferReportCounter", CommandBufferReportCounter),
    BIWA_NVN("nvnCommandBufferClearTexture", CommandBufferClearTexture),
    BIWA_NVN("nvnCommandBufferCopyTextureToTexture", CommandBufferCopyTextureToTexture),
    BIWA_NVN("nvnCommandBufferBindUniformBuffer", CommandBufferBindUniformBuffer),
    BIWA_NVN("nvnCommandBufferSetViewport", CommandBufferSetViewport),
    BIWA_NVN("nvnCommandBufferSetScissor", CommandBufferSetScissor),
    BIWA_NVN("nvnCommandBufferDrawArrays", CommandBufferDrawArrays),
    BIWA_NVN("nvnCommandBufferDrawElements", CommandBufferDrawElements),
    BIWA_NVN("nvnCommandBufferBindTexture", CommandBufferBindTexture),
    BIWA_NVN("nvnCommandBufferBindTextures", CommandBufferBindTextures),
    BIWA_NVN("nvnCommandBufferBindImage", CommandBufferBindImage),
    BIWA_NVN("nvnCommandBufferBindImages", CommandBufferBindImages),
    BIWA_NVN("nvnCommandBufferBindStorageBuffer", CommandBufferBindStorageBuffer),
    BIWA_NVN("nvnCommandBufferBindStorageBuffers", CommandBufferBindStorageBuffers),
    BIWA_NVN("nvnCommandBufferDispatchCompute", CommandBufferDispatchCompute),
    BIWA_NVN("nvnCommandBufferSaveZCullData", CommandBufferSaveZCullData),
    BIWA_NVN("nvnCommandBufferRestoreZCullData", CommandBufferRestoreZCullData),
    BIWA_NVN("nvnCommandBufferDrawElementsBaseVertex", CommandBufferDrawElementsBaseVertex),
    BIWA_NVN("nvnCommandBufferDrawArraysInstanced", CommandBufferDrawArraysInstanced),
    BIWA_NVN("nvnCommandBufferDrawElementsInstanced", CommandBufferDrawElementsInstanced),
    BIWA_NVN("nvnCommandBufferDrawElementsIndirect", CommandBufferDrawElementsIndirect),
    BIWA_NVN("nvnCommandBufferDownsample", CommandBufferDownsample),
    BIWA_NVN("nvnCommandBufferBindVertexAttribState", CommandBufferBindVertexAttribState),
    BIWA_NVN("nvnCommandBufferBindVertexStreamState", CommandBufferBindVertexStreamState),
    BIWA_NVN("nvnCommandBufferBindVertexBuffer", CommandBufferBindVertexBuffer),
    BIWA_NVN("nvnCommandBufferBindVertexBuffers", CommandBufferBindVertexBuffers),
    BIWA_NVN("nvnCommandBufferSetViewports", CommandBufferSetViewports),
    BIWA_NVN("nvnCommandBufferSetScissors", CommandBufferSetScissors),
    BIWA_NVN("nvnCommandBufferSetDepthRange", CommandBufferSetDepthRange),
    BIWA_NVN("nvnCommandBufferSetDepthRanges", CommandBufferSetDepthRanges),
    BIWA_NVN("nvnCommandBufferSetSampleMask", CommandBufferSetSampleMask),
    BIWA_NVN("nvnCommandBufferSetAlphaRef", CommandBufferSetAlphaRef),
    BIWA_NVN("nvnCommandBufferSetPatchSize", CommandBufferSetPatchSize),
    BIWA_NVN("nvnCommandBufferSetDepthBounds", CommandBufferSetDepthBounds),
    BIWA_NVN("nvnCommandBufferSetDepthClamp", CommandBufferSetDepthClamp),
    BIWA_NVN("nvnCommandBufferSetRasterizerDiscard", CommandBufferSetRasterizerDiscard),
    BIWA_NVN("nvnCommandBufferSetConservativeRasterEnable", CommandBufferSetConservativeRasterEnable),
    BIWA_NVN("nvnCommandBufferSetBlendColor", CommandBufferSetBlendColor),
    BIWA_NVN("nvnCommandBufferSetPolygonOffsetClamp", CommandBufferSetPolygonOffsetClamp),
    BIWA_NVN("nvnCommandBufferSetStencilValueMask", CommandBufferSetStencilValue<0>),
    BIWA_NVN("nvnCommandBufferSetStencilMask", CommandBufferSetStencilValue<1>),
    BIWA_NVN("nvnCommandBufferSetStencilRef", CommandBufferSetStencilValue<2>),
    BIWA_NVN("nvnCommandBufferPushDebugGroupStatic", CommandBufferDebugNoteWithIdAnd<kPushDebugGroupStatic>),
    BIWA_NVN("nvnCommandBufferPushDebugGroupDynamic", CommandBufferDebugNoteWithIdAnd<kPushDebugGroupDynamic>),
    BIWA_NVN("nvnCommandBufferPushDebugGroup", CommandBufferDebugNoteWith<kPushDebugGroup>),
    BIWA_NVN("nvnCommandBufferPopDebugGroup", CommandBufferDebugNote<kPopDebugGroup>),
    BIWA_NVN("nvnCommandBufferPopDebugGroupId", CommandBufferDebugNoteWithId<kPopDebugGroupId>),
    BIWA_NVN("nvnCommandBufferInsertDebugMarkerStatic", CommandBufferDebugNoteWithIdAnd<kInsertDebugMarkerStatic>),
    BIWA_NVN("nvnCommandBufferInsertDebugMarkerDynamic", CommandBufferDebugNoteWithIdAnd<kInsertDebugMarkerDynamic>),
    BIWA_NVN("nvnCommandBufferInsertDebugMarker", CommandBufferDebugNoteWith<kInsertDebugMarker>),
    BIWA_NVN("nvnCommandBufferBindBlendState", CommandBufferBindBlendState),
    BIWA_NVN("nvnCommandBufferBindColorState", CommandBufferBindColorState),
    BIWA_NVN("nvnCommandBufferBindChannelMaskState", CommandBufferBindChannelMaskState),
    BIWA_NVN("nvnCommandBufferBindDepthStencilState", CommandBufferBindDepthStencilState),
    BIWA_NVN("nvnCommandBufferBindPolygonState", CommandBufferBindPolygonState),
    BIWA_NVN("nvnCommandBufferBindMultisampleState", CommandBufferBindMultisampleState),
    BIWA_NVN("nvnColorStateSetDefaults", ColorStateSetDefaults),
    BIWA_NVN("nvnColorStateSetBlendEnable", ColorStateSetBlendEnable),
    BIWA_NVN("nvnColorStateGetBlendEnable", ColorStateGetBlendEnable),
    BIWA_NVN("nvnColorStateSetLogicOp", ColorStateSetLogicOp),
    BIWA_NVN("nvnColorStateSetAlphaTest", ColorStateSetAlphaTest),
    BIWA_NVN("nvnChannelMaskStateSetDefaults", ChannelMaskStateSetDefaults),
    BIWA_NVN("nvnChannelMaskStateSetChannelMask", ChannelMaskStateSetChannelMask),
    BIWA_NVN("nvnChannelMaskStateGetChannelMask", ChannelMaskStateGetChannelMask),
    BIWA_NVN("nvnBlendStateSetDefaults", BlendStateSetDefaults),
    BIWA_NVN("nvnBlendStateSetBlendTarget", BlendStateSetBlendTarget),
    BIWA_NVN("nvnBlendStateGetBlendTarget", BlendStateGetBlendTarget),
    BIWA_NVN("nvnBlendStateSetBlendFunc", BlendStateSetBlendFunc),
    BIWA_NVN("nvnBlendStateGetBlendFunc", BlendStateGetBlendFunc),
    BIWA_NVN("nvnBlendStateSetBlendEquation", BlendStateSetBlendEquation),
    BIWA_NVN("nvnBlendStateGetBlendEquation", BlendStateGetBlendEquation),
    BIWA_NVN("nvnBlendStateSetAdvancedMode", BlendStateSetAdvancedMode),
    BIWA_NVN("nvnBlendStateGetAdvancedMode", BlendStateGetAdvancedMode),
    BIWA_NVN("nvnBlendStateSetAdvancedOverlap", BlendStateSetAdvancedOverlap),
    BIWA_NVN("nvnBlendStateGetAdvancedOverlap", BlendStateGetAdvancedOverlap),
    BIWA_NVN("nvnBlendStateSetAdvancedPremultipliedSrc", BlendStateSetAdvancedFlag<kBlendPremultipliedSource>),
    BIWA_NVN("nvnBlendStateGetAdvancedPremultipliedSrc", BlendStateGetAdvancedFlag<kBlendPremultipliedSource>),
    BIWA_NVN("nvnBlendStateSetAdvancedNormalizedDst", BlendStateSetAdvancedFlag<kBlendNormalizedDestination>),
    BIWA_NVN("nvnBlendStateGetAdvancedNormalizedDst", BlendStateGetAdvancedFlag<kBlendNormalizedDestination>),
    BIWA_NVN("nvnPolygonStateSetDefaults", PolygonStateSetDefaults),
    BIWA_NVN("nvnPolygonStateSetCullFace", PolygonStateSetCullFace),
    BIWA_NVN("nvnPolygonStateGetCullFace", PolygonStateGetCullFace),
    BIWA_NVN("nvnPolygonStateSetFrontFace", PolygonStateSetFrontFace),
    BIWA_NVN("nvnPolygonStateGetFrontFace", PolygonStateGetFrontFace),
    BIWA_NVN("nvnPolygonStateSetPolygonMode", PolygonStateSetPolygonMode),
    BIWA_NVN("nvnPolygonStateGetPolygonMode", PolygonStateGetPolygonMode),
    BIWA_NVN("nvnPolygonStateSetPolygonOffsetEnables", PolygonStateSetPolygonOffsetEnables),
    BIWA_NVN("nvnPolygonStateGetPolygonOffsetEnables", PolygonStateGetPolygonOffsetEnables),
    BIWA_NVN("nvnMultisampleStateSetDefaults", MultisampleStateSetDefaults),
    BIWA_NVN("nvnMultisampleStateSetMultisampleEnable", MultisampleFlagSet<0x0>),
    BIWA_NVN("nvnMultisampleStateGetMultisampleEnable", MultisampleFlagGet<0x0>),
    BIWA_NVN("nvnMultisampleStateSetAlphaToCoverageEnable", MultisampleFlagSet<0x1>),
    BIWA_NVN("nvnMultisampleStateGetAlphaToCoverageEnable", MultisampleFlagGet<0x1>),
    BIWA_NVN("nvnMultisampleStateSetAlphaToCoverageDither", MultisampleFlagSet<0x2>),
    BIWA_NVN("nvnMultisampleStateGetAlphaToCoverageDither", MultisampleFlagGet<0x2>),
    BIWA_NVN("nvnMultisampleStateSetCoverageToColorEnable", MultisampleFlagSet<0x3>),
    BIWA_NVN("nvnMultisampleStateGetCoverageToColorEnable", MultisampleFlagGet<0x3>),
    BIWA_NVN("nvnMultisampleStateSetSampleLocationsEnable", MultisampleFlagSet<0x4>),
    BIWA_NVN("nvnMultisampleStateGetSampleLocationsEnable", MultisampleFlagGet<0x4>),
    BIWA_NVN("nvnMultisampleStateSetSampleLocationsGridEnable", MultisampleFlagSet<0x5>),
    BIWA_NVN("nvnMultisampleStateGetSampleLocationsGridEnable", MultisampleFlagGet<0x5>),
    BIWA_NVN("nvnMultisampleStateSetCoverageModulationMode", MultisampleStateSetCoverageModulationMode),
    BIWA_NVN("nvnMultisampleStateGetCoverageModulationMode", MultisampleStateGetCoverageModulationMode),
    BIWA_NVN("nvnMultisampleStateSetSamples", MultisampleIntSet<0x8>),
    BIWA_NVN("nvnMultisampleStateGetSamples", MultisampleIntGet<0x8>),
    BIWA_NVN("nvnMultisampleStateSetRasterSamples", MultisampleIntSet<0xC>),
    BIWA_NVN("nvnMultisampleStateGetRasterSamples", MultisampleIntGet<0xC>),
    BIWA_NVN("nvnMultisampleStateSetCoverageToColorOutput", MultisampleIntSet<0x10>),
    BIWA_NVN("nvnMultisampleStateGetCoverageToColorOutput", MultisampleIntGet<0x10>),
    BIWA_NVN("nvnDepthStencilStateSetDefaults", DepthStencilStateSetDefaults),
    BIWA_NVN("nvnDepthStencilStateSetStencilTestEnable", DepthStencilStateSetStencilTestEnable),
    BIWA_NVN("nvnDepthStencilStateGetStencilTestEnable", DepthStencilStateGetStencilTestEnable),
    BIWA_NVN("nvnDepthStencilStateSetStencilFunc", DepthStencilStateSetStencilFunc),
    BIWA_NVN("nvnDepthStencilStateGetStencilFunc", DepthStencilStateGetStencilFunc),
    BIWA_NVN("nvnDepthStencilStateSetStencilOp", DepthStencilStateSetStencilOp),
    BIWA_NVN("nvnDepthStencilStateGetStencilOp", DepthStencilStateGetStencilOp),
    BIWA_NVN("nvnDepthStencilStateSetDepthTestEnable", DepthStencilStateSetDepthTestEnable),
    BIWA_NVN("nvnDepthStencilStateGetDepthTestEnable", DepthStencilStateGetDepthTestEnable),
    BIWA_NVN("nvnDepthStencilStateSetDepthWriteEnable", DepthStencilStateSetDepthWriteEnable),
    BIWA_NVN("nvnDepthStencilStateGetDepthWriteEnable", DepthStencilStateGetDepthWriteEnable),
    BIWA_NVN("nvnDepthStencilStateSetDepthFunc", DepthStencilStateSetDepthFunc),
    BIWA_NVN("nvnDepthStencilStateGetDepthFunc", DepthStencilStateGetDepthFunc),
    BIWA_NVN("nvnVertexAttribStateSetDefaults", VertexAttribStateSetDefaults),
    BIWA_NVN("nvnVertexAttribStateSetFormat", VertexAttribStateSetFormat),
    BIWA_NVN("nvnVertexAttribStateGetFormat", VertexAttribStateGetFormat),
    BIWA_NVN("nvnVertexAttribStateSetStreamIndex", VertexAttribStateSetStreamIndex),
    BIWA_NVN("nvnVertexAttribStateGetStreamIndex", VertexAttribStateGetStreamIndex),
    BIWA_NVN("nvnVertexStreamStateSetDefaults", VertexStreamStateSetDefaults),
    BIWA_NVN("nvnVertexStreamStateSetStride", VertexStreamStateSetStride),
    BIWA_NVN("nvnVertexStreamStateGetStride", VertexStreamStateGetStride),
    BIWA_NVN("nvnVertexStreamStateSetDivisor", VertexStreamStateSetDivisor),
    BIWA_NVN("nvnVertexStreamStateGetDivisor", VertexStreamStateGetDivisor),
});

#undef BIWA_NVN

}  // namespace

std::span<const Function> Functions() { return kFunctions; }

Result<TextureFacts> TextureFactsOf(Nvn& nvn, std::uint64_t texture) {
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    const Texture* found = state.Find<Texture>(Kind::kTexture, texture);
    if (found == nullptr || !found->gpu) {
        return Failf(Errc::kNotFound, "{:#x} is not an initialized NVNtexture", texture);
    }
    const MemoryPool* pool = state.Find<MemoryPool>(Kind::kMemoryPool, found->settings.pool);
    const std::uint64_t end = pool != nullptr ? pool->storage + pool->size : found->address;
    return TextureFacts{.desc = found->gpu->desc(),
                        .storage = found->address,
                        .pitch = found->gpu->storage() ? found->gpu->storage()->pitch : 0U,
                        .room = end > found->address ? end - found->address : 0};
}

Status WriteTexture(Nvn& nvn, std::uint64_t texture, std::vector<std::byte> texels, std::uint32_t row_length,
                    std::uint32_t width, std::uint32_t height) {
    const Lock lock(StateOf(nvn).mutex);
    State& state = StateOf(nvn);
    const Texture* found = state.Find<Texture>(Kind::kTexture, texture);
    if (found == nullptr || !found->gpu) {
        return Failf(Errc::kNotFound, "{:#x} is not an initialized NVNtexture", texture);
    }
    const gpu::TextureDesc& desc = found->gpu->desc();
    if (width > desc.width || height > desc.height || row_length < width ||
        texels.size() < static_cast<std::size_t>(row_length) * height * gpu::TexelBytes(desc.format)) {
        return Failf(Errc::kInvalidArgument, "{} x {} texels in rows of {} do not fit a {} x {} texture in {} bytes",
                     width, height, row_length, desc.width, desc.height, texels.size());
    }
    auto pool = std::make_shared<gpu::Pool>(texels.size());
    std::memcpy(pool->storage().data(), texels.data(), texels.size());
    auto list = std::make_shared<const gpu::CommandList>(
        gpu::CommandList{.commands = {gpu::CopyBufferToTexture{.pool = std::move(pool),
                                                               .row_length = row_length,
                                                               .texture = found->gpu,
                                                               .width = width,
                                                               .height = height}}});
    if (state.GpuIfAny() == nullptr) {
        return Failf(Errc::kUnsupported, "no GPU device: {}", state.gpu_error);
    }
    return state.submissions->Submit({std::move(list)}, "a movie's frame").transform([](std::uint64_t) {});
}

}  // namespace biwa::rt::nvn
