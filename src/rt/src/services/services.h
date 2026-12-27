// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "biwa/rt/ipc.h"

// The runtime's services, one file each (docs/design/05-runtime-os.md, "Services"); OpenService
// and OpenNamedPort (biwa/rt/ipc.h) find them by name.

namespace biwa::rt::services {

// A result of module `module` with description `description`, as Horizon makes them.
constexpr std::uint32_t MakeResult(std::uint32_t module, std::uint32_t description) {
    return module | (description << 9);
}

// A LanguageCode (set, am): the code's text NUL-padded to 8 bytes.
inline std::uint64_t LanguageCode(std::string_view code) {
    std::uint64_t value = 0;
    std::memcpy(&value, code.data(), std::min(code.size(), sizeof value));
    return value;
}

// The game's add-on contents (aoc.cpp): their data IDs count up from the program's + kFirstAddOnContent,
// one for each index below kAddOnContents, and the RomFS of each there is is a file of the work folder.
inline constexpr std::uint64_t kFirstAddOnContent = 0x1000;
inline constexpr std::uint64_t kAddOnContents = 0x1000;
std::filesystem::path AddOnContentFile(const std::filesystem::path& work, std::uint64_t index);

std::shared_ptr<ServiceObject> MakeServiceManager();                 // "sm:"
std::shared_ptr<ServiceObject> MakeLogService();                     // "lm"
std::shared_ptr<ServiceObject> MakePerformanceManager();             // "apm"
std::shared_ptr<ServiceObject> MakeApplicationProxyService();        // "appletOE"
std::shared_ptr<ServiceObject> MakeAddOnContentManager();            // "aoc:u"
std::shared_ptr<ServiceObject> MakeAudioRendererManager();           // "audren:u"
std::shared_ptr<ServiceObject> MakeAudioOutManager();                // "audout:u"
std::shared_ptr<ServiceObject> MakeOpusDecoderManager();             // "hwopus"
std::shared_ptr<ServiceObject> MakeErrorContextWriter();             // "ectx:aw"
std::shared_ptr<ServiceObject> MakeParentalControlServiceFactory();  // "pctl"
std::shared_ptr<ServiceObject> MakePlayReportService();              // "prepo:u"
std::shared_ptr<ServiceObject> MakeTimeService();                    // "time:u"
std::shared_ptr<ServiceObject> MakeFileSystemProxy();                // "fsp-srv"
std::shared_ptr<ServiceObject> MakeSettingsServer();                 // "set"
std::shared_ptr<ServiceObject> MakeAccountService();                 // "acc:u0"
std::shared_ptr<ServiceObject> MakeHidServer();                      // "hid"
std::shared_ptr<ServiceObject> MakeSharedFontManager();              // "pl:u"
std::shared_ptr<ServiceObject> MakeTestService();                    // "biwatest", for tests/guest/ipc_main.c
std::shared_ptr<ServiceObject> MakeApplicationDisplayRoot();         // "vi:u"
std::shared_ptr<ServiceObject> MakeSystemDisplayRoot();              // "vi:s"
std::shared_ptr<ServiceObject> MakeManagerDisplayRoot();             // "vi:m"

// A layer of the display for the application (am's CreateManagedDisplayLayer): its ID.
std::uint64_t CreateManagedLayer(Kernel& kernel);

// What a controller gives in a sample, as hid's NpadCommonState has it: HidNpadButton bits and
// the sticks' positions (-0x7FFF to 0x7FFF).
struct NpadInput {
    std::uint64_t buttons = 0;
    std::int32_t stick_l_x = 0;
    std::int32_t stick_l_y = 0;
    std::int32_t stick_r_x = 0;
    std::int32_t stick_r_y = 0;
};
// Pushes a sample of a player's controller (`player` 0 to 7, player 1 to 8) into hid's shared
// memory (made first, if no client has asked for it yet), or with none, says the player has no
// controller. A player is connected as a Pro Controller while the host has a controller for it and
// the application supports its npad; player 1 is the handheld console instead when the application
// supports that and not Pro Controllers. Connecting and disconnecting signal the npad's style-set
// event.
void PushNpadInput(Kernel& kernel, std::size_t player, const std::optional<NpadInput>& input);
// The same for players `first` to `first + inputs.size() - 1`, in one update of the memory.
void PushNpadInputs(Kernel& kernel, std::size_t first, std::span<const std::optional<NpadInput>> inputs);

// The npad IDs the players' controllers are on now, in order (0 to 7, or 0x20 for the handheld console).
std::vector<std::uint32_t> ConnectedNpads(Kernel& kernel);

// How strongly each player's controller vibrates now, as the game last asked: the low and the high band
// of either of its sides, the stronger, 0 to 1 (still for a player with no controller).
struct Vibration {
    float low = 0.0F;
    float high = 0.0F;
    friend bool operator==(const Vibration&, const Vibration&) = default;
};
std::array<Vibration, 8> PlayersVibration(Kernel& kernel);

// A log packet of lm (nn::diag's): "info: <text> (<file>:<line> <function>)".
std::string FormatLogPacket(std::span<const std::byte> packet);

}  // namespace biwa::rt::services
