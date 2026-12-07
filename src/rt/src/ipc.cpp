// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/rt/ipc.h"

#include <algorithm>
#include <format>
#include <optional>

#include "biwa/a64/a64_sem.h"
#include "biwa/rt/dispatch.h"
#include "biwa/rt/kernel.h"
#include "biwa/rt/report.h"

namespace biwa::rt {
namespace {

constexpr std::uint32_t kCmifIn = 0x4943'4653;   // "SFCI"
constexpr std::uint32_t kCmifOut = 0x4F43'4653;  // "SFCO"
constexpr std::size_t kCmifHeader = 16;          // magic, version, command or result, token
constexpr std::size_t kDomainHeader = 16;

// Message types.
constexpr std::uint16_t kCmifClose = 2;
constexpr std::uint16_t kCmifRequest = 4;
constexpr std::uint16_t kCmifControl = 5;
constexpr std::uint16_t kCmifRequestWithContext = 6;
constexpr std::uint16_t kCmifControlWithContext = 7;
constexpr std::uint16_t kTipcClose = 15;
constexpr std::uint16_t kTipcFirst = 16;

// Domain request types.
constexpr std::uint8_t kDomainSend = 1;
constexpr std::uint8_t kDomainClose = 2;

// Control commands.
constexpr std::uint32_t kConvertCurrentObjectToDomain = 0;
constexpr std::uint32_t kCopyFromCurrentDomain = 1;
constexpr std::uint32_t kCloneCurrentObject = 2;
constexpr std::uint32_t kQueryPointerBufferSize = 3;
constexpr std::uint32_t kCloneCurrentObjectEx = 4;

// Where the out pointer sizes are counted from in a CMIF request's raw data, before its domain
// part: the 16 bytes the client keeps for alignment and the SFCI header (libnx's
// cmifMakeRequest, Atmosphère's GetUnfixedOutPointerSizeOffset).
constexpr std::size_t kSizesBase = 32;

std::size_t Align16(std::size_t offset) { return (offset + 15) & ~std::size_t{15}; }

template <class T>
T Load(std::span<const std::byte> bytes, std::size_t offset) {
    T value{};
    if (offset + sizeof(T) <= bytes.size()) {
        std::memcpy(&value, bytes.data() + offset, sizeof(T));
    }
    return value;
}

template <class T>
void Append(std::vector<std::byte>& bytes, const T& value) {
    const auto* begin = reinterpret_cast<const std::byte*>(&value);
    bytes.insert(bytes.end(), begin, begin + sizeof(T));
}

std::uint32_t AddHandle(Kernel& kernel, std::shared_ptr<KernelObject> object) {
    const std::optional<std::uint32_t> handle = kernel.handles().Add(std::move(object));
    if (!handle) {
        StopRequest("the reply's handles do not fit in the handle table");
    }
    return *handle;
}

// Whether the client may use every buffer of the request as its descriptor says.
bool BuffersUsable(const Kernel& kernel, const hipc::Message& request) {
    const auto usable = [&](std::uint64_t address, std::uint64_t size, std::uint32_t permission) {
        return size == 0 || kernel.memory().HasPermission(address, size, permission);
    };
    constexpr std::uint32_t kRead = kPermissionRead;
    constexpr std::uint32_t kWrite = kPermissionWrite;
    return std::ranges::all_of(request.sends,
                               [&](const hipc::Buffer& b) { return usable(b.address, b.size, kRead); }) &&
           std::ranges::all_of(request.receives,
                               [&](const hipc::Buffer& b) { return usable(b.address, b.size, kWrite); }) &&
           std::ranges::all_of(request.exchanges,
                               [&](const hipc::Buffer& b) { return usable(b.address, b.size, kRead | kWrite); }) &&
           std::ranges::all_of(request.pointers,
                               [&](const hipc::Pointer& p) { return usable(p.address, p.size, kRead); }) &&
           std::ranges::all_of(request.receive_list,
                               [&](const hipc::ReceiveEntry& e) { return usable(e.address, e.size, kWrite); });
}

// The reply's handles in the client's table: copies, then moves (the objects given as sessions
// first, as clients read them).
hipc::Message ReplyHeader(Kernel& kernel, std::uint16_t tag, IpcContext::Reply& reply, Domain* domain,
                          std::vector<std::uint32_t>& object_ids) {
    hipc::Message header;
    header.tag = tag;
    for (std::shared_ptr<KernelObject>& object : reply.copies) {
        header.copy_handles.push_back(AddHandle(kernel, std::move(object)));
    }
    for (std::shared_ptr<ServiceObject>& object : reply.objects) {
        if (domain != nullptr) {
            const std::scoped_lock lock(domain->mutex);
            const std::uint32_t id = domain->next_object++;
            domain->objects.emplace(id, std::move(object));
            object_ids.push_back(id);
        } else {
            header.move_handles.push_back(AddHandle(kernel, std::make_shared<Session>(std::move(object))));
        }
    }
    for (std::shared_ptr<KernelObject>& object : reply.moves) {  // a null one is handle 0 (a refused TIPC command's)
        header.move_handles.push_back(object == nullptr ? 0 : AddHandle(kernel, std::move(object)));
    }
    return header;
}

void WriteReply(const hipc::Message& header, std::span<const std::byte> raw, std::span<std::byte> message) {
    if (Status written = hipc::Write(header, raw, message); !written) {
        StopRequest(std::format("the reply does not fit in the message buffer: {}", written.error().message()));
    }
}

// The client's message buffer the reply goes into, and the request it answers.
struct ReplyTo {
    std::span<std::byte> message;
    std::uint64_t address;  // the message buffer's, in guest memory
    const hipc::Message& request;
};

// Where the reply's raw data starts: after its headers and descriptors, which are counted before
// its handles are made.
std::size_t ReplyRawOffset(const IpcContext::Reply& reply, bool domain) {
    hipc::Message shape;
    shape.copy_handles.resize(reply.copies.size());
    shape.move_handles.resize(reply.moves.size() + (domain ? 0 : reply.objects.size()));
    shape.pointers.resize(reply.pointers.size());
    return hipc::RawOffset(shape);
}

// Copies the reply's pointer data where the kernel would (hipc::PlaceReplyPointers), the reply's
// raw data being `raw_size` bytes from `raw_offset`: its descriptors, or nothing when it does not
// fit.
std::optional<std::vector<hipc::Pointer>> SendPointers(const IpcContext::Reply& reply, const ReplyTo& to,
                                                       std::size_t raw_offset, std::size_t raw_size) {
    std::vector<hipc::Pointer> pieces;
    pieces.reserve(reply.pointers.size());
    for (const IpcContext::PointerData& piece : reply.pointers) {
        pieces.push_back({.size = static_cast<std::uint16_t>(piece.bytes.size()), .index = piece.index});
    }
    const std::uint64_t end = to.address + raw_offset + ((raw_size + 3) & ~std::size_t{3});
    std::optional<std::vector<hipc::Pointer>> placed =
        hipc::PlaceReplyPointers(to.request, pieces, end, to.address + to.message.size());
    if (!placed) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < pieces.size(); ++i) {
        const std::vector<std::byte>& bytes = reply.pointers[i].bytes;
        const std::uint64_t at = (*placed)[i].address;
        if (bytes.empty()) {
            continue;
        }
        if (to.request.receive_list_type == hipc::kReceiveListMessageBuffer) {
            std::memcpy(to.message.data() + (at - to.address), bytes.data(), bytes.size());
        } else {
            std::memcpy(sem_host(at), bytes.data(), bytes.size());
        }
    }
    return placed;
}

// A CMIF reply: padding to the first 16-byte boundary, the domain's header, "SFCO" with the
// result, the outputs, the domain's new object IDs. Returns svcSendSyncRequest's result.
std::uint32_t WriteCmifReply(Kernel& kernel, IpcContext::Reply reply, Domain* domain, const ReplyTo& to) {
    const bool in_domain = domain != nullptr;
    const std::size_t raw_offset = ReplyRawOffset(reply, in_domain);
    const std::size_t padding = Align16(raw_offset) - raw_offset;
    const std::size_t raw_size = padding + (in_domain ? kDomainHeader : 0) + kCmifHeader + reply.out.size() +
                                 (in_domain ? 4 * reply.objects.size() : 0);
    std::optional<std::vector<hipc::Pointer>> pointers = SendPointers(reply, to, raw_offset, raw_size);
    if (!pointers) {
        return kResultOutOfResource;
    }
    std::vector<std::uint32_t> object_ids;
    hipc::Message header = ReplyHeader(kernel, 0, reply, domain, object_ids);
    header.pointers = std::move(*pointers);
    std::vector<std::byte> raw(padding);
    if (in_domain) {
        Append(raw, static_cast<std::uint32_t>(object_ids.size()));
        raw.resize(raw.size() + kDomainHeader - 4);
    }
    Append(raw, kCmifOut);
    Append(raw, std::uint32_t{0});
    Append(raw, reply.result);
    Append(raw, std::uint32_t{0});
    raw.insert(raw.end(), reply.out.begin(), reply.out.end());
    for (const std::uint32_t id : object_ids) {
        Append(raw, id);
    }
    WriteReply(header, raw, to.message);
    return kResultSuccess;
}

struct Translated {
    std::vector<std::shared_ptr<KernelObject>> copied;
    std::vector<std::shared_ptr<KernelObject>> moved;
};

// The request's handles, as the kernel translates them before the server sees them: a copied one
// may be the current thread's or process's pseudo-handle; a moved one may not, and leaves the
// client's table. Handle 0 passes as no object. Nothing when another handle names no object.
std::optional<Translated> TranslateHandles(Kernel& kernel, const hipc::Message& request) {
    Translated handles;
    for (const std::uint32_t handle : request.copy_handles) {
        std::shared_ptr<KernelObject> object = handle != 0 ? kernel.ObjectForIpc(handle) : nullptr;
        if (handle != 0 && object == nullptr) {
            return std::nullopt;
        }
        handles.copied.push_back(std::move(object));
    }
    for (const std::uint32_t handle : request.move_handles) {
        std::shared_ptr<KernelObject> object = handle != 0 ? kernel.handles().Get(handle) : nullptr;
        if (handle != 0 && object == nullptr) {
            return std::nullopt;
        }
        handles.moved.push_back(std::move(object));
    }
    for (const std::uint32_t handle : request.move_handles) {
        if (handle != 0) {
            kernel.handles().Remove(handle);
        }
    }
    return handles;
}

std::uint32_t ServeCmif(Kernel& kernel, Session& session, const ReplyTo& to, std::uint64_t pid, Translated handles) {
    const hipc::Message& request = to.request;
    const std::span<const std::byte> bytes = to.message;
    const std::size_t raw_end = request.raw_offset + request.raw_size;
    std::size_t at = Align16(request.raw_offset);
    std::shared_ptr<ServiceObject> target = session.object;
    std::vector<std::shared_ptr<ServiceObject>> in_objects;
    std::size_t sizes_base = kSizesBase;
    std::size_t end = raw_end;
    if (session.domain != nullptr) {
        Domain& domain = *session.domain;
        if (at + kDomainHeader > raw_end) {
            StopRequest("a domain request without its domain header");
        }
        const auto type = Load<std::uint8_t>(bytes, at);
        const auto in_count = Load<std::uint8_t>(bytes, at + 1);
        const auto data_size = Load<std::uint16_t>(bytes, at + 2);
        const auto id = Load<std::uint32_t>(bytes, at + 4);
        at += kDomainHeader;
        if (type == kDomainClose) {
            {
                const std::scoped_lock lock(domain.mutex);
                domain.objects.erase(id);
            }
            return WriteCmifReply(kernel, {}, &domain, to);
        }
        if (type != kDomainSend) {
            StopRequest(std::format("domain request type {}", type));
        }
        const std::scoped_lock lock(domain.mutex);
        const auto found = domain.objects.find(id);
        if (found == domain.objects.end()) {
            StopRequest(std::format("a request to object {} of a {} domain, which has no such object", id,
                                    session.object->Name()));
        }
        target = found->second;
        end = std::min(raw_end, at + data_size);
        // Its in-objects' IDs follow the payload: objects of the same domain.
        if (end + (std::size_t{4} * in_count) > raw_end) {
            StopRequest(std::format("a request to a {} domain whose {} in-objects go past its raw data",
                                    session.object->Name(), in_count));
        }
        for (std::size_t i = 0; i < in_count; ++i) {
            const auto in_id = Load<std::uint32_t>(bytes, end + (4 * i));
            const auto in_object = domain.objects.find(in_id);
            if (in_object == domain.objects.end()) {
                StopRequest(std::format("in-object {} of a request to a {} domain, which has no such object", in_id,
                                        session.object->Name()));
            }
            in_objects.push_back(in_object->second);
        }
        sizes_base += kDomainHeader + (std::size_t{4} * in_count);
    }
    if (at + kCmifHeader > end || Load<std::uint32_t>(bytes, at) != kCmifIn) {
        StopRequest(std::format("a CMIF request to {} without its SFCI header", target->Name()));
    }
    const auto command = Load<std::uint32_t>(bytes, at + 8);
    at += kCmifHeader;
    const std::size_t sizes_at = std::min(request.raw_offset + sizes_base, raw_end);
    IpcContext ctx(kernel, request, bytes.subspan(at, end - at), command, pid, std::move(handles.copied),
                   std::move(handles.moved), std::move(in_objects), bytes.subspan(sizes_at, raw_end - sizes_at));
    target->Invoke(ctx);
    return WriteCmifReply(kernel, ctx.TakeReply(), session.domain.get(), to);
}

std::uint32_t ServeControl(Kernel& kernel, Session& session, const ReplyTo& to) {
    const hipc::Message& request = to.request;
    const std::span<const std::byte> bytes = to.message;
    const std::size_t at = Align16(request.raw_offset);
    if (at + kCmifHeader > request.raw_offset + request.raw_size || Load<std::uint32_t>(bytes, at) != kCmifIn) {
        StopRequest("a control request without its SFCI header");
    }
    const auto command = Load<std::uint32_t>(bytes, at + 8);
    const std::span<const std::byte> parameters = bytes.subspan(at + kCmifHeader);
    IpcContext::Reply reply;
    const auto out = [&](const auto& value) { Append(reply.out, value); };
    switch (command) {
        case kConvertCurrentObjectToDomain: {
            if (session.domain != nullptr) {
                StopRequest(std::format("converting a {} session that is a domain already", session.object->Name()));
            }
            auto domain = std::make_shared<Domain>();
            domain->objects.emplace(domain->next_object, session.object);
            out(domain->next_object++);
            session.domain = std::move(domain);
            break;
        }
        case kCopyFromCurrentDomain: {
            const auto id = Load<std::uint32_t>(parameters, 0);
            std::shared_ptr<ServiceObject> object;
            if (session.domain != nullptr) {
                const std::scoped_lock lock(session.domain->mutex);
                const auto found = session.domain->objects.find(id);
                if (found != session.domain->objects.end()) {
                    object = found->second;
                }
            }
            if (object == nullptr) {
                StopRequest(std::format("copying object {} out of a {} session, which has no such object", id,
                                        session.object->Name()));
            }
            reply.moves.push_back(std::make_shared<Session>(std::move(object)));
            break;
        }
        case kCloneCurrentObject:
        case kCloneCurrentObjectEx:  // a domain's clone is another session of the same domain
            reply.moves.push_back(std::make_shared<Session>(session.object, session.domain));
            break;
        case kQueryPointerBufferSize:
            out(session.object->PointerBufferSize());
            break;
        default:
            StopRequest(std::format("CMIF control command {} (to {})", command, session.object->Name()));
    }
    return WriteCmifReply(kernel, std::move(reply), nullptr, to);
}

std::uint32_t ServeTipc(Kernel& kernel, Session& session, const ReplyTo& to, std::uint64_t pid, Translated handles) {
    const hipc::Message& request = to.request;
    if (!session.object->SpeaksTipc()) {
        StopRequest(std::format("a TIPC request (message type {}) to {}, which speaks CMIF", request.tag,
                                session.object->Name()));
    }
    const std::span<const std::byte> bytes = to.message;
    IpcContext ctx(kernel, request, bytes.subspan(request.raw_offset, request.raw_size), request.tag - kTipcFirst, pid,
                   std::move(handles.copied), std::move(handles.moved));
    ctx.protocol = "TIPC";
    session.object->Invoke(ctx);
    IpcContext::Reply reply = ctx.TakeReply();
    std::optional<std::vector<hipc::Pointer>> pointers =
        SendPointers(reply, to, ReplyRawOffset(reply, false), sizeof reply.result + reply.out.size());
    if (!pointers) {
        return kResultOutOfResource;
    }
    std::vector<std::uint32_t> unused;
    hipc::Message header = ReplyHeader(kernel, request.tag, reply, nullptr, unused);
    header.pointers = std::move(*pointers);
    std::vector<std::byte> raw;
    Append(raw, reply.result);
    raw.insert(raw.end(), reply.out.begin(), reply.out.end());
    WriteReply(header, raw, to.message);
    return kResultSuccess;
}

}  // namespace

