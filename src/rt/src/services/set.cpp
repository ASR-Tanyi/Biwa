// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// set, the system settings an application reads (docs/design/05-runtime-os.md): the language and
// region the console reports (biwa/rt/system.h).

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

#include "biwa/rt/kernel.h"
#include "biwa/rt/system.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

// How many of the languages GetAvailableLanguageCodes gives: those up to Latin American Spanish (the
// later ones only through GetAvailableLanguageCodes2).
constexpr std::size_t kAvailable = 15;

class SettingsServer final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "set"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // GetLanguageCode -> LanguageCode
                ctx.Out(0, LanguageCode(ctx.kernel().system().language));
                return;
            case 1: {  // GetAvailableLanguageCodes, an out pointer -> s32: as many as the client's holds
                const std::size_t count = std::min<std::size_t>(kAvailable, ctx.OutPointerSize(0, 0) / 8);
                std::vector<std::uint64_t> codes;
                codes.reserve(count);
                for (std::size_t i = 0; i < count; ++i) {
                    codes.push_back(LanguageCode(kLanguageCodes.at(i)));
                }
                ctx.WritePointer(0, std::as_bytes(std::span(codes)));
                ctx.Out(0, static_cast<std::int32_t>(count));
                return;
            }
            case 3:  // GetAvailableLanguageCodeCount -> s32
                ctx.Out(0, static_cast<std::int32_t>(kAvailable));
                return;
            case 4:  // GetRegionCode -> RegionCode (s32)
                ctx.Out(0, kRegionCode);
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeSettingsServer() { return std::make_shared<SettingsServer>(); }

}  // namespace biwa::rt::services
