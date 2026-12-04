// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "services/services.h"

namespace {

using biwa::rt::services::FormatLogPacket;

// A packet as nn::diag sends one: its 0x18-byte header, then chunks of a ULEB128 key, a ULEB128
// size and the bytes.
class Packet {
   public:
    explicit Packet(std::uint8_t severity) : bytes_(0x18) { bytes_[0x12] = static_cast<std::byte>(severity); }

    Packet& Chunk(std::uint64_t key, std::string_view value) {
        Uleb128(key);
        Uleb128(value.size());
        for (const char c : value) {
            bytes_.push_back(static_cast<std::byte>(c));
        }
        return *this;
    }
    Packet& Line(std::uint32_t line) {
        std::string value(sizeof line, '\0');
        std::memcpy(value.data(), &line, sizeof line);
        return Chunk(3, value);
    }
    // The header's payload size: what follows it, unless given.
    std::vector<std::byte> Bytes(std::uint32_t size = 0) {
        const std::uint32_t payload = size != 0 ? size : static_cast<std::uint32_t>(bytes_.size() - 0x18);
        std::memcpy(bytes_.data() + 0x14, &payload, sizeof payload);
        return bytes_;
    }

   private:
    void Uleb128(std::uint64_t value) {
        do {
            const auto low = static_cast<std::uint8_t>(value & 0x7F);
            value >>= 7;
            bytes_.push_back(static_cast<std::byte>(value != 0 ? (low | 0x80U) : low));
        } while (value != 0);
    }

    std::vector<std::byte> bytes_;
};

TEST(LmTest, FormatsTheTextAndWhereItCameFrom) {
    EXPECT_EQ(FormatLogPacket(Packet(1).Chunk(2, "hello\n").Chunk(4, "main.cpp").Line(42).Chunk(5, "Run").Bytes()),
              "info: hello (main.cpp:42 Run)");
    EXPECT_EQ(FormatLogPacket(Packet(3).Chunk(2, "no file").Bytes()), "error: no file");
    EXPECT_EQ(FormatLogPacket(Packet(2).Chunk(4, "a.cpp").Line(7).Chunk(2, "text").Bytes()), "warning: text (a.cpp:7)");
}

// The text of several chunks; a size of more than one ULEB128 byte; keys it does not show.
TEST(LmTest, JoinsTextChunks) {
    const std::string long_text(200, 'x');
    EXPECT_EQ(FormatLogPacket(Packet(0).Chunk(1, "\x01").Chunk(2, "a").Chunk(2, long_text).Chunk(7, "thread").Bytes()),
              "trace: a" + long_text);
}

// A packet as far as it holds together, and its header's size as the end of it.
TEST(LmTest, StopsAtWhatDoesNotFit) {
    EXPECT_EQ(FormatLogPacket(std::vector<std::byte>(4)), "a packet of 4 bytes, shorter than its header");
    std::vector<std::byte> cut = Packet(1).Chunk(2, "kept").Chunk(2, "lost").Bytes();
    cut.resize(cut.size() - 1);
    EXPECT_EQ(FormatLogPacket(cut), "info: kept");
    EXPECT_EQ(FormatLogPacket(Packet(1).Chunk(2, "kept").Chunk(2, "past").Bytes(6)), "info: kept");
    EXPECT_EQ(FormatLogPacket(Packet(9).Chunk(2, "odd").Bytes()), "severity?: odd");
}

}  // namespace
