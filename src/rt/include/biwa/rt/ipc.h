// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "biwa/rt/handles.h"
#include "biwa/rt/hipc.h"

// IPC's protocols and Biwa's services (docs/design/05-runtime-os.md, "IPC" and "Services"). A
// session joins the guest to a service object in the runtime; svcSendSyncRequest serves the
// message on the calling thread, as the real call would block it. Over HIPC (biwa/rt/hipc.h):
// - CMIF, which most services speak: the raw data holds, from its first 16-byte boundary, an
//   "SFCI" header with the command ID and the parameters, and the reply an "SFCO" header with
//   the command's result and the outputs. A session may become a domain (control command 0), whose
//   requests name one of its objects; control commands also copy an object out to a session of
//   its own, clone a session and report the pointer buffer's size. Message types: 2 close,
//   4 request, 5 control (6 and 7 with a context).
// - TIPC, which sm: speaks on newer systems: the message type is the command + 16 (15 closes),
//   the raw data holds the parameters as they are, and the reply's raw data starts with the result.
// A command Biwa has not implemented yet stops the code with the service, the command and the
// caller (GuestStop::Kind::kIpc).

namespace biwa::rt {

class Kernel;
class IpcContext;

inline constexpr std::uint32_t kResultSessionClosed = 0xF601;  // svc 123

// An object a service gives out: what a session, or a domain's object ID, names (Horizon's sf
// service objects).
class ServiceObject {
   public:
    ServiceObject() = default;
    virtual ~ServiceObject() = default;
    ServiceObject(const ServiceObject&) = delete;
    ServiceObject& operator=(const ServiceObject&) = delete;
    ServiceObject(ServiceObject&&) = delete;
    ServiceObject& operator=(ServiceObject&&) = delete;

    // "sm:", "lm", "lm::ILogger": for reports.
    [[nodiscard]] virtual std::string_view Name() const = 0;
    // Serves ctx.command(); a command it does not know: ctx.NotImplemented().
    virtual void Invoke(IpcContext& ctx) = 0;
    // The server's buffer for pointer (X) data, which QueryPointerBufferSize reports. The SDK's
    // clients check it before they send pointer data (a list too large fails with 2011-0141,
    // PointerBufferTooSmall, before any request). Real servers' sizes vary; 4 KiB fits what the
    // SDK sends the runtime's services (other emulators report it for every service too).
    [[nodiscard]] virtual std::uint16_t PointerBufferSize() const { return 0x1000; }
    // Whether it also speaks TIPC (every service speaks CMIF): sm: does.
    [[nodiscard]] virtual bool SpeaksTipc() const { return false; }
};

// A domain: the objects its sessions name by ID, the converted session's own object first.
// ConvertCurrentObjectToDomain makes one; a clone of one of its sessions (CloneCurrentObject) is
// another session of the same domain, as the SDK's client session pools expect.
struct Domain {
    std::mutex mutex;  // guards the fields below; taken while a session's mutex is held, never the other way
    std::map<std::uint32_t, std::shared_ptr<ServiceObject>> objects;
    std::uint32_t next_object = 1;
};

// A session to a service object (Horizon's client and server session in one), named by the
// client's handle; once a domain's, the domain's objects are what its requests name.
class Session : public KernelObject {
   public:
    explicit Session(std::shared_ptr<ServiceObject> service, std::shared_ptr<Domain> domain_of = nullptr)
        : object(std::move(service)), domain(std::move(domain_of)) {}

    std::mutex mutex;  // one request at a time, as a server takes them; guards the fields below
    std::shared_ptr<ServiceObject> object;
    bool closed = false;
    std::shared_ptr<Domain> domain;  // null: not a domain
};

// Guest memory a buffer descriptor names.
struct GuestBuffer {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
};

// A request as the service sees it: its command, parameters, buffers, handles and objects, and
// the reply it builds.
class IpcContext {
   public:
    // `copied` and `moved`: the objects of the request's handles, which the kernel has translated
    // (a moved handle has left the client's table). `in_objects`: a domain request's objects of
    // the domain. `after_headers`: CMIF's raw data from where the out pointer sizes are counted.
    IpcContext(Kernel& kernel, const hipc::Message& request, std::span<const std::byte> parameters,
               std::uint32_t command, std::uint64_t pid, std::vector<std::shared_ptr<KernelObject>> copied,
               std::vector<std::shared_ptr<KernelObject>> moved,
               std::vector<std::shared_ptr<ServiceObject>> in_objects = {},
               std::span<const std::byte> after_headers = {})
        : kernel_(kernel),
          request_(request),
          parameters_(parameters),
          command_(command),
          pid_(pid),
          copied_(std::move(copied)),
          moved_(std::move(moved)),
          in_objects_(std::move(in_objects)),
          after_headers_(after_headers) {}

    [[nodiscard]] Kernel& kernel() const { return kernel_; }
    [[nodiscard]] std::uint32_t command() const { return command_; }
    // The client's process ID, which the kernel writes when the client sends one.
    [[nodiscard]] std::uint64_t pid() const { return pid_; }
    [[nodiscard]] bool sent_pid() const { return request_.send_pid; }

    // A parameter at `offset` in the request's raw parameters (0 past their end).
    template <class T>
    [[nodiscard]] T In(std::size_t offset) const {
        T value{};
        if (offset + sizeof(T) <= parameters_.size()) {
            std::memcpy(&value, parameters_.data() + offset, sizeof(T));
        }
        return value;
    }
    // An output at `offset` of the reply's raw data.
    template <class T>
    void Out(std::size_t offset, const T& value) {
        if (out_.size() < offset + sizeof(T)) {
            out_.resize(offset + sizeof(T));
        }
        std::memcpy(out_.data() + offset, &value, sizeof(T));
    }
    void SetResult(std::uint32_t result) { result_ = result; }

