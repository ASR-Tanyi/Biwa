// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "biwa/a64/a64_sem.h"
#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"
#include "biwa/rt/system.h"
#include "biwa/shader/cache.h"
#include "frame_times.h"
#include "slow_frame.h"
#include "submissions.h"

// The NVN objects the game initialised, and their recorded commands (docs/notes/nvn-abi.md).

namespace biwa::rt::nvn {

// Stops the code at the NVN call being served (GuestStop::Kind::kNvn) with "[nvn] <subject>".
[[noreturn]] void Stop(std::string_view subject);

// Guest memory, read and written by NVN's implementation: plain data the game gave or keeps.
template <class T>
T Load(std::uint64_t address) {
    T value{};
    std::memcpy(&value, sem_host(address), sizeof value);
    return value;
}
template <class T>
void Store(std::uint64_t address, const T& value) {
    std::memcpy(sem_host(address), &value, sizeof value);
}
// A NUL-terminated string the game gave, at most `max` bytes.
std::string LoadString(std::uint64_t address, std::size_t max = 256);

// The kinds of initialised objects, each with its own table; an object's header names its kind.
enum class Kind : std::uint8_t {
    kDevice = 1,
    kQueue,
    kMemoryPool,
    kBuffer,
    kTexture,
    kSampler,
    kTexturePool,
    kSamplerPool,
    kWindow,
    kCommandBuffer,
    kSync,
    kProgram,
};
std::string_view KindName(Kind kind);  // "NVNdevice"

// Builders' and textures' settings: what a builder holds in guest memory, in Biwa's layout.
struct TextureSettings {
    std::uint32_t target = 0;
    std::uint32_t format = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 0;
    std::uint32_t levels = 0;
    std::uint32_t samples = 0;
    std::uint32_t flags = 0;
    std::uint64_t pool = 0;  // the NVNmemoryPool's guest address
    std::uint64_t offset = 0;
    std::uint8_t packaged_block_height = 0;  // a texture package's block height (log2 GOBs) + 1; 0: none
    std::uint32_t stride = 0;                // a linear texture's bytes from row to row; 0: none set
    // Its own swizzle (nvnTextureBuilderSetSwizzle): NVNtextureSwizzle for R, G, B and A, kept only
    // when `swizzled`; else the identity.
    std::uint8_t swizzled = 0;
    std::array<std::uint8_t, 4> swizzle{};
};
static_assert(sizeof(TextureSettings) <= 0x80 - 8);
struct SamplerSettings {  // its enums in a byte each: a retail game's builder is 0x40 bytes
    std::uint8_t min_filter = 0;
    std::uint8_t mag_filter = 0;
    std::array<std::uint8_t, 3> wrap{};  // S, T, R
    std::uint8_t compare_mode = 0;
    std::uint8_t compare_func = 0;
    std::uint8_t reduction = 0;
    float min_lod = 0;
    float max_lod = 0;
    float lod_bias = 0;
    float max_anisotropy = 0;
    float lod_snap = 0;
    std::array<std::uint32_t, 4> border_color{};  // the bits of the floats or integers the game gave
};

struct Device {
    std::uint32_t flags = 0;
    std::uint32_t depth_mode = 0;     // NVNdepthMode: NEAR_IS_MINUS_W (0) or NEAR_IS_ZERO (1)
    std::uint32_t window_origin = 0;  // NVNwindowOriginMode: LOWER_LEFT (0) or UPPER_LEFT (1)
};
struct Queue {
    std::uint64_t device = 0;
    std::uint64_t submitted = 0;  // the device's number of the queue's last submission (0: none)
};
struct MemoryPool {
    std::uint64_t storage = 0;  // its guest memory, and its GPU address
    std::uint64_t size = 0;
    std::uint32_t flags = 0;
    std::shared_ptr<gpu::Pool> gpu{};
};
struct Buffer {
    std::uint64_t address = 0;  // its GPU address, and its storage's guest address
    std::uint64_t size = 0;
};
struct Texture {
    TextureSettings settings;
    std::uint64_t address = 0;  // its storage's guest address
    std::shared_ptr<gpu::Texture> gpu{};
};
struct Sampler {
    SamplerSettings settings;
};
// A texture or sampler pool's descriptor, as registered (NVN copies it into the pool's memory
// then): a texture seen through its view, or a sampler's settings.
struct Descriptor {
    std::uint64_t object = 0;  // the NVNtexture or NVNsampler
    std::shared_ptr<gpu::Texture> texture{};
    gpu::ViewDesc view{};
    gpu::SamplerDesc sampler{};
    bool image = false;  // a texture made with NVN_TEXTURE_FLAGS_IMAGE, which may be bound as an image
};
struct DescriptorPool {         // a texture or sampler pool
    std::uint64_t address = 0;  // the descriptors' guest memory
    std::uint32_t count = 0;
    std::map<std::uint32_t, Descriptor> registered{};  // by ID: a texture pool's textures and images alike
};
struct Window {
    std::vector<std::uint64_t> textures{};                   // the NVNtextures, as the game gave them
    std::vector<std::shared_ptr<gpu::Texture>> presented{};  // what each of them is
    std::uint64_t native_window = 0;                         // vi's, which Biwa does not need
    std::uint64_t device = 0;
    std::int32_t present_interval = 1;
    std::size_t next = 0;  // the texture the next nvnWindowAcquireTexture gives
};
struct CommandBuffer {
    bool recording = false;
    gpu::CommandList commands;           // being recorded
    std::vector<std::uint64_t> handles;  // the lists it ended, freed with it
    std::uint64_t command_memory = 0;    // what the game gave it, for its bookkeeping
    std::uint64_t control_memory = 0;
    // The game's out-of-memory callback (a guest function) and its data: Biwa records into lists of
    // its own, never into that memory, so the callback is never called.
    std::uint64_t memory_callback = 0;
    std::uint64_t memory_callback_data = 0;
    // The texture and sampler pools the draws recorded next read their descriptors from.
    std::uint64_t texture_pool = 0;
    std::uint64_t sampler_pool = 0;
    // The bytes between rows, and between images, of the buffer side of the copies recorded next
    // between buffers and textures (0: packed).
    std::int64_t copy_row_stride = 0;
    std::int64_t copy_image_stride = 0;
};
struct Program {
    std::uint64_t device = 0;             // whose depth mode the game's shaders are translated for
    std::shared_ptr<gpu::Program> gpu{};  // none until nvnProgramSetShaders
};
struct Sync {
    bool fenced = false;           // nvnQueueFenceSync has given it a submission
    std::uint64_t submission = 0;  // signalled once the device has done it (0: at once)
};

// One kind's table: entries by index (from 1), indices reused once freed.
template <class T>
class Table {
   public:
    std::uint32_t Add(T value) {
        if (!free_.empty()) {
            const std::uint32_t index = free_.back();
            free_.pop_back();
            entries_[index - 1] = std::make_unique<T>(std::move(value));
            return index;
        }
        entries_.push_back(std::make_unique<T>(std::move(value)));
        return static_cast<std::uint32_t>(entries_.size());
    }
    T* Get(std::uint32_t index) { return index != 0 && index <= entries_.size() ? entries_[index - 1].get() : nullptr; }
    void Remove(std::uint32_t index) {
        if (Get(index) != nullptr) {
            entries_[index - 1].reset();
            free_.push_back(index);
        }
    }
    [[nodiscard]] std::size_t live() const { return entries_.size() - free_.size(); }

