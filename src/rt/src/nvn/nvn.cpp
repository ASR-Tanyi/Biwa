// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// NVN's slots: the page of guest code whose words dispatch maps to host adapters, names to slots,
// the bootstrap loader's takeover, and the stop for names Biwa does not implement.

#include "biwa/rt/nvn.h"

#include <algorithm>
#include <format>
#include <span>
#include <vector>

#include "biwa/platform/fault.h"
#include "biwa/rt/dispatch.h"
#include "biwa/rt/host_fp.h"
#include "biwa/rt/kernel.h"
#include "biwa/rt/report.h"
#include "functions.h"
#include "state.h"

namespace biwa::rt::nvn {
namespace {

constexpr std::uint32_t kReturn = 0xD65F'03C0;  // RET: what the slots hold, should anything read them

Nvn* g_nvn = nullptr;

// A slot whose name Biwa does not implement: stops at its caller, naming it.
void Unimplemented(BiwaCpu* c, std::uint64_t ret) {
    const Nvn* const nvn = InstalledNvn();
    const std::string name = nvn != nullptr ? nvn->NameAt(c->pc) : std::string();
    throw GuestStop(GuestStop::Kind::kNvn, 0, ret, std::format("[nvn] {} is not implemented", name));
}

}  // namespace

void Stop(std::string_view subject) {
    const BiwaCpu* const c = RunningCpu();
    throw GuestStop(GuestStop::Kind::kNvn, 0, c != nullptr ? c->x[30] : 0, std::format("[nvn] {}", subject));
}

std::string LoadString(std::uint64_t address, std::size_t max) {
    std::string text;
    for (std::size_t i = 0; i < max; ++i) {
        const auto character = Load<char>(address + i);
        if (character == '\0') {
            break;
        }
        text += character;
    }
    return text;
}

std::string_view KindName(Kind kind) {
    switch (kind) {
        case Kind::kDevice:
            return "NVNdevice";
        case Kind::kQueue:
            return "NVNqueue";
        case Kind::kMemoryPool:
            return "NVNmemoryPool";
        case Kind::kBuffer:
            return "NVNbuffer";
        case Kind::kTexture:
            return "NVNtexture";
        case Kind::kSampler:
            return "NVNsampler";
        case Kind::kTexturePool:
            return "NVNtexturePool";
        case Kind::kSamplerPool:
            return "NVNsamplerPool";
        case Kind::kWindow:
            return "NVNwindow";
        case Kind::kCommandBuffer:
            return "NVNcommandBuffer";
        case Kind::kSync:
            return "NVNsync";
        case Kind::kProgram:
            return "NVNprogram";
    }
    return "NVN object";
}

void State::Remove(Kind kind, std::uint64_t object, std::string_view function) {
    const auto index = Load<std::uint32_t>(object + 4);
    switch (kind) {
        case Kind::kDevice:
            Get<Device>(kind, object, function);
            devices.Remove(index);
            break;
        case Kind::kQueue:
            Get<Queue>(kind, object, function);
            queues.Remove(index);
            break;
        case Kind::kMemoryPool:
            pools_by_address.erase(Get<MemoryPool>(kind, object, function).storage);
            pools.Remove(index);
            break;
        case Kind::kBuffer:
            Get<Buffer>(kind, object, function);
            buffers.Remove(index);
            break;
        case Kind::kTexture:
            Get<Texture>(kind, object, function);
            textures.Remove(index);
            break;
        case Kind::kSampler:
            Get<Sampler>(kind, object, function);
            samplers.Remove(index);
            break;
        case Kind::kTexturePool:
            Get<DescriptorPool>(kind, object, function);
            texture_pools.Remove(index);
            break;
        case Kind::kSamplerPool:
            Get<DescriptorPool>(kind, object, function);
            sampler_pools.Remove(index);
            break;
        case Kind::kWindow:
            Get<Window>(kind, object, function);
            windows.Remove(index);
            break;
        case Kind::kCommandBuffer:
            for (const std::uint64_t handle : Get<CommandBuffer>(kind, object, function).handles) {
                lists.erase(handle);
            }
            command_buffers.Remove(index);
            break;
        case Kind::kSync:
            Get<Sync>(kind, object, function);
            syncs.Remove(index);
            break;
        case Kind::kProgram:
            Get<Program>(kind, object, function);
            programs.Remove(index);
            break;
    }
    Store(object, std::uint64_t{0});
}

std::optional<State::PoolOffset> State::FindPool(std::uint64_t address, std::uint64_t size) const {
    auto found = pools_by_address.upper_bound(address);
    if (found != pools_by_address.begin()) {
        --found;
        const std::uint64_t offset = address - found->first;
        const std::uint64_t pool_size = found->second->storage().size();
        if (offset <= pool_size && size <= pool_size - offset) {
            return PoolOffset{.pool = found->second, .offset = offset};
        }
    }
    return std::nullopt;
}
State::PoolOffset State::PoolAt(std::uint64_t address, std::uint64_t size, std::string_view function) {
    if (std::optional<PoolOffset> found = FindPool(address, size)) {
        return *std::move(found);
    }
    Stop(std::format("{}: {:#x} bytes at GPU address {:#x}, which no memory pool holds", function, size, address));
}

std::shared_ptr<gpu::Pool> State::DriverPool(gpu::Stage stage) {
    std::shared_ptr<gpu::Pool>& pool = driver_pools.at(static_cast<std::size_t>(stage));
    if (!pool) {
        pool = std::make_shared<gpu::Pool>(kDriverConstantsSize, true);  // written only by UpdateBuffer
    }
    return pool;
}

std::chrono::steady_clock::time_point NextVsync(std::chrono::steady_clock::time_point last,
                                                std::chrono::steady_clock::time_point now, std::int32_t interval) {
    if (interval <= 0) {
        return now;
    }
    const std::chrono::steady_clock::time_point due = last + (interval * kVsyncPeriod);
    return due + kVsyncPeriod < now ? VsyncAtOrAfter(now) : due;
}

gpu::Device* State::GpuIfAny() {
    if (!gpu && gpu_error.empty()) {
        Result<std::unique_ptr<gpu::Device>> made = gpu::Device::Create(gpu_options);
        if (made) {
            gpu = std::move(*made);
            gpu_made = gpu.get();
            submissions = std::make_unique<Submissions>(*gpu);
            platform::WriteError(std::format("biwa: gpu: {}\n", gpu->description()));
            if (const std::string problem = gpu->cache_problem(); !problem.empty()) {
                platform::WriteError(std::format("biwa: pipeline cache: {}\n", problem));
            }
        } else {
            gpu_error = made.error().message();
        }
    }
    return gpu.get();
}
gpu::Device& State::Gpu(std::string_view function) {
    if (GpuIfAny() == nullptr) {
        Stop(std::format("{}: {}", function, gpu_error));
    }
    return *gpu;
}

Nvn& Current() {
    Nvn* const nvn = InstalledNvn();
    if (nvn == nullptr) {
        Stop("NVN was called with no device to serve it");
    }
    return *nvn;
}

Result<std::unique_ptr<Nvn>> Nvn::Create(Kernel& kernel) {
    const std::vector<std::uint32_t> words(kSlots, kReturn);
    Result<std::uint64_t> base = kernel.MapRuntimeCode(words);
    if (!base) {
        return std::unexpected(std::move(base).error());
    }
    return std::unique_ptr<Nvn>(new Nvn(kernel, *base));
}

Nvn::Nvn(Kernel& kernel, std::uint64_t base)
    : kernel_(kernel),
      base_(base),
      state_(std::make_unique<State>()),
      slots_(std::make_unique<std::atomic<BiwaLifted*>[]>(kSlots)) {
    for (const Function& function : Functions()) {
        const std::size_t slot = slot_names_.size();
        names_.emplace(std::string(function.name), slot);
        slot_names_.emplace_back(function.name);
        slots_[slot].store(function.call, std::memory_order_release);
    }
    SetHostFunctions(base_, std::span<const std::atomic<BiwaLifted*>>(slots_.get(), kSlots));
}

Nvn::~Nvn() {
    if (g_nvn == this) {
        g_nvn = nullptr;
    }
    SetHostFunctions(0, {});
}

std::uint64_t Nvn::ProcAddress(std::string_view name) {
    const std::scoped_lock lock(mutex_);
    std::size_t slot = 0;
    if (const auto found = names_.find(name); found != names_.end()) {
        slot = found->second;
    } else {
        slot = slot_names_.size();
        if (slot == kSlots) {
            return 0;
        }
        names_.emplace(std::string(name), slot);
        slot_names_.emplace_back(name);
        slots_[slot].store(&Unimplemented, std::memory_order_release);
    }
    return base_ + (4 * slot);
}

std::string Nvn::NameAt(std::uint64_t address) const {
    const std::scoped_lock lock(mutex_);
    const std::uint64_t slot = (address - base_) / 4;
    return address >= base_ && slot < slot_names_.size() ? slot_names_[slot] : std::string();
}

void InstallNvn(Nvn* nvn) { g_nvn = nvn; }

Nvn* InstalledNvn() { return g_nvn; }

}  // namespace biwa::rt::nvn

