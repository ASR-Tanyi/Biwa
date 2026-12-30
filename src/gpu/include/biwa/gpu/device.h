// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <array>
#include <compare>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/gpu/commands.h"

// The Vulkan device Biwa renders with (docs/design/06-gpu-nvn-vulkan.md, "Vulkan requirements").
// The Vulkan loader is opened when the first device is made, not when the executable starts, so a
// game runs up to its first use of the GPU on a machine without Vulkan.

namespace biwa::gpu {

// What the device's shaders may ask of float arithmetic (Vulkan's float controls), which shaders
// translated for it must keep to.
struct FloatControls {
    bool denorm_flush_32 = false;         // shaderDenormFlushToZeroFloat32
    bool denorm_preserve_32 = false;      // shaderDenormPreserveFloat32
    bool signed_zero_inf_nan_32 = false;  // shaderSignedZeroInfNanPreserveFloat32
    bool separate_denorms = false;        // denormBehaviorIndependence is not NONE
    bool separate_rounding = false;       // roundingModeIndependence is not NONE
};

// A window's surface for the device to present to, made by whoever owns the window.
struct Surface {
    std::vector<std::string> instance_extensions;  // what making it needs of the Vulkan instance
    // Makes the surface for `instance` (a VkInstance): the VkSurfaceKHR, as a number.
    std::function<Result<std::uint64_t>(void* instance)> create;
    // The window's size in pixels now (0 x 0 while it is minimized): frames are shown at it.
    std::function<std::pair<std::uint32_t, std::uint32_t>()> size;
};
// A surface of no window (VK_EXT_headless_surface), of a fixed size: presenting without a display,
// for tests.
Surface HeadlessSurface(std::uint32_t width, std::uint32_t height);

// How presentations reach the display: in turn at its refresh (FIFO, which every device has), the
// newest at each refresh (mailbox), or at once (immediate). A mode the device lacks falls back to
// FIFO.
enum class PresentMode : std::uint8_t { kFifo, kMailbox, kImmediate };

struct DeviceOptions {
    std::optional<Surface> surface;  // none: frames are kept as the last frame (headless)
    PresentMode present_mode = PresentMode::kFifo;
    // Pools in page-aligned memory used as the device's memory where it can import host memory
    // (no copies before submissions or back after); off: every pool through a buffer of the
    // device's, copied whole before each submission that names it.
    bool import_pools = true;
    // Where the device keeps its caches between runs, each kept only for the same Biwa, device and
    // driver: pipeline_cache.bin, Vulkan's pipeline cache; pipelines.bin, a record of every
    // pipeline made, which the next device makes again on worker threads from its start, before its
    // draws need them. None: they last as long as the device.
    std::optional<std::filesystem::path> cache_dir;
    // How many worker threads make recorded pipelines (0: half the host's hardware threads, at
    // least one).
    unsigned compile_threads = 0;
    // Pipelines that draws need and no record names are linked from their programs' stages, compiled
    // before (MakeAhead), where the device links quickly; off: each made whole.
    bool link_pipelines = true;
    // ASTC textures decoded by a compute shader, once the device has made its pipeline (begun at the
    // first such texture); off, and until then: by worker threads.
    bool astc_on_device = true;
};

// Where a frame of `width` x `height` is shown in a window of `window_width` x `window_height`: as
// large as fits with its aspect kept, centred (the rest is black).
struct Placement {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    friend bool operator==(const Placement&, const Placement&) = default;
};
Placement Letterbox(std::uint32_t width, std::uint32_t height, std::uint32_t window_width, std::uint32_t window_height);

class Device {
   public:
    // A Vulkan 1.3 device with dynamic rendering, synchronization2, timeline semaphores and push
    // descriptors: a discrete GPU first, then an integrated one, then any other (a software
    // renderer such as lavapipe); with a surface, one that presents to it (VK_KHR_swapchain).
    // Errc::kUnsupported, beginning "no Vulkan 1.3 device", when the machine has no loader or no
    // such device; Errc::kIo when Vulkan fails.
    static Result<std::unique_ptr<Device>> Create(DeviceOptions options = {});
    ~Device();
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    Device(Device&&) = delete;
    Device& operator=(Device&&) = delete;

