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

#include "biwa/rt/system.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

// The languages GetAvailableLanguageCodes gives, in Language order (those up to Latin American
// Spanish; the later ones only through GetAvailableLanguageCodes2).
constexpr std::array<std::string_view, 15> kLanguageCodes = {
    "ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-TW", "en-GB", "fr-CA", "es-419",
};

// A LanguageCode: the code's text NUL-padded to 8 bytes.
std::uint64_t LanguageCode(std::string_view code) {
    std::uint64_t value = 0;
    std::memcpy(&value, code.data(), std::min(code.size(), sizeof value));
    return value;
}

class SettingsServer final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "set"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 0:  // GetLanguageCode -> LanguageCode
                ctx.Out(0, LanguageCode(kLanguageCode));
                return;
            case 1: {  // GetAvailableLanguageCodes, an out pointer -> s32: as many as the client's holds
                const std::size_t count = std::min<std::size_t>(kLanguageCodes.size(), ctx.OutPointerSize(0, 0) / 8);
                std::vector<std::uint64_t> codes;
                codes.reserve(count);
                for (std::size_t i = 0; i < count; ++i) {
                    codes.push_back(LanguageCode(kLanguageCodes[i]));
                }
                ctx.WritePointer(0, std::as_bytes(std::span(codes)));
                ctx.Out(0, static_cast<std::int32_t>(count));
                return;
            }
            case 3:  // GetAvailableLanguageCodeCount -> s32
                ctx.Out(0, static_cast<std::int32_t>(kLanguageCodes.size()));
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
