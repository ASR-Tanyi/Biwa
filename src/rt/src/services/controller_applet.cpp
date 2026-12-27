// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "controller_applet.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <thread>

namespace biwa::rt::services {
namespace {

// ControllerSupportArgPrivate: its size, the argument's, two flags, the screen and who opens it, the
// styles the game supports and how Joy-Cons are held.
constexpr std::size_t kPrivateSize = 0x14;
constexpr std::size_t kPrivateMode = 0x0A;
// ControllerSupportArg starts with the least and the most players, whether controllers stay connected,
// whether they move up to the first players, whether pairs of Joy-Cons are allowed, and the single mode.
constexpr std::size_t kArgSingle = 5;

constexpr std::uint32_t kEnded = 0;
constexpr std::uint32_t kCancelled = 1;

}  // namespace

Result<ControllerRequest> ControllerRequest::Read(std::span<const std::byte> opened, std::span<const std::byte> asked) {
    if (opened.size() != kPrivateSize || asked.size() <= kArgSingle) {
        return Failf(Errc::kInvalidArgument, "the controller applet with arguments of {:#x} and {:#x} bytes",
                     opened.size(), asked.size());
    }
    if (const auto mode = std::to_integer<unsigned>(opened[kPrivateMode]); mode != 0) {
        return Failf(Errc::kUnsupported, "the controller applet's screen {}", mode);
    }
    return ControllerRequest{.least = std::to_integer<std::uint32_t>(asked[0]),
                             .most = std::to_integer<std::uint32_t>(asked[1]),
                             .single = asked[kArgSingle] != std::byte{0}};
}

bool ControllerRequest::Enough(std::span<const std::uint32_t> connected) const {
    return connected.size() >= (single ? 1 : least);
}

std::array<std::uint32_t, 3> ControllerRequest::Answer(std::span<const std::uint32_t> connected) const {
    const auto players = std::min(static_cast<std::uint32_t>(connected.size()), single ? 1 : most);
    return {players, connected.empty() ? 0 : connected.front(), Enough(connected) ? kEnded : kCancelled};
}

std::string ControllerRequest::Text() const {
    if (single || most <= 1) {
        return "The game asks for one player's controller.";
    }
    return least == most ? std::format("The game asks for {} players' controllers.", most)
                         : std::format("The game asks for {} to {} players' controllers.", least, most);
}

std::array<std::uint32_t, 3> RunControllerApplet(const ControllerRequest& request,
                                                 const std::function<std::vector<std::uint32_t>()>& connected,
                                                 ControllerScreen* screen, const std::atomic<bool>& stop) {
    constexpr std::chrono::milliseconds kLook{20};
    if (screen != nullptr) {
        const bool too_few = !request.Enough(connected());
        screen->Open(request.Text() +
                     (too_few ? " It goes on once they are connected." : " Close this window to go on."));
        while (!stop && screen->IsOpen() && !(too_few && request.Enough(connected()))) {
            std::this_thread::sleep_for(kLook);
        }
        screen->Close();
    }
    return request.Answer(connected());
}

}  // namespace biwa::rt::services
