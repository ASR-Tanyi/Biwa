// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/hipc.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "biwa/core/error.h"

namespace {

namespace hipc = biwa::rt::hipc;
using biwa::Errc;

std::vector<std::byte> Bytes(std::span<const std::uint32_t> words) {
    std::vector<std::byte> bytes(words.size() * 4);
    std::memcpy(bytes.data(), words.data(), bytes.size());
    return bytes;
}

std::vector<std::uint32_t> Words(std::span<const std::byte> bytes, std::size_t count) {
    std::vector<std::uint32_t> words(count);
    std::memcpy(words.data(), bytes.data(), count * 4);
    return words;
}

// A request with every part, in the words a client (libnx's hipcMakeRequest) writes: addresses
// and sizes with their high bits, which each descriptor keeps in its own fields.
constexpr std::array<std::uint32_t, 22> kEveryPart = {
    0x1111'0004,                            // type 4; one X, one A, one B, one W
    0x8000'0C02,                            // two raw words, a receive list of one entry (3), a special header
    0x0000'0023,                            // the process ID, one copied handle, one moved
    0x0000'0081, 0x0000'0000,               // the process ID, which the kernel fills in
    0x0000'1234,                            // copied
    0x0000'5678,                            // moved
    0x0100'A085, 0x9876'5432,               // X: index 5, 0x100 bytes at 0x2A'9876'5432
    0x0000'0010, 0x89AB'CDEF, 0x7548'D159,  // A: 0x5'0000'0010 bytes at 0x0123'4567'89AB'CDEF, mode 1
    0x0000'0020, 0x0000'1000, 0x0000'0000,  // B: 0x20 bytes at 0x1000
    0x0000'0030, 0x0000'2000, 0x0000'0003,  // W: 0x30 bytes at 0x2000, mode 3
    0x1122'3344, 0x5566'7788,               // raw data
    0x1234'5678, 0x0200'ABCD,               // C: 0x200 bytes at 0xABCD'1234'5678
};

hipc::Message EveryPart() {
    hipc::Message message;
    message.tag = 4;
    message.send_pid = true;
    message.pid = 0x81;
    message.copy_handles = {0x1234};
    message.move_handles = {0x5678};
    message.pointers = {{.address = 0x2A'9876'5432, .size = 0x100, .index = 5}};
    message.sends = {{.address = 0x0123'4567'89AB'CDEF, .size = 0x5'0000'0010, .mode = 1}};
    message.receives = {{.address = 0x1000, .size = 0x20, .mode = 0}};
    message.exchanges = {{.address = 0x2000, .size = 0x30, .mode = 3}};
    message.receive_list_type = 3;
    message.receive_list = {{.address = 0xABCD'1234'5678, .size = 0x200}};
    return message;
}

TEST(HipcTest, ParsesEveryPartOfARequest) {
    std::vector<std::byte> buffer = Bytes(kEveryPart);
    buffer.resize(hipc::kTlsMessageSize);
    const biwa::Result<hipc::Message> parsed = hipc::Parse(buffer);
    ASSERT_TRUE(parsed) << parsed.error().message();
    const hipc::Message expected = EveryPart();
    EXPECT_EQ(parsed->tag, 4);
    EXPECT_TRUE(parsed->send_pid);
    EXPECT_EQ(parsed->pid, 0x81U);
    EXPECT_EQ(parsed->copy_handles, expected.copy_handles);
    EXPECT_EQ(parsed->move_handles, expected.move_handles);
    EXPECT_EQ(parsed->pointers, expected.pointers);
    EXPECT_EQ(parsed->sends, expected.sends);
    EXPECT_EQ(parsed->receives, expected.receives);
    EXPECT_EQ(parsed->exchanges, expected.exchanges);
    EXPECT_EQ(parsed->raw_offset, 18U * 4);
    EXPECT_EQ(parsed->raw_size, 8U);
    EXPECT_EQ(parsed->receive_list_type, 3);
    EXPECT_EQ(parsed->receive_list_offset, 20U * 4);
    EXPECT_EQ(parsed->receive_list, expected.receive_list);
}

TEST(HipcTest, WritesTheWordsAClientWould) {
    std::array<std::byte, hipc::kTlsMessageSize> buffer{};
    buffer.fill(std::byte{0xEE});
    const std::array<std::uint32_t, 2> raw = {0x1122'3344, 0x5566'7788};
    const hipc::Message message = EveryPart();
    ASSERT_TRUE(hipc::Write(message, std::as_bytes(std::span(raw)), buffer));
    EXPECT_EQ(Words(buffer, kEveryPart.size()), std::vector<std::uint32_t>(kEveryPart.begin(), kEveryPart.end()));
    EXPECT_EQ(hipc::RawOffset(message), 18U * 4);
}

// What libnx writes for the simplest request: no special header, no descriptors.
TEST(HipcTest, ParsesAPlainRequest) {
    constexpr std::array<std::uint32_t, 4> kPlain = {0x0000'0011, 0x0000'0002, 0xAAAA'AAAA, 0xBBBB'BBBB};
    const biwa::Result<hipc::Message> parsed = hipc::Parse(Bytes(kPlain));
    ASSERT_TRUE(parsed) << parsed.error().message();
    EXPECT_EQ(parsed->tag, 0x11);
    EXPECT_FALSE(parsed->send_pid);
    EXPECT_TRUE(parsed->copy_handles.empty());
    EXPECT_TRUE(parsed->move_handles.empty());
    EXPECT_EQ(parsed->raw_offset, 8U);
    EXPECT_EQ(parsed->raw_size, 8U);
    EXPECT_TRUE(parsed->receive_list.empty());
}

// The receive list where the header's offset puts it; a single entry for type 2; none for the
// message buffer (type 1).
TEST(HipcTest, FindsTheReceiveList) {
    std::array<std::uint32_t, 0x40> words{};
    words[0] = 4;
    words[1] = 1U | (4U << 10) | (0x30U << 20);  // one raw word; two entries at word 0x30
    words[0x30] = 0x1000;
    words[0x31] = 0x0010'0000;
    words[0x32] = 0x2000;
    words[0x33] = 0x0020'0001;
    biwa::Result<hipc::Message> parsed = hipc::Parse(Bytes(words));
    ASSERT_TRUE(parsed) << parsed.error().message();
    EXPECT_EQ(parsed->receive_list_offset, 0x30U * 4);
    EXPECT_EQ(parsed->receive_list, (std::vector<hipc::ReceiveEntry>{{.address = 0x1000, .size = 0x10},
                                                                     {.address = 0x1'0000'2000, .size = 0x20}}));

    words[1] = 1U | (2U << 10);
    words[3] = 0x3000;
    words[4] = 0x0040'0000;
    parsed = hipc::Parse(Bytes(words));
    ASSERT_TRUE(parsed) << parsed.error().message();
    EXPECT_EQ(parsed->receive_list, (std::vector<hipc::ReceiveEntry>{{.address = 0x3000, .size = 0x40}}));

    words[1] = 1U | (1U << 10);
    parsed = hipc::Parse(Bytes(words));
    ASSERT_TRUE(parsed) << parsed.error().message();
    EXPECT_TRUE(parsed->receive_list.empty());
}

TEST(HipcTest, RoundTripsAReplyWithHandlesAndAPointer) {
    hipc::Message reply;
    reply.tag = 0x10;
    reply.copy_handles = {1, 2, 3};
    reply.move_handles = {4};
    reply.pointers = {{.address = 0x3FF'FFFF'FFFF, .size = 0xFFFF, .index = 0x3F}};
    std::array<std::byte, 0x40> buffer{};
    const std::array<std::byte, 5> raw = {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}};
    ASSERT_TRUE(hipc::Write(reply, raw, buffer));
    const biwa::Result<hipc::Message> parsed = hipc::Parse(buffer);
    ASSERT_TRUE(parsed) << parsed.error().message();
    EXPECT_EQ(parsed->tag, 0x10);
    EXPECT_FALSE(parsed->send_pid);
    EXPECT_EQ(parsed->copy_handles, reply.copy_handles);
    EXPECT_EQ(parsed->move_handles, reply.move_handles);
    EXPECT_EQ(parsed->pointers, reply.pointers);
    EXPECT_EQ(parsed->raw_size, 8U);  // whole words, the last padded with zeros
    const std::array<std::byte, 8> padded = {std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
                                             std::byte{5}, std::byte{0}, std::byte{0}, std::byte{0}};
    EXPECT_TRUE(std::ranges::equal(std::span(buffer).subspan(parsed->raw_offset, 8), padded));
}

// A reply's pointer data where the kernel puts it, by the request's receive list.
TEST(HipcTest, PlacesReplyPointerDataAsTheKernelDoes) {
    using Pointers = std::vector<hipc::Pointer>;
    const std::array<hipc::Pointer, 3> data = {
        {{.size = 5, .index = 0}, {.size = 0, .index = 1}, {.size = 0x10, .index = 2}}};
    hipc::Message request;

    // The client's message buffer: after the reply's raw data, each piece 16-byte aligned after the
    // one before; an empty piece has no address.
    request.receive_list_type = hipc::kReceiveListMessageBuffer;
    std::optional<Pointers> placed = hipc::PlaceReplyPointers(request, data, 0x1008, 0x1100);
    EXPECT_EQ(placed.value_or(Pointers{}), (Pointers{{.address = 0x1010, .size = 5, .index = 0},
                                                     {.address = 0, .size = 0, .index = 1},
                                                     {.address = 0x1020, .size = 0x10, .index = 2}}));
    EXPECT_FALSE(hipc::PlaceReplyPointers(request, data, 0x1008, 0x102F));  // a byte short

    // One entry: packed the same way, from the entry's start.
    request.receive_list_type = hipc::kReceiveListOne;
    request.receive_list = {{.address = 0x2004, .size = 0x2C}};
    placed = hipc::PlaceReplyPointers(request, data, 0, 0);
    EXPECT_EQ(placed.value_or(Pointers{}), (Pointers{{.address = 0x2010, .size = 5, .index = 0},
                                                     {.address = 0, .size = 0, .index = 1},
                                                     {.address = 0x2020, .size = 0x10, .index = 2}}));
    request.receive_list[0].size = 0x2B;
    EXPECT_FALSE(hipc::PlaceReplyPointers(request, data, 0, 0));

    // Entries: each piece into the one its index names, which must hold it.
    request.receive_list_type = 5;
    request.receive_list = {{.address = 0x3000, .size = 8}, {}, {.address = 0x4000, .size = 0x10}};
    placed = hipc::PlaceReplyPointers(request, data, 0, 0);
    EXPECT_EQ(placed.value_or(Pointers{}), (Pointers{{.address = 0x3000, .size = 5, .index = 0},
                                                     {.address = 0, .size = 0, .index = 1},
                                                     {.address = 0x4000, .size = 0x10, .index = 2}}));
    request.receive_list[2].size = 0xF;
    EXPECT_FALSE(hipc::PlaceReplyPointers(request, data, 0, 0));
    const std::array<hipc::Pointer, 1> past = {{{.size = 1, .index = 3}}};
    EXPECT_FALSE(hipc::PlaceReplyPointers(request, past, 0, 0));

    // No receive list: only empty pieces.
    request.receive_list_type = hipc::kReceiveListNone;
    request.receive_list.clear();
    EXPECT_FALSE(hipc::PlaceReplyPointers(request, data, 0x1008, 0x1100));
    const std::array<hipc::Pointer, 1> empty = {{{.size = 0, .index = 0}}};
    placed = hipc::PlaceReplyPointers(request, empty, 0x1008, 0x1100);
    EXPECT_EQ(placed.value_or(Pointers{}), (Pointers{{.address = 0, .size = 0, .index = 0}}));
}

TEST(HipcTest, RejectsAMessageThatDoesNotFit) {
    const auto corrupt = [](std::span<const std::uint32_t> words) {
        const biwa::Result<hipc::Message> parsed = hipc::Parse(Bytes(words));
        return !parsed && parsed.error().code() == Errc::kCorrupt;
    };
    EXPECT_TRUE(corrupt(std::array<std::uint32_t, 1>{4}));                                 // half a header
    EXPECT_TRUE(corrupt(std::array<std::uint32_t, 2>{4, 0x8000'0000}));                    // no special header
    EXPECT_TRUE(corrupt(std::array<std::uint32_t, 4>{4, 0x8000'0000, 0x1E, 1}));           // 15 copies
    EXPECT_TRUE(corrupt(std::array<std::uint32_t, 4>{4, 0x8000'0000, 0x1, 0x81}));         // half a process ID
    EXPECT_TRUE(corrupt(std::array<std::uint32_t, 4>{0x0002'0004, 0, 0, 0}));              // two X go past
    EXPECT_TRUE(corrupt(std::array<std::uint32_t, 4>{0x0010'0004, 0, 0, 0}));              // A goes past
    EXPECT_TRUE(corrupt(std::array<std::uint32_t, 4>{4, 3, 0, 0}));                        // raw data goes past
    EXPECT_TRUE(corrupt(std::array<std::uint32_t, 4>{4, 4U << 10, 0, 0}));                 // two entries go past
    EXPECT_TRUE(corrupt(std::array<std::uint32_t, 4>{4, (2U << 10) | (3U << 20), 0, 0}));  // at word 3, past
}

TEST(HipcTest, RefusesToWriteWhatItsHeaderCannotSay) {
    std::array<std::byte, hipc::kTlsMessageSize> buffer{};
    const auto invalid = [&](const hipc::Message& message, std::size_t raw_size = 0) {
        const std::vector<std::byte> raw(raw_size);
        const biwa::Status written = hipc::Write(message, raw, buffer);
        return !written && written.error().code() == Errc::kInvalidArgument;
    };
    hipc::Message message;
    message.copy_handles.resize(16);
    EXPECT_TRUE(invalid(message));
    message = {};
    message.pointers.resize(16);
    EXPECT_TRUE(invalid(message));
    message = {};
    message.receive_list_type = 3;  // one entry, and none given
    EXPECT_TRUE(invalid(message));
    message = {};
    message.receive_list_type = 16;
    message.receive_list.resize(14);
    EXPECT_TRUE(invalid(message));
    EXPECT_TRUE(invalid({}, hipc::kTlsMessageSize - 4));  // with its header, past the buffer
    EXPECT_FALSE(invalid({}, hipc::kTlsMessageSize - 8));
}

}  // namespace