    // "llvmpipe (LLVM 20.1.2, 256 bits), Vulkan 1.4.318"
    [[nodiscard]] const std::string& description() const;
    // What the offset of a uniform buffer in its pool must be a multiple of.
    [[nodiscard]] std::uint64_t uniform_alignment() const;
    [[nodiscard]] const FloatControls& float_controls() const;

    // Makes `block`, the page-aligned memory the pool lies in, the device's where it can, once for
    // all the pools in it, and the pool a part of it. A driver takes some 15 ms to import memory,
    // however little: without this a pool's is imported by itself at the first submission that names
    // the pool, in the middle of a frame. The block stays the device's until the device and the
    // pools in it are gone: its pages must stay the same until then (rt::HoldHeap). For a pool that
    // nothing else uses yet; does not take the device's lock, so other threads submit meanwhile.
    void ImportAhead(Pool& pool, std::span<std::byte> block) const;

    // Runs `lists`, in order, after everything submitted before, and gives the submission's number
    // (from 1). Each pool the lists name is copied into the GPU's buffer for it first. Commands the
    // device cannot run yet fail with Errc::kUnsupported, commands that cannot run at all with
    // Errc::kInvalidArgument; the submission is then dropped whole, and nothing it set is kept.
    Result<std::uint64_t> Submit(std::span<const std::shared_ptr<const CommandList>> lists);
    // The last submission's number (0 before the first).
    [[nodiscard]] std::uint64_t submitted() const;

    enum class Wait : std::uint8_t {
        kAlreadyDone,  // it was done, and its writes copied back, before the call
        kDone,         // it finished while the call waited
        kTimedOut,
    };
    // Waits up to `timeout_ns` for submission `number`. When it is done, what it and the
    // submissions before it wrote into pools has been copied back to the game's memory.
    Result<Wait> WaitFor(std::uint64_t number, std::uint64_t timeout_ns);

    // Which of a presented texture's rows is shown at the top: its first (kUpperLeft) or its last
    // (kLowerLeft: the window origin of OpenGL, and NVN's default, where row 0 is the bottom).
    enum class Origin : std::uint8_t { kUpperLeft, kLowerLeft };
    // Presents `texture`, or what `crop` leaves of it (in its texels, whichever way up it is shown),
    // after everything submitted before: to the surface, letterboxed at the window's size (nothing
    // while the window is minimized), or, headless, as the device's last frame. The presentation's
    // number, as a submission's.
    Result<std::uint64_t> Present(const std::shared_ptr<Texture>& texture, Origin origin = Origin::kUpperLeft,
                                  const std::optional<Rect>& crop = std::nullopt);

    struct Frame {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint64_t presents = 0;     // how many presentations there were (0: none, and no texels)
        std::vector<std::byte> texels;  // RGBA8, rows packed, the row shown at the top first
    };
    // The last frame presented, once its presentation is done (headless; with a surface the count
    // alone, and no texels).
    Result<Frame> LastFrame();