void StopRequest(std::string subject) {
    const BiwaCpu* const c = RunningCpu();
    throw GuestStop(GuestStop::Kind::kIpc, 0, c != nullptr ? c->pc : 0, std::move(subject));
}

GuestBuffer IpcContext::Send(std::size_t i) const {
    return i < request_.sends.size() ? GuestBuffer{request_.sends[i].address, request_.sends[i].size} : GuestBuffer{};
}

GuestBuffer IpcContext::Receive(std::size_t i) const {
    return i < request_.receives.size() ? GuestBuffer{request_.receives[i].address, request_.receives[i].size}
                                        : GuestBuffer{};
}

GuestBuffer IpcContext::Exchange(std::size_t i) const {
    return i < request_.exchanges.size() ? GuestBuffer{request_.exchanges[i].address, request_.exchanges[i].size}
                                         : GuestBuffer{};
}

GuestBuffer IpcContext::Pointer(std::size_t i) const {
    return i < request_.pointers.size() ? GuestBuffer{request_.pointers[i].address, request_.pointers[i].size}
                                        : GuestBuffer{};
}

GuestBuffer IpcContext::ReceiveList(std::size_t i) const {
    return i < request_.receive_list.size()
               ? GuestBuffer{request_.receive_list[i].address, request_.receive_list[i].size}
               : GuestBuffer{};
}