   private:
    std::vector<std::unique_ptr<T>> entries_;
    std::vector<std::uint32_t> free_;
};

// The bytes of a stage's driver constant buffer its shaders may read: up to the fragment stage's
// storage buffers' end, the last of the stages'.
inline constexpr std::uint64_t kDriverConstantsSize = 0x610;

class State {
   public:
    std::mutex mutex;  // NVN calls come from every guest thread; guards everything below

    // An initialised object's entry, from the header at `object` (Stop when it names none of
    // `kind`; `function` for the report).
    template <class T>
    T& Get(Kind kind, std::uint64_t object, std::string_view function);
    // The same, or null when `object` names none.
    template <class T>
    T* Find(Kind kind, std::uint64_t object);
    // Puts `value` in its kind's table and writes the header at `object`.
    template <class T>
    void Add(Kind kind, std::uint64_t object, T value);
    // Frees the entry the header at `object` names and clears the header.
    void Remove(Kind kind, std::uint64_t object, std::string_view function);

    Table<Device> devices;
    Table<Queue> queues;
    Table<MemoryPool> pools;
    Table<Buffer> buffers;
    Table<Texture> textures;
    Table<Sampler> samplers;
    Table<DescriptorPool> texture_pools;
    Table<DescriptorPool> sampler_pools;
    Table<Window> windows;
    Table<CommandBuffer> command_buffers;
    Table<Sync> syncs;
    Table<Program> programs;
    // The texture and sampler pools set last, by any command buffer: what a command buffer that sets
    // none reads its descriptors from, when it is the only pool of its kind (docs/notes/nvn-abi.md).
    std::uint64_t last_texture_pool = 0;
    std::uint64_t last_sampler_pool = 0;
    std::map<std::uint64_t, std::shared_ptr<const gpu::CommandList>> lists;  // NVNcommandHandle -> its commands
    std::uint64_t next_handle = 1;
    std::map<std::uint64_t, std::shared_ptr<gpu::Pool>> pools_by_address;  // a pool's GPU address -> it

    // The pool that holds `size` bytes at GPU address `address`, and their offset in it (Stop when
    // none does; `function` for the report).
    struct PoolOffset {
        std::shared_ptr<gpu::Pool> pool;
        std::uint64_t offset = 0;
    };
    PoolOffset PoolAt(std::uint64_t address, std::uint64_t size, std::string_view function);
    // The same, or none.
    std::optional<PoolOffset> FindPool(std::uint64_t address, std::uint64_t size) const;

