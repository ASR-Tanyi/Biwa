// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/gpu/device.h"

#include <gtest/gtest.h>

#include <memory>

#include "biwa/core/error.h"

namespace {

using biwa::Errc;
using biwa::gpu::Device;

// A Vulkan 1.3 device, or a skip that says why the machine has none.
TEST(DeviceTest, MakesAVulkan13DeviceOrSaysWhyNot) {
    biwa::Result<std::unique_ptr<Device>> device = Device::Create();
    if (!device) {
        ASSERT_EQ(device.error().code(), Errc::kUnsupported) << device.error();
        EXPECT_TRUE(device.error().message().starts_with("no Vulkan 1.3 device: ")) << device.error();
        GTEST_SKIP() << device.error();
    }
    EXPECT_NE((*device)->description().find(", Vulkan 1."), std::string::npos) << (*device)->description();

    // Another device after the first is gone, and two at once.
    device->reset();
    const biwa::Result<std::unique_ptr<Device>> first = Device::Create();
    const biwa::Result<std::unique_ptr<Device>> second = Device::Create();
    ASSERT_TRUE(first && second);
    EXPECT_EQ((*first)->description(), (*second)->description());
}

}  // namespace
