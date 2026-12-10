// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <span>

// Data the runtime carries in itself, written into sources at build time (cmake/BiwaEmbed.cmake).

namespace biwa::rt::embedded {

// DejaVu Sans (cmake/Dependencies.cmake), a TrueType font: the shared fonts' stand-in.
extern const unsigned char kStandardFont[];
extern const std::size_t kStandardFontSize;

inline std::span<const std::byte> StandardFont() { return std::as_bytes(std::span(kStandardFont, kStandardFontSize)); }

}  // namespace biwa::rt::embedded
