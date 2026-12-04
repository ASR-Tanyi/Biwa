// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// pctl, parental controls: a console with none set, so nothing is restricted.

#include <memory>

#include "services.h"

namespace biwa::rt::services {
namespace {

class ParentalControlService final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "pctl::IParentalControlService"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 1:  // Initialize: nothing to set up with no restrictions
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

class ParentalControlServiceFactory final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "pctl"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 1:  // CreateServiceWithoutInitialize(u64 reserved, the client's process ID)
                ctx.OutObject(std::make_shared<ParentalControlService>());
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeParentalControlServiceFactory() {
    return std::make_shared<ParentalControlServiceFactory>();
}

}  // namespace biwa::rt::services
