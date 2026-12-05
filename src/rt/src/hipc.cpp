// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/hipc.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>

namespace biwa::rt::hipc {
namespace {

constexpr std::size_t kWord = 4;
constexpr std::size_t kMaxCount = 15;       // a header field of 4 bits
constexpr std::size_t kMaxRawWords = 1023;  // 10 bits

// The word at `index`, or nothing past the buffer's end.
class Words {
   public:
    explicit Words(std::span<const std::byte> buffer) : buffer_(buffer) {}
    [[nodiscard]] bool Has(std::size_t index, std::size_t count = 1) const {
        return index + count <= buffer_.size() / kWord;
    }
    [[nodiscard]] std::uint32_t operator[](std::size_t index) const {
        std::uint32_t word = 0;
        std::memcpy(&word, buffer_.data() + (index * kWord), kWord);
        return word;
    }

   private:
    std::span<const std::byte> buffer_;
};

std::unexpected<Error> Corrupt(std::string_view what) { return Failf(Errc::kCorrupt, "HIPC message: {}", what); }

// Its parts, in words: 2 header words, then the special header and what it announces, then the
// descriptors.
std::size_t DescriptorWords(const Message& message) {
    std::size_t words = 2;
    if (message.send_pid || !message.copy_handles.empty() || !message.move_handles.empty()) {
        words += 1 + (message.send_pid ? 2 : 0) + message.copy_handles.size() + message.move_handles.size();
    }
    return words + (2 * message.pointers.size()) +
           (3 * (message.sends.size() + message.receives.size() + message.exchanges.size()));
}

constexpr std::uint64_t kPointerAlignment = 0x10;  // the kernel's PointerTransferBufferAlignment

std::size_t ReceiveEntries(std::uint8_t type) {
    return type <= kReceiveListMessageBuffer ? 0 : type == kReceiveListOne ? 1 : type - 2U;
}

}  // namespace

Result<Message> Parse(std::span<const std::byte> buffer) {
    const Words words(buffer);
    if (!words.Has(0, 2)) {
        return Corrupt("no header");
    }
    Message message;
    const std::uint32_t header0 = words[0];
    const std::uint32_t header1 = words[1];
    message.tag = static_cast<std::uint16_t>(header0 & 0xFFFF);
    const std::size_t pointers = (header0 >> 16) & 0xF;
    const std::size_t sends = (header0 >> 20) & 0xF;
    const std::size_t receives = (header0 >> 24) & 0xF;
    const std::size_t exchanges = (header0 >> 28) & 0xF;
    const std::size_t raw_words = header1 & 0x3FF;
    message.receive_list_type = static_cast<std::uint8_t>((header1 >> 10) & 0xF);
    const std::size_t receive_list_words = (header1 >> 20) & 0x7FF;
    std::size_t at = 2;
    if ((header1 >> 31) != 0) {
        if (!words.Has(at)) {
            return Corrupt("no special header");
        }
        const std::uint32_t special = words[at++];
        message.send_pid = (special & 1) != 0;
        const std::size_t copies = (special >> 1) & 0xF;
        const std::size_t moves = (special >> 5) & 0xF;
        if (!words.Has(at, (message.send_pid ? 2 : 0) + copies + moves)) {
            return Corrupt("the handles go past the buffer");
        }
        if (message.send_pid) {
            message.pid = words[at] | (std::uint64_t{words[at + 1]} << 32);
            at += 2;
        }
        for (std::size_t i = 0; i < copies; ++i) {
            message.copy_handles.push_back(words[at++]);
        }
        for (std::size_t i = 0; i < moves; ++i) {
            message.move_handles.push_back(words[at++]);
        }
    }
    if (!words.Has(at, (2 * pointers) + (3 * (sends + receives + exchanges)))) {
        return Corrupt("the descriptors go past the buffer");
    }
    for (std::size_t i = 0; i < pointers; ++i, at += 2) {
        const std::uint32_t d0 = words[at];
        message.pointers.push_back({.address = words[at + 1] | (std::uint64_t{(d0 >> 12) & 0xF} << 32) |
                                               (std::uint64_t{(d0 >> 6) & 0x3F} << 36),
                                    .size = static_cast<std::uint16_t>(d0 >> 16),
                                    .index = static_cast<std::uint8_t>(d0 & 0x3F)});
    }
    for (std::vector<Buffer>* list : {&message.sends, &message.receives, &message.exchanges}) {
        const std::size_t count = list == &message.sends ? sends : list == &message.receives ? receives : exchanges;
        for (std::size_t i = 0; i < count; ++i, at += 3) {
            const std::uint32_t d2 = words[at + 2];
            list->push_back({.address = words[at + 1] | (std::uint64_t{(d2 >> 28) & 0xF} << 32) |
                                        (std::uint64_t{(d2 >> 2) & 0x3F'FFFF} << 36),
                             .size = words[at] | (std::uint64_t{(d2 >> 24) & 0xF} << 32),
                             .mode = static_cast<std::uint8_t>(d2 & 3)});
        }
    }
    if (!words.Has(at, raw_words)) {
        return Corrupt("the raw data goes past the buffer");
    }
    message.raw_offset = at * kWord;
    message.raw_size = raw_words * kWord;
    const std::size_t list_at = receive_list_words != 0 ? receive_list_words : at + raw_words;
    message.receive_list_offset = list_at * kWord;
    const std::size_t entries = ReceiveEntries(message.receive_list_type);
    if (entries != 0 && !words.Has(list_at, 2 * entries)) {
        return Corrupt("the receive list goes past the buffer");
    }
    for (std::size_t i = 0; i < entries; ++i) {
        const std::uint32_t e1 = words[list_at + (2 * i) + 1];
        message.receive_list.push_back({.address = words[list_at + (2 * i)] | (std::uint64_t{e1 & 0xFFFF} << 32),
                                        .size = static_cast<std::uint16_t>(e1 >> 16)});
    }
    return message;
}

std::size_t RawOffset(const Message& message) { return DescriptorWords(message) * kWord; }

std::optional<std::vector<Pointer>> PlaceReplyPointers(const Message& request, std::span<const Pointer> data,
                                                       std::uint64_t message_end, std::uint64_t message_space_end) {
    std::uint64_t key = 0;  // how far the pieces packed into one buffer go
    // The next piece of `size` in [base, end), after those before it; 0 when it does not fit.
    const auto pack = [&key](std::uint64_t base, std::uint64_t end, std::uint64_t size) -> std::uint64_t {
        const std::uint64_t start = base + key;
        const std::uint64_t at = (start + kPointerAlignment - 1) & ~(kPointerAlignment - 1);
        if (at < start || at + size <= at || at + size > end) {
            return 0;
        }
        key = at + size - base;
        return at;
    };
    std::vector<Pointer> placed;
    for (const Pointer& piece : data) {
        std::uint64_t at = 0;
        if (piece.size != 0) {
            if (request.receive_list_type == kReceiveListMessageBuffer) {
                at = pack(message_end, message_space_end, piece.size);
            } else if (request.receive_list_type == kReceiveListOne) {
                const ReceiveEntry& entry = request.receive_list.front();
                at = pack(entry.address, entry.address + entry.size, piece.size);
            } else if (request.receive_list_type > kReceiveListOne && piece.index < request.receive_list.size() &&
                       request.receive_list[piece.index].size >= piece.size) {
                at = request.receive_list[piece.index].address;
            }
            if (at == 0) {
                return std::nullopt;
            }
        }
        placed.push_back({.address = at, .size = piece.size, .index = piece.index});
    }
    return placed;
}

Status Write(const Message& message, std::span<const std::byte> raw, std::span<std::byte> buffer) {
    const std::size_t raw_words = (raw.size() + kWord - 1) / kWord;
    const std::size_t entries = ReceiveEntries(message.receive_list_type);
    if (message.copy_handles.size() > kMaxCount || message.move_handles.size() > kMaxCount ||
        message.pointers.size() > kMaxCount || message.sends.size() > kMaxCount ||
        message.receives.size() > kMaxCount || message.exchanges.size() > kMaxCount || raw_words > kMaxRawWords ||
        message.receive_list_type > kMaxCount || entries != message.receive_list.size()) {
        return Failf(Errc::kInvalidArgument, "HIPC message: more parts than its header can count");
    }
    const std::size_t at_raw = DescriptorWords(message);
    if ((at_raw + raw_words + (2 * entries)) * kWord > buffer.size()) {
        return Failf(Errc::kInvalidArgument, "HIPC message: {:#x} bytes do not fit in {:#x}",
                     (at_raw + raw_words + (2 * entries)) * kWord, buffer.size());
    }
    std::vector<std::uint32_t> words;
    const bool special = message.send_pid || !message.copy_handles.empty() || !message.move_handles.empty();
    words.push_back(message.tag | (static_cast<std::uint32_t>(message.pointers.size()) << 16) |
                    (static_cast<std::uint32_t>(message.sends.size()) << 20) |
                    (static_cast<std::uint32_t>(message.receives.size()) << 24) |
                    (static_cast<std::uint32_t>(message.exchanges.size()) << 28));
    words.push_back(static_cast<std::uint32_t>(raw_words) |
                    (static_cast<std::uint32_t>(message.receive_list_type & 0xF) << 10) | (special ? 1U << 31 : 0));
    if (special) {
        words.push_back((message.send_pid ? 1U : 0U) | (static_cast<std::uint32_t>(message.copy_handles.size()) << 1) |
                        (static_cast<std::uint32_t>(message.move_handles.size()) << 5));
        if (message.send_pid) {
            words.push_back(static_cast<std::uint32_t>(message.pid));
            words.push_back(static_cast<std::uint32_t>(message.pid >> 32));
        }
        words.insert(words.end(), message.copy_handles.begin(), message.copy_handles.end());
        words.insert(words.end(), message.move_handles.begin(), message.move_handles.end());
    }
    for (const Pointer& pointer : message.pointers) {
        words.push_back((pointer.index & 0x3FU) | static_cast<std::uint32_t>(((pointer.address >> 36) & 0x3F) << 6) |
                        static_cast<std::uint32_t>(((pointer.address >> 32) & 0xF) << 12) |
                        (static_cast<std::uint32_t>(pointer.size) << 16));
        words.push_back(static_cast<std::uint32_t>(pointer.address));
    }
    for (const std::vector<Buffer>* list : {&message.sends, &message.receives, &message.exchanges}) {
        for (const Buffer& b : *list) {
            words.push_back(static_cast<std::uint32_t>(b.size));
            words.push_back(static_cast<std::uint32_t>(b.address));
            words.push_back((b.mode & 3U) | static_cast<std::uint32_t>(((b.address >> 36) & 0x3F'FFFF) << 2) |
                            static_cast<std::uint32_t>(((b.size >> 32) & 0xF) << 24) |
                            static_cast<std::uint32_t>(((b.address >> 32) & 0xF) << 28));
        }
    }
    std::ranges::fill(buffer.first((at_raw + raw_words) * kWord), std::byte{0});
    std::memcpy(buffer.data(), words.data(), words.size() * kWord);
    if (!raw.empty()) {
        std::memcpy(buffer.data() + (at_raw * kWord), raw.data(), raw.size());
    }
    std::size_t list_at = (at_raw + raw_words) * kWord;
    for (const ReceiveEntry& entry : message.receive_list) {
        const std::array<std::uint32_t, 2> pair = {static_cast<std::uint32_t>(entry.address),
                                                   static_cast<std::uint32_t>((entry.address >> 32) & 0xFFFF) |
                                                       (static_cast<std::uint32_t>(entry.size) << 16)};
        std::memcpy(buffer.data() + list_at, pair.data(), sizeof pair);
        list_at += sizeof pair;
    }
    return {};
}

}  // namespace biwa::rt::hipc
