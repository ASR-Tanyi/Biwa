// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// aoc:u, add-on content: the game's DLC (the work folder's aoc/). So far the session, which the
// SDK's initialization gets, and the mount check opening a user makes: none is mounted yet.

#include <memory>

#include "services.h"

namespace biwa::rt::services {
namespace {

class AddOnContentManager final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "aoc:u"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 50:  // CheckAddOnContentMountStatus(u64, the client's process ID): what is mounted is there
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeAddOnContentManager() { return std::make_shared<AddOnContentManager>(); }

}  // namespace biwa::rt::services