GuestBuffer IpcContext::InAutoSelect(std::size_t i) const {
    const GuestBuffer send = Send(i);
    return send.size != 0 ? send : Pointer(i);
}

GuestBuffer IpcContext::OutAutoSelect(std::size_t i) const {
    const GuestBuffer receive = Receive(i);
    return receive.size != 0 ? receive : ReceiveList(i);
}

std::vector<std::byte> IpcContext::Read(const GuestBuffer& buffer) const {
    std::vector<std::byte> bytes(buffer.size);
    if (!bytes.empty()) {
        std::memcpy(bytes.data(), sem_host(buffer.address), bytes.size());
    }
    return bytes;
}

void IpcContext::Write(const GuestBuffer& buffer, std::span<const std::byte> data) {
    const std::size_t size = std::min<std::size_t>(data.size(), buffer.size);
    if (size != 0) {
        std::memcpy(sem_host(buffer.address), data.data(), size);
    }
}

std::uint16_t IpcContext::OutPointerSize(std::size_t i, std::size_t in_size) const {
    return Load<std::uint16_t>(after_headers_, ((in_size + 1) & ~std::size_t{1}) + (2 * i));
}

void IpcContext::WritePointer(std::size_t i, std::span<const std::byte> data) {
    if (data.size() > 0xFFFF || i > 0x3F) {
        StopRequest(
            std::format("{} command {}: pointer data of {} bytes for receive index {}, more than a "
                        "pointer descriptor says",
                        protocol, command_, data.size(), i));
    }
    pointers_.push_back({.index = static_cast<std::uint8_t>(i), .bytes = {data.begin(), data.end()}});
}

