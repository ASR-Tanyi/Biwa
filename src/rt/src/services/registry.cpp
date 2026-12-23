// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include <array>
#include <utility>

#include "services.h"

namespace biwa::rt {
namespace {

using Factory = std::shared_ptr<ServiceObject> (*)();

constexpr std::array kServices = {
    std::pair<std::string_view, Factory>{"acc:u0", services::MakeAccountService},
    std::pair<std::string_view, Factory>{"aoc:u", services::MakeAddOnContentManager},
    std::pair<std::string_view, Factory>{"apm", services::MakePerformanceManager},
    std::pair<std::string_view, Factory>{"audout:u", services::MakeAudioOutManager},
    std::pair<std::string_view, Factory>{"audren:u", services::MakeAudioRendererManager},
    std::pair<std::string_view, Factory>{"appletOE", services::MakeApplicationProxyService},
    std::pair<std::string_view, Factory>{"biwatest", services::MakeTestService},
    std::pair<std::string_view, Factory>{"ectx:aw", services::MakeErrorContextWriter},
    std::pair<std::string_view, Factory>{"fsp-srv", services::MakeFileSystemProxy},
    std::pair<std::string_view, Factory>{"hid", services::MakeHidServer},
    std::pair<std::string_view, Factory>{"hwopus", services::MakeOpusDecoderManager},
    std::pair<std::string_view, Factory>{"lm", services::MakeLogService},
    std::pair<std::string_view, Factory>{"pctl", services::MakeParentalControlServiceFactory},
    std::pair<std::string_view, Factory>{"pl:u", services::MakeSharedFontManager},
    std::pair<std::string_view, Factory>{"prepo:u", services::MakePlayReportService},
    std::pair<std::string_view, Factory>{"set", services::MakeSettingsServer},
    std::pair<std::string_view, Factory>{"time:u", services::MakeTimeService},
    std::pair<std::string_view, Factory>{"vi:m", services::MakeManagerDisplayRoot},
    std::pair<std::string_view, Factory>{"vi:s", services::MakeSystemDisplayRoot},
    std::pair<std::string_view, Factory>{"vi:u", services::MakeApplicationDisplayRoot},
};

}  // namespace

std::shared_ptr<ServiceObject> OpenNamedPort(std::string_view name) {
    return name == "sm:" ? services::MakeServiceManager() : nullptr;
}

std::shared_ptr<ServiceObject> OpenService(std::string_view name) {
    for (const auto& [service, make] : kServices) {
        if (service == name) {
            return make();
        }
    }
    return nullptr;
}

}  // namespace biwa::rt