    // What the device has done so far, for a run's statistics: submissions and presentations, the
    // pools' bytes copied in before submissions and the host time that took, the host time spent
    // waiting for the last submission before the next, and the bytes the GPU wrote copied back.
    struct Stats {
        std::uint64_t submissions = 0;
        std::uint64_t presents = 0;
        std::uint64_t pool_bytes_in = 0;
        std::uint64_t pool_copy_ns = 0;
        std::uint64_t wait_ns = 0;
        std::uint64_t bytes_back = 0;
        std::uint64_t pipeline_cache_loaded = 0;  // bytes of Vulkan's pipeline cache read from the file
        // Pipelines: those the record named when the device started, those its workers made (and
        // could not), those made when a draw needed them and the time that took the threads that
        // made them (`linked`: of those, the ones linked from stages compiled ahead), and the time
        // draws waited for pipelines. Then the stages compiled ahead (MakeAhead), the time that took
        // the threads, and how many are to be.
        std::uint64_t pipelines_recorded = 0;
        std::uint64_t pipelines_ahead = 0;
        std::uint64_t pipelines_ahead_failed = 0;
        std::uint64_t pipelines_at_draws = 0;
        std::uint64_t pipelines_linked = 0;
        std::uint64_t pipeline_compile_ns = 0;
        std::uint64_t pipeline_wait_ns = 0;
        std::uint64_t stages_ahead = 0;
        std::uint64_t stages_ahead_ns = 0;
        std::uint64_t stages_left = 0;
        // Where the time goes: the GPU's time running submissions (from its timestamps, where its
        // queue has them; for those retired; two that overlap count once), the host's recording
        // them (waits left out), and what they did: draws and dispatches, renderings begun,
        // barriers, copies of render targets made for draws that sample them (and their bytes),
        // textures uploaded (and their bytes), and the bytes of textures' storage looked at
        // (hashed) to know whether they changed.
        std::uint64_t gpu_ns = 0;
        std::uint64_t image_wait_ns = 0;  // the GPU had nothing to do but wait for the window's next image
        std::uint64_t record_ns = 0;
        std::uint64_t draws = 0;
        std::uint64_t dispatches = 0;
        std::uint64_t renderings = 0;
        // Those of `renderings` on the targets the one before had, by what ended that one.
        enum class Restart : std::uint8_t {
            kUpdate,       // a buffer's update
            kBarrier,      // a barrier of the game's
            kDispatch,     // a compute dispatch
            kTransfer,     // a copy, blit or clear of a texture, or an upload of one a draw samples
            kLayout,       // a texture a draw samples or stores to, in another layout
            kTargetCopy,   // a copy of a target a draw samples and writes
            kDepthLayout,  // a draw that writes the depth target after one that sampled it, or the reverse
            kTargets,      // other targets set, then the same ones, with nothing drawn between
        };
        std::array<std::uint64_t, 8> restarts{};
        std::uint64_t barriers = 0;
        std::uint64_t target_copies = 0;
        std::uint64_t depth_target_copies = 0;  // those of `target_copies` of depth targets
        std::uint64_t target_copy_bytes = 0;
        std::uint64_t targets_in_place = 0;  // samples of a depth target the draw does not write
        std::uint64_t uniforms_unbound = 0;  // read as zeros by a draw or dispatch: none was bound
        std::uint64_t uploads = 0;
        std::uint64_t upload_bytes = 0;
        std::uint64_t device_decoded_bytes = 0;  // the texels the device decoded from ASTC
        std::uint64_t decoded_bytes = 0;         // those threads decoded (these are uploaded)
        std::uint64_t kept_bytes = 0;            // and those taken as decoded before (decoded_held_bytes)
        std::uint64_t upload_wait_ns = 0;        // recording done, for the threads that untile and decode them
        std::uint64_t hashed_bytes = 0;
        std::uint64_t hash_ns = 0;
        // The bytes of textures sampled that needed no look, being in pools the game's CPU does not
        // reach (Pool::Constant), and the textures a look found changed since they were uploaded.
        std::uint64_t constant_bytes = 0;
        std::uint64_t textures_changed = 0;
        // What there is now, to see what a long run keeps: textures' images and the memory they take
        // (copies of render targets among them), shaders' views of them, buffers and the memory the
        // device allocated for them, the game's memory used as the device's, the copies of render
        // targets held, and the device-local memory the process uses and what the driver says it may
        // (0 of both where it does not say).
        std::uint64_t textures = 0;
        std::uint64_t texture_bytes = 0;
        std::uint64_t texture_views = 0;
        std::uint64_t buffers = 0;
        std::uint64_t buffer_bytes = 0;
        std::uint64_t imported_bytes = 0;
        std::uint64_t held_target_copies = 0;
        std::uint64_t held_target_copy_bytes = 0;
        std::uint64_t decoded_held_bytes = 0;  // decoded textures in the host's memory, kept for the next time
        std::uint64_t device_memory_used = 0;
        std::uint64_t device_memory_budget = 0;
        // Memory allocations there are now, and how many the device allows.
        std::uint64_t memory_allocations = 0;
        std::uint64_t most_memory_allocations = 0;
    };
    [[nodiscard]] Stats stats() const;