    // The request's buffers of each kind; a missing one is empty.
    [[nodiscard]] GuestBuffer Send(std::size_t i) const;         // A
    [[nodiscard]] GuestBuffer Receive(std::size_t i) const;      // B
    [[nodiscard]] GuestBuffer Exchange(std::size_t i) const;     // W
    [[nodiscard]] GuestBuffer Pointer(std::size_t i) const;      // X
    [[nodiscard]] GuestBuffer ReceiveList(std::size_t i) const;  // C (the receive list's entry)
    // An auto-select buffer: the send (receive) buffer when the client gave it a size, else the
    // pointer (receive list) one, as the client picks by the server's pointer buffer.
    [[nodiscard]] GuestBuffer InAutoSelect(std::size_t i) const;
    [[nodiscard]] GuestBuffer OutAutoSelect(std::size_t i) const;
    // Guest memory of a buffer: as much as it holds.
    [[nodiscard]] std::vector<std::byte> Read(const GuestBuffer& buffer) const;
    static void Write(const GuestBuffer& buffer, std::span<const std::byte> data);
    // The size the client gives its out pointer buffer `i` of those without a fixed size (out
    // auto-select buffers count among them): from the u16 table CMIF puts after the command's
    // `in_size` bytes of parameters, as the server learns it; 0 past the request's end.
    [[nodiscard]] std::uint16_t OutPointerSize(std::size_t i, std::size_t in_size) const;
    // Pointer data for the client, as the server's pointer descriptor `i` (its receive index):
    // after the command the kernel puts it in the client's receive list (hipc::PlaceReplyPointers)
    // and names it in the reply; when it does not fit there, the client's svcSendSyncRequest
    // fails with OutOfResource. At most 0xFFFF bytes, what a descriptor holds.
    void WritePointer(std::size_t i, std::span<const std::byte> data);

    // The request's handles: a copied one stays the client's too; a moved one is the service's now.
    [[nodiscard]] std::shared_ptr<KernelObject> CopyHandle(std::size_t i) const;
    [[nodiscard]] std::shared_ptr<KernelObject> MoveHandle(std::size_t i) const;
    // A domain request's in-object `i`: an object of the same domain; null past their count.
    [[nodiscard]] std::shared_ptr<ServiceObject> InObject(std::size_t i) const;
    // Handles of the reply, which the client's table gets.
    void OutCopyHandle(std::shared_ptr<KernelObject> object);
    void OutMoveHandle(std::shared_ptr<KernelObject> object);
    // An object for the client: in a domain, a new object ID; else a session of its own.
    void OutObject(std::shared_ptr<ServiceObject> object);

    // The command is not implemented: stops the code with the service and the command.
    [[noreturn]] void NotImplemented(std::string_view service) const;

    // For the protocol: what the service gave back.
    struct PointerData {
        std::uint8_t index = 0;
        std::vector<std::byte> bytes;
    };
    struct Reply {
        std::uint32_t result = 0;
        std::vector<std::byte> out;
        std::vector<std::shared_ptr<KernelObject>> copies;
        std::vector<std::shared_ptr<KernelObject>> moves;
        std::vector<std::shared_ptr<ServiceObject>> objects;
        std::vector<PointerData> pointers;
    };
    [[nodiscard]] Reply TakeReply() {
        return {.result = result_,
                .out = std::move(out_),
                .copies = std::move(copies_),
                .moves = std::move(moves_),
                .objects = std::move(objects_),
                .pointers = std::move(pointers_)};
    }
    std::string_view protocol = "CMIF";  // for reports

   private:
    Kernel& kernel_;
    const hipc::Message& request_;
    std::span<const std::byte> parameters_;
    std::uint32_t command_;
    std::uint64_t pid_;
    std::vector<std::shared_ptr<KernelObject>> copied_;
    std::vector<std::shared_ptr<KernelObject>> moved_;
    std::vector<std::shared_ptr<ServiceObject>> in_objects_;
    std::span<const std::byte> after_headers_;
    std::uint32_t result_ = 0;
    std::vector<std::byte> out_;
    std::vector<std::shared_ptr<KernelObject>> copies_;
    std::vector<std::shared_ptr<KernelObject>> moves_;
    std::vector<std::shared_ptr<ServiceObject>> objects_;
    std::vector<PointerData> pointers_;
};

// Serves the request in `message` (the client's message buffer at `address`, copied out of guest
// memory) on `session`, for the process `pid`, and writes the reply over it. Returns
// svcSendSyncRequest's result: success once a reply is there (the command's own result is inside
// it); SessionClosed for a closed session or a close request; InvalidCurrentMemory when a buffer
// is not memory the client may use that way; OutOfResource when the reply's pointer data does not
// fit the client's receive list (no reply then). A message Biwa cannot serve stops the code
// (GuestStop::Kind::kIpc).
std::uint32_t Serve(Kernel& kernel, Session& session, std::span<std::byte> message, std::uint64_t address,
                    std::uint64_t pid);

// Stops the code at the request being served (GuestStop::Kind::kIpc), for what Biwa does not serve
// yet; `subject` says what, for the report.
[[noreturn]] void StopRequest(std::string subject);

// The services: the named ports svcConnectToNamedPort reaches ("sm:"), and those sm: hands out by
// name; null for a name Biwa has none of yet.
std::shared_ptr<ServiceObject> OpenNamedPort(std::string_view name);
std::shared_ptr<ServiceObject> OpenService(std::string_view name);

}  // namespace biwa::rt
