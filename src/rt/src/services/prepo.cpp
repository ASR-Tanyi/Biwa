// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// prepo:u, play reports: what a game says of how it is played, for the console to send to Nintendo.
// Biwa sends nothing anywhere: each report is accepted and dropped.

#include <memory>

#include "services.h"

namespace biwa::rt::services {
namespace {

class PlayReportService final : public ServiceObject {
   public:
    [[nodiscard]] std::string_view Name() const override { return "prepo:u"; }

    void Invoke(IpcContext& ctx) override {
        switch (ctx.command()) {
            case 10104:  // SaveReport(u64, the client's process ID), the event's name in a pointer buffer, the
                         // report in a send buffer
            case 10105:  // SaveReportWithUser(Uid, u64), the same
                return;
            default:
                ctx.NotImplemented(Name());
        }
    }
};

}  // namespace

std::shared_ptr<ServiceObject> MakePlayReportService() { return std::make_shared<PlayReportService>(); }

}  // namespace biwa::rt::services