std::shared_ptr<KernelObject> IpcContext::CopyHandle(std::size_t i) const {
    return i < copied_.size() ? copied_[i] : nullptr;
}

std::shared_ptr<KernelObject> IpcContext::MoveHandle(std::size_t i) const {
    return i < moved_.size() ? moved_[i] : nullptr;
}

std::shared_ptr<ServiceObject> IpcContext::InObject(std::size_t i) const {
    return i < in_objects_.size() ? in_objects_[i] : nullptr;
}

void IpcContext::OutCopyHandle(std::shared_ptr<KernelObject> object) { copies_.push_back(std::move(object)); }

void IpcContext::OutMoveHandle(std::shared_ptr<KernelObject> object) { moves_.push_back(std::move(object)); }

void IpcContext::OutObject(std::shared_ptr<ServiceObject> object) { objects_.push_back(std::move(object)); }

void IpcContext::NotImplemented(std::string_view service) const {
    StopRequest(std::format("{} command {} of {} is not implemented", protocol, command_, service));
}

std::uint32_t Serve(Kernel& kernel, Session& session, std::span<std::byte> message, std::uint64_t address,
                    std::uint64_t pid) {
    const std::scoped_lock lock(session.mutex);
    if (session.closed) {
        return kResultSessionClosed;
    }
    Result<hipc::Message> request = hipc::Parse(message);
    if (!request) {
        StopRequest(std::format("to {}: {}", session.object->Name(), request.error().message()));
    }
    if (!BuffersUsable(kernel, *request)) {
        return kResultInvalidCurrentMemory;
    }
    const std::uint16_t tag = request->tag;
    if (tag == kCmifClose || tag == kTipcClose) {
        session.closed = true;
        return kResultSessionClosed;
    }
    std::optional<Translated> handles = TranslateHandles(kernel, *request);
    if (!handles) {
        return kResultInvalidHandle;
    }
    const ReplyTo to{.message = message, .address = address, .request = *request};
    if (tag == kCmifRequest || tag == kCmifRequestWithContext) {
        return ServeCmif(kernel, session, to, pid, std::move(*handles));
    }
    if (tag == kCmifControl || tag == kCmifControlWithContext) {
        return ServeControl(kernel, session, to);
    }
    if (tag < kTipcFirst) {
        StopRequest(std::format("message type {} to {}", tag, session.object->Name()));
    }
    return ServeTipc(kernel, session, to, pid, std::move(*handles));
}

}  // namespace biwa::rt