    // The host's time in submissions so far, to say where a slow frame's went.
    struct HostTimes {
        std::uint64_t record_ns = 0;         // recording them, the next two in it
        std::uint64_t pipeline_wait_ns = 0;  // waiting for pipelines
        std::uint64_t make_ns = 0;           // making images and buffers (some before recording)
        std::uint64_t create_ns = 0;         // of that, vkCreateImage
        std::uint64_t bind_ns = 0;           // and binding images to their memory
        std::uint64_t upload_wait_ns = 0;    // waiting for textures to be untiled and decoded
        std::uint64_t submit_ns = 0;         // handing them to the driver
        std::uint64_t retire_ns = 0;         // letting go of what those done used
        std::uint64_t wait_ns = 0;           // waiting for one before
        std::uint64_t display_wait_ns = 0;   // waiting for the window's next image (a FIFO full of frames)
        std::uint64_t show_ns = 0;           // and handing it to the display once drawn
        std::uint64_t allocate_ns = 0;       // allocating memory (most of it making images and buffers)
        std::uint64_t allocations = 0;
        std::uint64_t free_ns = 0;  // and freeing it
        std::uint64_t frees = 0;
        std::uint64_t pipelines = 0;  // made for draws
        std::uint64_t uploads = 0;
        std::uint64_t upload_bytes = 0;
        std::uint64_t device_decoded_bytes = 0;  // the texels the device decoded from ASTC
        std::uint64_t decoded_bytes = 0;         // those threads decoded (these are uploaded)
        std::uint64_t kept_bytes = 0;            // and those taken as decoded before
    };
    [[nodiscard]] HostTimes host_times() const;

    // The GPU's time by pass (TimePasses): what one kind of pass took, over all those alike.
    struct Pass {
        enum class Kind : std::uint8_t {
            kRendering,   // draws and clears between a vkCmdBeginRendering and its end
            kCompute,     // dispatches in a row of one program
            kUpload,      // textures uploaded
            kUpdate,      // buffers updated
            kTargetCopy,  // render targets copied for the draws that sample them
            kCopy,        // the game's copies and clears
            kPresent,     // to the window
        };
        struct Key {
            Kind kind = Kind::kCopy;
            std::uint32_t width = 0;  // of what a rendering draws into
            std::uint32_t height = 0;
            std::uint32_t samples = 1;
            std::vector<Format> colors = {};
            bool depth = false;
            bool stored = false;        // shaders may store to one of its colour targets, too
            std::uint32_t program = 0;  // what Pass::programs names it by: a compute pass's, or the first
                                        // of a rendering of up to kFewDraws draws
            friend auto operator<=>(const Key&, const Key&) = default;
        };
        static constexpr std::uint64_t kFewDraws = 3;
        Key key;
        std::uint64_t ns = 0;
        std::uint64_t passes = 0;
        std::uint64_t draws = 0;     // or dispatches
        std::uint64_t vertices = 0;  // the shaders' invocations, where the device counts them
        std::uint64_t fragments = 0;
        std::uint64_t compute = 0;
        std::uint64_t workgroups = 0;  // of dispatches
        std::uint64_t copied = 0;      // bytes copied to the device's memory for dispatches, and back
        std::uint64_t left = 0;        // buffers worth such a copy that got none, and their bytes
        std::uint64_t left_bytes = 0;
        std::uint64_t general = 0;  // textures sampled in the general layout, for they may be stored to
        std::map<std::uint32_t, std::uint64_t> programs = {};  // the draws of each, by its hash's first bytes
    };
    // From the next submission on, times each pass. Where the queue has no timestamps, none is.
    Status TimePasses();
    // The passes of the submissions done since the last call, the longest first.
    std::vector<Pass> TakePasses();

    // Writes the caches to their files (with a cache folder): done when the device ends, and to be
    // done when the run is about to end otherwise. Safe from any thread.
    void SaveCaches();
    // What went wrong with the cache files, if anything ("" when nothing did): for people.
    [[nodiscard]] std::string cache_problem() const;
    // How far the workers are with the record's pipelines: those tried, of all there are. Takes no
    // lock that a submission holds.
    struct Ahead {
        std::uint64_t made = 0;
        std::uint64_t recorded = 0;
    };
    [[nodiscard]] Ahead pipelines_ahead() const;
    // Has the workers compile a program's shaders before the first draw or dispatch with it needs
    // them, unless a recorded pipeline has them compiled. Returns at once, and takes no lock that a
    // submission holds; not while a submission may be using the program.
    void MakeAhead(const Program& program);
    // Waits until the workers have made every recorded pipeline and every stage of MakeAhead's, and ASTC's is made if
    // it was begun.
    void WaitForPipelinesAhead();

    struct Impl;  // in src/gpu/src/vulkan.h

   private:
    explicit Device(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace biwa::gpu
