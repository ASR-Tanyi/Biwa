// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

// What libvpx's build would generate as vpx_config.c: the configuration, for vpx_codec_build_config.

#include "vpx/vpx_codec.h"

const char* vpx_codec_build_config(void) { return "Biwa's VP9 decoder build (third_party/libvpx/generate.sh)"; }
