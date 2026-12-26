// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "icon.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include <stb_image.h>

namespace biwa::cli {
namespace {

constexpr std::array<std::uint32_t, 6> kSizes = {16, 32, 48, 64, 128, 256};  // pixels a side
constexpr int kChannels = 4;
constexpr int kLargestSide = 4096;

using Bytes = std::vector<std::byte>;

// Little-endian, as Windows files are (and every host Biwa runs on).
template <class T>
void Put(Bytes& out, T value) {
    const auto bytes = std::as_bytes(std::span(&value, 1));
    out.insert(out.end(), bytes.begin(), bytes.end());
}

struct Picture {  // RGBA
    std::vector<std::uint8_t> pixels = {};
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// The picture's pixels averaged down (or repeated) to `side` a side.
Picture Scaled(const Picture& from, std::uint32_t side) {
    Picture to{
        .pixels = std::vector<std::uint8_t>(std::size_t{side} * side * kChannels), .width = side, .height = side};
    const auto range = [side](std::uint32_t at, std::uint32_t size) {
        const std::uint32_t first = at * size / side;
        return std::pair{first, std::max(first + 1, (at + 1) * size / side)};
    };
    for (std::uint32_t y = 0; y < side; ++y) {
        const auto [top, bottom] = range(y, from.height);
        for (std::uint32_t x = 0; x < side; ++x) {
            const auto [left, right] = range(x, from.width);
            std::array<std::uint32_t, kChannels> sums{};
            for (std::uint32_t v = top; v < bottom; ++v) {
                for (std::uint32_t u = left; u < right; ++u) {
                    for (std::size_t c = 0; c < sums.size(); ++c) {
                        sums.at(c) += from.pixels[((((std::size_t{v} * from.width) + u) * kChannels) + c)];
                    }
                }
            }
            const std::uint32_t count = (bottom - top) * (right - left);
            for (std::size_t c = 0; c < sums.size(); ++c) {
                to.pixels[(((std::size_t{y} * side) + x) * kChannels) + c] =
                    static_cast<std::uint8_t>((sums.at(c) + (count / 2)) / count);
            }
        }
    }
    return to;
}

// An icon's picture as Windows keeps it: a BITMAPINFOHEADER, the rows of BGRA from the bottom up,
// and a mask of a bit a pixel (all shown).
Bytes Bitmap(const Picture& picture) {
    const std::uint32_t side = picture.width;
    const std::uint32_t mask_row = (side + 31) / 32 * 4;
    Bytes out;
    Put<std::uint32_t>(out, 40);  // the header's size
    Put(out, side);
    Put(out, side * 2);  // both halves
    Put<std::uint16_t>(out, 1);
    Put<std::uint16_t>(out, 32);
    for (int i = 0; i < 6; ++i) {  // uncompressed, sizes and colours by default
        Put<std::uint32_t>(out, 0);
    }
    for (std::uint32_t y = side; y-- > 0;) {
        for (std::uint32_t x = 0; x < side; ++x) {
            const std::uint8_t* const rgba = &picture.pixels[((std::size_t{y} * side) + x) * kChannels];
            for (const int channel : {2, 1, 0, 3}) {
                Put(out, rgba[channel]);
            }
        }
    }
    out.resize(out.size() + (std::size_t{mask_row} * side));
    return out;
}

// A resource of a numbered type and name.
void PutResource(Bytes& out, std::uint16_t type, std::uint16_t name, std::uint16_t flags, const Bytes& data) {
    constexpr std::uint16_t kNumber = 0xFFFF;
    constexpr std::uint16_t kUsEnglish = 0x409;
    Put(out, static_cast<std::uint32_t>(data.size()));
    Put<std::uint32_t>(out, 32);  // this header's size
    Put(out, kNumber);
    Put(out, type);
    Put(out, kNumber);
    Put(out, name);
    Put<std::uint32_t>(out, 0);  // the data's version
    Put(out, flags);
    Put(out, type == 0 ? std::uint16_t{0} : kUsEnglish);
    Put<std::uint32_t>(out, 0);  // the version, and what the file says of itself
    Put<std::uint32_t>(out, 0);
    out.insert(out.end(), data.begin(), data.end());
    out.resize((out.size() + 3) / 4 * 4);
}

}  // namespace

Result<std::vector<std::byte>> IconResource(std::span<const std::byte> jpeg) {
    int width = 0;
    int height = 0;
    int channels = 0;
    const auto* const data = reinterpret_cast<const stbi_uc*>(jpeg.data());
    const auto size = static_cast<int>(std::min<std::size_t>(jpeg.size(), std::numeric_limits<int>::max()));
    if (stbi_info_from_memory(data, size, &width, &height, &channels) == 0 || width > kLargestSide ||
        height > kLargestSide) {
        return Fail(Errc::kCorrupt, "the icon is not a JPEG picture");
    }
    const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
        stbi_load_from_memory(data, size, &width, &height, &channels, kChannels), &stbi_image_free);
    if (!pixels) {
        return Failf(Errc::kCorrupt, "the icon's picture: {}", stbi_failure_reason());
    }
    Picture picture{.width = static_cast<std::uint32_t>(width), .height = static_cast<std::uint32_t>(height)};
    picture.pixels.assign(pixels.get(), pixels.get() + (std::size_t{picture.width} * picture.height * kChannels));

    constexpr std::uint16_t kIcon = 3;  // Windows' numbers for a picture and for the icon they make
    constexpr std::uint16_t kIconGroup = 14;
    constexpr std::uint16_t kPictureFlags = 0x1010;  // movable, discardable
    constexpr std::uint16_t kGroupFlags = 0x1030;    // and pure
    Bytes out;
    PutResource(out, 0, 0, 0, {});  // what a .res begins with
    Bytes group;
    Put<std::uint16_t>(group, 0);
    Put<std::uint16_t>(group, 1);  // an icon
    Put<std::uint16_t>(group, static_cast<std::uint16_t>(kSizes.size()));
    std::uint16_t number = 0;
    for (const std::uint32_t side : kSizes) {
        const Bytes bitmap = Bitmap(Scaled(picture, side));
        PutResource(out, kIcon, ++number, kPictureFlags, bitmap);
        Put(group, static_cast<std::uint8_t>(side));  // 0 for 256
        Put(group, static_cast<std::uint8_t>(side));
        Put<std::uint16_t>(group, 0);  // no palette
        Put<std::uint16_t>(group, 1);
        Put<std::uint16_t>(group, 32);
        Put(group, static_cast<std::uint32_t>(bitmap.size()));
        Put(group, number);
    }
    PutResource(out, kIconGroup, 1, kGroupFlags, group);
    return out;
}

}  // namespace biwa::cli