    // Each stage's driver constant buffer, the one its shaders read as constant buffer 0: Biwa's
    // own, holding what NVN's driver keeps there, the stage's storage buffers' addresses and sizes
    // (docs/notes/nvn-abi.md). Made at first use; the commands that bind storage buffers update it.
    std::shared_ptr<gpu::Pool> DriverPool(gpu::Stage stage);
    std::array<std::shared_ptr<gpu::Pool>, gpu::kStages> driver_pools;

    // The Vulkan device, made at the first call that needs one (Stop, saying why, when the machine
    // has none; `function` for the report).
    gpu::Device& Gpu(std::string_view function);
    // The same, made if it can be, or none (for what can go on without one).
    gpu::Device* GpuIfAny();
    std::unique_ptr<gpu::Device> gpu;             // once made, kept until the run ends
    std::unique_ptr<Submissions> submissions;     // made with it: what submits and presents to it
    std::atomic<gpu::Device*> gpu_made{nullptr};  // the same, for what reads it without the lock
    std::string gpu_error;                        // why none could be made
    gpu::DeviceOptions gpu_options;               // what the device is made with: the window's surface, if any
    // Where game programs' translations are kept between runs (none: translated each time).
    std::shared_ptr<shader::TranslationCache> shader_cache;

    // What is shown of the window's textures (biwa_vi_set_layer_crop); none: all.
    std::optional<gpu::Rect> crop;
    // The vsync the last presentation was shown at, on the host's clock (NextVsync).
    std::chrono::steady_clock::time_point vsync{};
    // For --stats: the presentations at each present interval the game asked for (0, 1, 2, more),
    // and the time nvnWindowAcquireTexture slept until their vsyncs.
    std::array<std::uint64_t, 4> presents_by_interval{};
    std::atomic<std::uint64_t> vsync_sleep_ns{0};
    std::atomic<std::uint64_t> display_filled{0};  // frames begun a vsync later for the display's queue
    FrameTimes frame_times;
    SlowFrames slow_frames;
    gpu::Device::HostTimes host_times;                  // at the last presentation (SlowFrame)
    std::chrono::steady_clock::time_point presented{};  // when that was
    FrameParts frame_parts;                             // since --stats last looked

   private:
    template <class T>
    Table<T>& TableOf(Kind kind);
};

using rt::kVsyncPeriod;
// The vsync a presentation is shown at, `interval` vsyncs after the last one (`last`), on the
// host's clock: the console shows a window's frames so, whatever the host display's rate, and the
// game is paced by it. A presentation more than a vsync late is shown at the next vsync
// (VsyncAtOrAfter `now`), and the count goes on from there; interval 0 is at once.
std::chrono::steady_clock::time_point NextVsync(std::chrono::steady_clock::time_point last,
                                                std::chrono::steady_clock::time_point now, std::int32_t interval);

// An object's header: "BNV" and its kind, then its entry's index.
inline constexpr std::uint32_t kHeaderTag = 0x00564E42;  // "BNV" in its low bytes
inline std::uint32_t HeaderWord(Kind kind) { return kHeaderTag | (static_cast<std::uint32_t>(kind) << 24); }

template <class T>
Table<T>& State::TableOf(Kind kind) {
    if constexpr (std::is_same_v<T, Device>) {
        return devices;
    } else if constexpr (std::is_same_v<T, Queue>) {
        return queues;
    } else if constexpr (std::is_same_v<T, MemoryPool>) {
        return pools;
    } else if constexpr (std::is_same_v<T, Buffer>) {
        return buffers;
    } else if constexpr (std::is_same_v<T, Texture>) {
        return textures;
    } else if constexpr (std::is_same_v<T, Sampler>) {
        return samplers;
    } else if constexpr (std::is_same_v<T, DescriptorPool>) {
        return kind == Kind::kTexturePool ? texture_pools : sampler_pools;
    } else if constexpr (std::is_same_v<T, Window>) {
        return windows;
    } else if constexpr (std::is_same_v<T, CommandBuffer>) {
        return command_buffers;
    } else if constexpr (std::is_same_v<T, Program>) {
        return programs;
    } else {
        static_assert(std::is_same_v<T, Sync>);
        return syncs;
    }
}

template <class T>
T& State::Get(Kind kind, std::uint64_t object, std::string_view function) {
    T* entry = nullptr;
    if (object != 0 && Load<std::uint32_t>(object) == HeaderWord(kind)) {
        entry = TableOf<T>(kind).Get(Load<std::uint32_t>(object + 4));
    }
    if (entry == nullptr) {
        Stop(std::format("{}: {:#x} is not an initialized {}", function, object, KindName(kind)));
    }
    return *entry;
}

template <class T>
T* State::Find(Kind kind, std::uint64_t object) {
    if (object == 0 || Load<std::uint32_t>(object) != HeaderWord(kind)) {
        return nullptr;
    }
    return TableOf<T>(kind).Get(Load<std::uint32_t>(object + 4));
}

template <class T>
void State::Add(Kind kind, std::uint64_t object, T value) {
    const std::uint32_t index = TableOf<T>(kind).Add(std::move(value));
    Store(object, HeaderWord(kind));
    Store(object + 4, index);
}

}  // namespace biwa::rt::nvn
