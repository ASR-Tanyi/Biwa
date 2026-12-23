// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// aoc:u, add-on content: the game's DLC, which biwa extract leaves in the work folder as aoc/<index>.bin,
// each a RomFS. The SDK lists the indices, and mounts one by its data ID (the base ID, the program's +
// 0x1000, + its index) through fsp-srv. All there is is there from the start: preparing it does
// nothing, and the list never changes.

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "biwa/rt/kernel.h"
#include "services.h"

namespace biwa::rt::services {
namespace {

// The index a file of aoc/ is of; none if it is not one of extract's.
std::optional<std::uint32_t> IndexOf(const std::filesystem::path& file) {
    const std::string name = file.stem().string();
    std::uint32_t index = 0;
    const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), index);
    if (error != std::errc{} || end != name.data() + name.size() || index >= kAddOnContents ||
        file.extension() != ".bin") {
        return std::nullopt;
    }
    return index;
}

class AddOnContentManager final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "aoc:u"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 2:  // CountAddOnContent(u64, the client's process ID) -> u32
                ctx.Out(0, static_cast<std::uint32_t>(Contents(ctx).size()));
                return;
            case 3: {  // ListAddOnContent(u32 offset, u32 count, u64 process ID), B buffer of u32 -> u32 count
                const std::vector<std::uint32_t> contents = Contents(ctx);
                const GuestBuffer buffer = ctx.Receive(0);
                const std::size_t first = std::min<std::size_t>(ctx.In<std::uint32_t>(0), contents.size());
                const std::size_t count = std::min({contents.size() - first, std::size_t{ctx.In<std::uint32_t>(4)},
                                                    static_cast<std::size_t>(buffer.size / sizeof(std::uint32_t))});
                IpcContext::Write(buffer, std::as_bytes(std::span(contents).subspan(first, count)));
                ctx.Out(0, static_cast<std::uint32_t>(count));
                return;
            }
            case 5:  // GetAddOnContentBaseId(u64 process ID) -> u64
                ctx.Out(0, ctx.kernel().process().program_id + kFirstAddOnContent);
                return;
            case 7:   // PrepareAddOnContent(s32 index, u64 process ID)
            case 11:  // NotifyMountAddOnContent(u64 data ID)
            case 12:  // NotifyUnmountAddOnContent(u64 data ID)
            case 50:  // CheckAddOnContentMountStatus(u64 process ID): what is mounted is there
                return;
            case 8:   // GetAddOnContentListChangedEvent -> an event
            case 10:  // GetAddOnContentListChangedEventWithProcessId(u64 process ID)
                ctx.OutCopyHandle(changed_->readable);
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }

   private:
    // The indices there are, in order.
    static std::vector<std::uint32_t> Contents(const IpcContext& ctx) {
        std::vector<std::uint32_t> contents;
        std::error_code none;  // no folder: a game with none
        for (const auto& file : std::filesystem::directory_iterator(ctx.kernel().process().work / "aoc", none)) {
            if (const std::optional<std::uint32_t> index = IndexOf(file.path())) {
                contents.push_back(*index);
            }
        }
        std::ranges::sort(contents);
        return contents;
    }

    const std::shared_ptr<Event> changed_ = std::make_shared<Event>();
};

}  // namespace

std::filesystem::path AddOnContentFile(const std::filesystem::path& work, std::uint64_t index) {
    return work / "aoc" / std::format("{}.bin", index);
}

std::shared_ptr<ServiceObject> MakeAddOnContentManager() { return std::make_shared<AddOnContentManager>(); }

}  // namespace biwa::rt::services
