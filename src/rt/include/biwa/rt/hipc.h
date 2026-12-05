// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "biwa/core/error.h"

// HIPC, the transport of Horizon's IPC (docs/design/05-runtime-os.md, "IPC"): how a message lies
// in its buffer (the thread-local region's first 0x100 bytes, or the guest's own pages for
// svcSendSyncRequestWithUserBuffer). Two header words; the special header with the client's
// process ID and the handles it copies and moves; the pointer (X), send (A), receive (B) and
// exchange (W) descriptors; the raw data; the receive list (C). What the raw data holds is the
// protocol's: CMIF or TIPC (biwa/rt/ipc.h).

namespace biwa::rt::hipc {

inline constexpr std::size_t kTlsMessageSize = 0x100;

// A pointer (X) descriptor: memory the kernel copies into the server's pointer buffer. In a
// reply, where the kernel copied the server's data into the client's receive list.
struct Pointer {
    std::uint64_t address = 0;
    std::uint16_t size = 0;
    std::uint8_t index = 0;  // which of the receive list's entries, for a reply
    friend bool operator==(const Pointer&, const Pointer&) = default;
};

// A send (A), receive (B) or exchange (W) descriptor: memory the kernel maps into the server.
struct Buffer {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
    std::uint8_t mode = 0;  // 0 normal, 1 non-secure, 3 non-device
    friend bool operator==(const Buffer&, const Buffer&) = default;
};

// An entry of the receive list (C): where the kernel may copy pointer data of the reply.
struct ReceiveEntry {
    std::uint64_t address = 0;
    std::uint16_t size = 0;
    friend bool operator==(const ReceiveEntry&, const ReceiveEntry&) = default;
};

// The header's receive list field: none, the message buffer itself, or entries (one for 2, n - 2
// for any n above).
inline constexpr std::uint8_t kReceiveListNone = 0;
inline constexpr std::uint8_t kReceiveListMessageBuffer = 1;
inline constexpr std::uint8_t kReceiveListOne = 2;

struct Message {
    std::uint16_t tag = 0;  // the message type: CMIF's command type, or TIPC's command + 16
    bool send_pid = false;
    std::uint64_t pid = 0;
    std::vector<std::uint32_t> copy_handles;
    std::vector<std::uint32_t> move_handles;
    std::vector<Pointer> pointers;
    std::vector<Buffer> sends;
    std::vector<Buffer> receives;
    std::vector<Buffer> exchanges;
    std::size_t raw_offset = 0;  // bytes from the buffer's start; Parse sets it, as does Write
    std::size_t raw_size = 0;    // bytes, a multiple of 4
    std::uint8_t receive_list_type = kReceiveListNone;
    std::size_t receive_list_offset = 0;  // bytes; Parse sets it
    std::vector<ReceiveEntry> receive_list;
};

// Reads the message in `buffer`. Errc::kCorrupt when one of its parts does not fit in it, or a
// count is more than its field holds.
Result<Message> Parse(std::span<const std::byte> buffer);

// Where the raw data of `message` starts: right after its headers and descriptors, in bytes.
[[nodiscard]] std::size_t RawOffset(const Message& message);

// Where the kernel copies a reply's pointer data in the client's memory (Horizon's
// ReceiveList::GetBuffer), by the request's receive list: into the client's message buffer after
// the reply's raw data (`message_end`, up to `message_space_end`), or into its one entry, each
// piece 16-byte aligned after the one before; or into the entry a piece's index names, which must
// hold it. `data`: the server's pointer descriptors (their sizes and indices); the result: the
// reply's, with the addresses (0 for an empty piece). Nothing when a piece does not fit: the
// kernel fails the reply with OutOfResource.
std::optional<std::vector<Pointer>> PlaceReplyPointers(const Message& request, std::span<const Pointer> data,
                                                       std::uint64_t message_end, std::uint64_t message_space_end);

// Writes `message` into `buffer`: its headers, descriptors and `raw` (padded to whole words) at
// RawOffset, and its receive list (receive_list_type entries) right after the raw data.
// Errc::kInvalidArgument when it does not fit, or has more of something than the header can say.
Status Write(const Message& message, std::span<const std::byte> raw, std::span<std::byte> buffer);

}  // namespace biwa::rt::hipc
