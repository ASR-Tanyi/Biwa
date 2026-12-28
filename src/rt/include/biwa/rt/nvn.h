// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/a64/lifted.h"
#include "biwa/core/error.h"
#include "biwa/gpu/commands.h"

// NVN, replaced at its API (docs/design/06-gpu-nvn-vulkan.md; the ABI in docs/notes/nvn-abi.md).
// Every function the game gets is a 4-byte slot in a page of guest code the runtime maps, which
// dispatch maps to a host adapter: one slot per name for the whole run, a name Biwa does not
// implement included (calling it stops). nvnBootstrapLoader is the runtime's takeover in every
// port (biwa_nvn_bootstrap_loader).

namespace biwa::rt {

class Kernel;

namespace nvn {

class State;  // the objects the game initialised (src/rt/src/nvn/state.h)

class Nvn {
   public:
    static constexpr std::size_t kSlots = 2048;  // two pages of slots

    // Maps the slot page into `kernel`'s guest memory and makes dispatch reach the slots.
    static Result<std::unique_ptr<Nvn>> Create(Kernel& kernel);
    ~Nvn();
    Nvn(const Nvn&) = delete;
    Nvn& operator=(const Nvn&) = delete;
    Nvn(Nvn&&) = delete;
    Nvn& operator=(Nvn&&) = delete;

    // The guest address of `name`'s slot, given a slot the first time; 0 when every slot is taken.
    std::uint64_t ProcAddress(std::string_view name);
    // The name whose slot `address` is, or "" (for reports).
    [[nodiscard]] std::string NameAt(std::uint64_t address) const;

    [[nodiscard]] Kernel& kernel() const { return kernel_; }
    [[nodiscard]] State& state() const { return *state_; }

   private:
    Nvn(Kernel& kernel, std::uint64_t base);

    Kernel& kernel_;
    std::uint64_t base_;
    std::unique_ptr<State> state_;
    mutable std::mutex mutex_;  // guards the names; slots are set before their address is given
    std::map<std::string, std::size_t, std::less<>> names_;
    std::vector<std::string> slot_names_;
    std::unique_ptr<std::atomic<BiwaLifted*>[]> slots_;
};

// The NVN the game's calls reach, installed for the run (null for none).
void InstallNvn(Nvn* nvn);
[[nodiscard]] Nvn* InstalledNvn();

// For takeovers that fill a game's texture (a movie's frames): what the NVNtexture at `texture` is
// (Errc::kNotFound for no initialized texture), and writing texels into its level 0, `texels` rows
// of `row_length` texels each (TexelBytes(format) apiece) from its top left, on the GPU in
// submission order: what the game submits afterwards sees them.
struct TextureFacts {
    gpu::TextureDesc desc;
    std::uint64_t storage = 0;  // its texels' guest address
    std::uint32_t pitch = 0;    // a linear texture's bytes from one row to the next; 0: block-linear
    std::uint64_t room = 0;     // the bytes from its storage to its memory pool's end
};
Result<TextureFacts> TextureFactsOf(Nvn& nvn, std::uint64_t texture);
Status WriteTexture(Nvn& nvn, std::uint64_t texture, std::vector<std::byte> texels, std::uint32_t row_length,
                    std::uint32_t width, std::uint32_t height);

}  // namespace nvn
}  // namespace biwa::rt

// The runtime's takeover of nvnBootstrapLoader(const char* name): the slot of `name`.
extern "C" void biwa_nvn_bootstrap_loader(BiwaCpu* c, uint64_t ret);

// The runtime's takeovers of the SDK's graphics memory functions, which do nothing: NVIDIA's driver,
// for which the game gives memory and allocators, is not there.
//   nv::InitializeGraphics(void* memory, size_t size), nv::FinalizeGraphics(),
//   nv::SetGraphicsAllocator(allocate, free, reallocate, void* user),
//   nv::SetGraphicsDevtoolsAllocator(allocate, free, reallocate, void* user)
extern "C" void biwa_nv_initialize_graphics(BiwaCpu* c, uint64_t ret);
extern "C" void biwa_nv_finalize_graphics(BiwaCpu* c, uint64_t ret);
extern "C" void biwa_nv_set_graphics_allocator(BiwaCpu* c, uint64_t ret);
extern "C" void biwa_nv_set_graphics_devtools_allocator(BiwaCpu* c, uint64_t ret);

// The runtime's takeover of nn::vi::SetLayerCrop(Layer*, int x, int y, int width, int height), which
// leaves the rectangle in the SDK's own window for NVIDIA's driver to present with: what NVN shows of
// the window's textures from now on (all of them, for an empty one). A game that renders 1280 x 720
// into its 1920 x 1080 textures in handheld mode shows only that part.
extern "C" void biwa_vi_set_layer_crop(BiwaCpu* c, uint64_t ret);
