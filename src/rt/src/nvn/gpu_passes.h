// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "biwa/gpu/commands.h"
#include "biwa/gpu/device.h"

namespace biwa::rt::nvn {

// The formats games draw into, by name; others by number.
inline std::string FormatName(gpu::Format format) {
    using enum gpu::Format;
    constexpr auto kNames = std::to_array<std::pair<gpu::Format, const char*>>({{kRgba8Unorm, "RGBA8"},
                                                                                {kRgba8Srgb, "RGBA8sRGB"},
                                                                                {kR11G11B10Float, "R11G11B10F"},
                                                                                {kR8Unorm, "R8"},
                                                                                {kRg8Unorm, "RG8"},
                                                                                {kR16Unorm, "R16"},
                                                                                {kRg16Unorm, "RG16"},
                                                                                {kRgba16Unorm, "RGBA16"},
                                                                                {kR16Float, "R16F"},
                                                                                {kRg16Float, "RG16F"},
                                                                                {kRgba16Float, "RGBA16F"},
                                                                                {kR32Float, "R32F"},
                                                                                {kRg32Float, "RG32F"},
                                                                                {kRgba32Float, "RGBA32F"},
                                                                                {kRgb10A2Unorm, "RGB10A2"},
                                                                                {kB5G6R5Unorm, "B5G6R5"}});
    const auto name = std::ranges::find(kNames, format, &std::pair<gpu::Format, const char*>::first);
    return name != kNames.end() ? name->second : std::format("format {}", static_cast<int>(format));
}

// A frame's GPU time by pass (gpu::Device::Pass), for --stats: the longest of `passes`, which
// `frames` frames made.
inline std::string GpuPasses(std::span<const gpu::Device::Pass> passes, double frames) {
    using Pass = gpu::Device::Pass;
    constexpr std::size_t kMost = 12;
    const auto ms = [&](std::uint64_t ns) { return static_cast<double>(ns) / 1e6 / frames; };
    const auto millions = [&](std::uint64_t count) { return static_cast<double>(count) / 1e6 / frames; };
    std::uint64_t total = 0;
    for (const Pass& pass : passes) {
        total += pass.ns;
    }
    std::string text = std::format("biwa: gpu passes: {:.2f} ms a frame", ms(total));
    for (const Pass& pass : passes.first(std::min(passes.size(), kMost))) {
        text += std::format("; {:.2f} ms: ", ms(pass.ns));
        const double times = static_cast<double>(pass.passes) / frames;
        const double draws = static_cast<double>(pass.draws) / frames;
        switch (pass.key.kind) {
            case Pass::Kind::kRendering: {
                text += std::format("{:.1f} x {}x{}", times, pass.key.width, pass.key.height);
                for (const gpu::Format format : pass.key.colors) {
                    text += " " + FormatName(format);
                }
                text += pass.key.depth ? " depth" : "";
                text += pass.key.samples > 1 ? std::format(" of {} samples", pass.key.samples) : "";
                text += pass.key.stored ? " (stored to elsewhere)" : "";
                const double texels = static_cast<double>(pass.key.width) * pass.key.height *
                                      static_cast<double>(std::max<std::uint64_t>(pass.passes, 1));
                text += std::format(", {:.1f} draws, {:.3f}M vertices, {:.2f}M fragments ({:.1f} a texel)", draws,
                                    millions(pass.vertices), millions(pass.fragments),
                                    static_cast<double>(pass.fragments) / texels);
                break;
            }
            case Pass::Kind::kCompute:
                text += std::format(
                    "{:.1f} x compute, {:.1f} dispatches of {:.0f} workgroups, {:.2f}M invocations", times, draws,
                    static_cast<double>(pass.workgroups) / static_cast<double>(std::max<std::uint64_t>(pass.draws, 1)),
                    millions(pass.compute));
                if (pass.copied != 0) {
                    text += std::format(", {:.3f} MB of buffers copied", millions(pass.copied));
                }
                if (pass.left != 0) {
                    text += std::format(", {:.1f} buffers of {:.1f} MB left in the game's memory",
                                        static_cast<double>(pass.left) / frames, millions(pass.left_bytes));
                }
                break;
            case Pass::Kind::kUpload:
                text += std::format("{:.1f} x textures uploaded", times);
                break;
            case Pass::Kind::kUpdate:
                text += std::format("{:.1f} x buffers updated", times);
                break;
            case Pass::Kind::kTargetCopy:
                text += std::format("{:.1f} x targets copied to sample", times);
                break;
            case Pass::Kind::kCopy:
                text += std::format("{:.1f} x copies and clears", times);
                break;
            case Pass::Kind::kPresent:
                text += "to the window";
                break;
        }
        if (pass.general != 0) {
            text += std::format(", {:.1f} textures in the general layout", static_cast<double>(pass.general) / frames);
        }
        // The programs that draw the most of it.
        std::vector<std::pair<std::uint64_t, std::uint32_t>> programs;
        programs.reserve(pass.programs.size());
        for (const auto& [program, count] : pass.programs) {
            programs.emplace_back(count, program);
        }
        std::ranges::sort(programs, std::ranges::greater{});
        constexpr std::size_t kPrograms = 3;
        for (std::size_t i = 0; i < std::min(programs.size(), kPrograms); ++i) {
            text += std::format("{} {:08x}", i == 0 ? ", shaders" : "", programs[i].second);
            if (programs.size() > 1) {
                text += std::format(" ({:.1f})", static_cast<double>(programs[i].first) / frames);
            }
        }
        if (programs.size() > kPrograms) {
            text += std::format(" and {} others", programs.size() - kPrograms);
        }
    }
    if (passes.size() > kMost) {
        std::uint64_t rest = 0;
        for (const Pass& pass : passes.subspan(kMost)) {
            rest += pass.ns;
        }
        text += std::format("; {:.2f} ms: {} other kinds", ms(rest), passes.size() - kMost);
    }
    return text;
}

}  // namespace biwa::rt::nvn
