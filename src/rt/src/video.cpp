// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/video.h"

#include <cstring>
#include <deque>
#include <string>
#include <utility>

#include "vpx/vp8dx.h"
#include "vpx/vpx_decoder.h"

namespace biwa::rt::video {

struct Vp9Decoder::Impl {
    vpx_codec_ctx_t codec{};
    unsigned threads = 1;
    bool open = false;
    std::deque<Frame> frames;

    ~Impl() { Close(); }
    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    Status Open() {
        vpx_codec_dec_cfg_t config{};
        config.threads = threads;
        if (vpx_codec_dec_init(&codec, vpx_codec_vp9_dx(), &config, 0) != VPX_CODEC_OK) {
            return Failf(Errc::kInternal, "libvpx: no VP9 decoder: {}", vpx_codec_error(&codec));
        }
        open = true;
        // Rows of a frame on the threads as well as its tiles: a game's 1080p stream may have one tile
        // column a row.
        if (threads > 1) {
            vpx_codec_control(&codec, VP9D_SET_ROW_MT, 1);
        }
        return {};
    }
    void Close() {
        if (std::exchange(open, false)) {
            vpx_codec_destroy(&codec);
        }
    }

    // The frames libvpx has after a decode, as NV12.
    Status Collect() {
        vpx_codec_iter_t iterator = nullptr;
        while (const vpx_image_t* image = vpx_codec_get_frame(&codec, &iterator)) {
            if (image->fmt != VPX_IMG_FMT_I420) {
                return Failf(Errc::kUnsupported,
                             "a VP9 frame of pixel format {:#x}: only profile 0's (I420) is decoded",
                             static_cast<unsigned>(image->fmt));
            }
            Frame frame{.width = image->d_w, .height = image->d_h, .stride = (image->d_w + 1) & ~1U};
            const std::uint32_t chroma_width = (frame.width + 1) / 2;
            const std::uint32_t chroma_height = (frame.height + 1) / 2;
            frame.nv12.resize(static_cast<std::size_t>(frame.stride) * (frame.height + chroma_height));
            std::byte* out = frame.nv12.data();
            for (std::uint32_t row = 0; row < frame.height; ++row) {
                std::memcpy(
                    out + (static_cast<std::size_t>(row) * frame.stride),
                    image->planes[VPX_PLANE_Y] + (static_cast<std::ptrdiff_t>(row) * image->stride[VPX_PLANE_Y]),
                    frame.width);
            }
            std::byte* chroma = out + (static_cast<std::size_t>(frame.stride) * frame.height);
            for (std::uint32_t row = 0; row < chroma_height; ++row) {
                const unsigned char* u =
                    image->planes[VPX_PLANE_U] + (static_cast<std::ptrdiff_t>(row) * image->stride[VPX_PLANE_U]);
                const unsigned char* v =
                    image->planes[VPX_PLANE_V] + (static_cast<std::ptrdiff_t>(row) * image->stride[VPX_PLANE_V]);
                std::byte* line = chroma + (static_cast<std::size_t>(row) * frame.stride);
                for (std::size_t x = 0; x < chroma_width; ++x) {
                    line[2 * x] = static_cast<std::byte>(u[x]);
                    line[(2 * x) + 1] = static_cast<std::byte>(v[x]);
                }
            }
            frames.push_back(std::move(frame));
        }
        return {};
    }
};

Vp9Decoder::Vp9Decoder(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Vp9Decoder::~Vp9Decoder() = default;

Result<std::unique_ptr<Vp9Decoder>> Vp9Decoder::Create(unsigned threads) {
    auto impl = std::make_unique<Impl>();
    impl->threads = threads == 0 ? 1 : threads;
    BIWA_RETURN_IF_ERROR(impl->Open());
    return std::unique_ptr<Vp9Decoder>(new Vp9Decoder(std::move(impl)));
}

Status Vp9Decoder::Decode(std::span<const std::byte> data) {
    if (vpx_codec_decode(&impl_->codec, reinterpret_cast<const std::uint8_t*>(data.data()),
                         static_cast<unsigned>(data.size()), nullptr, 0) != VPX_CODEC_OK) {
        const char* detail = vpx_codec_error_detail(&impl_->codec);
        return Failf(Errc::kCorrupt, "libvpx cannot decode a VP9 frame of {} bytes: {}{}{}", data.size(),
                     vpx_codec_error(&impl_->codec), detail != nullptr ? ": " : "", detail != nullptr ? detail : "");
    }
    return impl_->Collect();
}

std::optional<Frame> Vp9Decoder::Next() {
    if (impl_->frames.empty()) {
        return std::nullopt;
    }
    Frame frame = std::move(impl_->frames.front());
    impl_->frames.pop_front();
    return frame;
}

Status Vp9Decoder::Reset() {
    impl_->frames.clear();
    impl_->Close();
    return impl_->Open();
}

}  // namespace biwa::rt::video
