// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// pl:u, the shared fonts (docs/design/05-runtime-os.md, "Shared fonts"): the console's system fonts,
// in a shared memory an application maps read-only, each where the service says with its size.
// Biwa ships none of the console's fonts: a font type is the user's own font for it (fonts.h), or a
// stand-in, an open-source TrueType font the runtime carries (src/embedded.h), laid out as the console
// lays out its decoded fonts. A font the types share is in the memory once.

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

#include "biwa/rt/kernel.h"
#include "biwa/rt/system.h"
#include "embedded.h"
#include "fonts.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

constexpr std::uint32_t kLoaded = 1;  // LoadState: Loading 0, Loaded 1
// Before each font: a decoded BFTTF's header, the marker the SDK's font engine takes the TrueType
// font after as it is (its encoded fonts start with another), then the font's size XOR the BFTTF
// key, each big-endian. The service gives the font's offset, after the header.
constexpr std::uint32_t kDecodedMarker = 0x7F9A0218;
constexpr std::uint32_t kBfttfKey = 0x49621806;

// Each font type's font: the user's, or the stand-in.
std::array<std::span<const std::byte>, kFontTypes> FontSources(const SystemState& system) {
    std::array<std::span<const std::byte>, kFontTypes> sources{};
    std::ranges::transform(system.fonts, sources.begin(), [](const auto& font) {
        return font != nullptr ? std::span<const std::byte>(*font) : embedded::StandardFont();
    });
    return sources;
}

struct FontRegion {
    std::uint32_t offset = 0;  // of the font, after its header
    std::uint32_t size = 0;
};

// Where each font type's font is in the memory: one after another, each after its header, each
// font once.
std::array<FontRegion, kFontTypes> FontRegions(const SystemState& system) {
    const auto sources = FontSources(system);
    std::array<FontRegion, kFontTypes> regions{};
    std::size_t next = 0;
    for (std::uint32_t type = 0; type < kFontTypes; ++type) {
        bool placed = false;
        for (std::uint32_t earlier = 0; earlier < type && !placed; ++earlier) {
            if (sources.at(earlier).data() == sources.at(type).data()) {
                regions.at(type) = regions.at(earlier);
                placed = true;
            }
        }
        if (!placed) {
            regions.at(type) = {.offset = static_cast<std::uint32_t>(next + kFontHeaderSize),
                                .size = static_cast<std::uint32_t>(sources.at(type).size())};
            next += kFontHeaderSize + ((sources.at(type).size() + 3) & ~std::size_t{3});
        }
    }
    if (next > kFontMemorySize) {
        StopRequest(std::format("pl:u: the shared fonts take {:#x} bytes, more than the shared memory's {:#x}", next,
                                kFontMemorySize));
    }
    return regions;
}

void PutBigEndian(std::span<std::byte> bytes, std::size_t offset, std::uint32_t value) {
    if constexpr (std::endian::native == std::endian::little) {
        value = std::byteswap(value);
    }
    std::memcpy(bytes.data() + offset, &value, sizeof value);
}

std::shared_ptr<SharedMemory> FontMemory(Kernel& kernel) {
    SystemState& system = kernel.system();
    const std::scoped_lock lock(system.font_mutex);
    if (system.font_memory == nullptr) {
        auto memory = std::make_shared<SharedMemory>(kFontMemorySize, kPermissionRead);
        const std::span<std::byte> bytes(memory->bytes);
        const auto sources = FontSources(system);
        const auto regions = FontRegions(system);
        for (std::uint32_t type = 0; type < kFontTypes; ++type) {
            const FontRegion& region = regions.at(type);
            PutBigEndian(bytes, region.offset - kFontHeaderSize, kDecodedMarker);
            PutBigEndian(bytes, region.offset - kFontHeaderSize + 4, region.size ^ kBfttfKey);
            std::memcpy(bytes.data() + region.offset, sources.at(type).data(), region.size);
        }
        system.font_memory = std::move(memory);
    }
    return system.font_memory;
}

// The font type a request names; stops for one the console does not have.
std::uint32_t FontType(const IpcContext& ctx) {
    const auto type = ctx.In<std::uint32_t>(0);
    if (type >= kFontTypes) {
        StopRequest(std::format("pl:u: shared font type {}", type));
    }
    return type;
}

// nn::pl::sharedresource::detail::IPlatformSharedResourceManager (the older
// nn::pl::detail::IPlatformServiceManager has the same commands).
class SharedFontManager final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "pl:u"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // RequestLoad(u32 type): every font is loaded already
                FontType(ctx);
                return;
            case 1:  // GetLoadState(u32 type) -> u32
                FontType(ctx);
                ctx.Out(0, kLoaded);
                return;
            case 2:  // GetSize(u32 type) -> u32
                ctx.Out(0, FontRegions(ctx.kernel().system()).at(FontType(ctx)).size);
                return;
            case 3:  // GetSharedMemoryAddressOffset(u32 type) -> u32
                ctx.Out(0, FontRegions(ctx.kernel().system()).at(FontType(ctx)).offset);
                return;
            case 4:  // GetSharedMemoryNativeHandle -> a copied handle of the shared memory
                ctx.OutCopyHandle(FontMemory(ctx.kernel()));
                return;
            case 5: {  // GetSharedFontInOrderOfPriority(u64 LanguageCode), three out buffers (types, offsets,
                // sizes, u32 each) -> u8 loaded, u32 count. A buffer gets as many as it holds.
                std::array<char, 9> code{};  // ends in a zero
                const auto given = ctx.In<std::uint64_t>(0);
                std::memcpy(code.data(), &given, sizeof given);
                const auto regions = FontRegions(ctx.kernel().system());
                const std::array<std::uint32_t, kFontTypes> types = FontPriority(code.data());
                std::array<std::uint32_t, kFontTypes> offsets{};
                std::array<std::uint32_t, kFontTypes> sizes{};
                for (std::size_t i = 0; i < kFontTypes; ++i) {
                    offsets.at(i) = regions.at(types.at(i)).offset;
                    sizes.at(i) = regions.at(types.at(i)).size;
                }
                IpcContext::Write(ctx.Receive(0), std::as_bytes(std::span(types)));
                IpcContext::Write(ctx.Receive(1), std::as_bytes(std::span(offsets)));
                IpcContext::Write(ctx.Receive(2), std::as_bytes(std::span(sizes)));
                ctx.Out(0, std::uint8_t{1});
                ctx.Out(4, static_cast<std::uint32_t>(kFontTypes));
                return;
            }
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeSharedFontManager() { return std::make_shared<SharedFontManager>(); }

}  // namespace biwa::rt::services