extern "C" void biwa_nvn_bootstrap_loader(BiwaCpu* c, uint64_t /*ret*/) {
    biwa::rt::nvn::Nvn& nvn = biwa::rt::nvn::Current();
    c->x[0] = nvn.ProcAddress(biwa::rt::nvn::LoadString(c->x[0]));
}

extern "C" void biwa_nv_initialize_graphics(BiwaCpu* /*c*/, uint64_t /*ret*/) {}
extern "C" void biwa_nv_finalize_graphics(BiwaCpu* /*c*/, uint64_t /*ret*/) {}
extern "C" void biwa_nv_set_graphics_allocator(BiwaCpu* /*c*/, uint64_t /*ret*/) {}
extern "C" void biwa_nv_set_graphics_devtools_allocator(BiwaCpu* /*c*/, uint64_t /*ret*/) {}

extern "C" void biwa_vi_set_layer_crop(BiwaCpu* c, uint64_t /*ret*/) {
    biwa::rt::nvn::State& state = biwa::rt::nvn::Current().state();
    const biwa::gpu::Rect crop{.x = static_cast<std::uint32_t>(c->x[1]),
                               .y = static_cast<std::uint32_t>(c->x[2]),
                               .width = static_cast<std::uint32_t>(c->x[3]),
                               .height = static_cast<std::uint32_t>(c->x[4])};
    const std::scoped_lock lock(state.mutex);
    state.crop.reset();
    if (crop.width != 0 && crop.height != 0) {
        state.crop = crop;
    }
}
