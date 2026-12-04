// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// ectx:aw, the error context writer: what the SDK records about an error for the console's error
// reports, which Biwa does not keep. So far only the session, which the SDK makes a domain.

#include <memory>

#include "services.h"

namespace biwa::rt::services {
namespace {

class ErrorContextWriter final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "ectx:aw"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakeErrorContextWriter() { return std::make_shared<ErrorContextWriter>(); }

}  // namespace biwa::rt::services
