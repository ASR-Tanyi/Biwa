// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

// The process's handle table (docs/design/05-runtime-os.md, "Handles and objects"): guest code
// names kernel objects by handles with Horizon's values, which the SDK keeps (a thread's handle
// tags the mutexes it owns), so they follow Horizon's numbering exactly.

namespace biwa::rt {

// Pseudo-handles, which name the caller's thread and process without being in the table.
inline constexpr std::uint32_t kInvalidHandle = 0;
inline constexpr std::uint32_t kCurrentThreadHandle = 0xFFFF8000;
inline constexpr std::uint32_t kCurrentProcessHandle = 0xFFFF8001;

// What a handle can name: threads, events, sessions, memory objects.
class KernelObject {
   public:
    KernelObject() = default;
    virtual ~KernelObject() = default;
    KernelObject(const KernelObject&) = delete;
    KernelObject& operator=(const KernelObject&) = delete;
    KernelObject(KernelObject&&) = delete;
    KernelObject& operator=(KernelObject&&) = delete;
};

// A handle is an entry's index (bits 0-14) and the serial number the entry was given when the
// handle was made (bits 15-29, counting from 1 and wrapping), so a closed handle's value does not
// come back soon. Free entries are taken from the top of the table down, as Horizon does: the
// first handle of a table of 1024 entries is 0x83FF.
class HandleTable {
   public:
    static constexpr std::uint32_t kMaxSize = 1024;

    // `size` entries; 0 means kMaxSize, as for a process whose NPDM sets no size. At most kMaxSize.
    explicit HandleTable(std::uint32_t size = 0);

    // A new handle to `object`, or nothing when every entry is taken (Horizon's OutOfHandles).
    std::optional<std::uint32_t> Add(std::shared_ptr<KernelObject> object);

    // The object of a handle in the table, or null (pseudo-handles are the caller's to resolve).
    [[nodiscard]] std::shared_ptr<KernelObject> Get(std::uint32_t handle) const;
    template <class T>
    [[nodiscard]] std::shared_ptr<T> Get(std::uint32_t handle) const {
        return std::dynamic_pointer_cast<T>(Get(handle));
    }

    // Closes a handle; false when it is not one in the table, or has either top bit set (as
    // pseudo-handles have).
    bool Remove(std::uint32_t handle);
    // Closes every handle, as the table's owner ends. Like Remove, releases the objects after the
    // table's lock, in case their end takes others.
    void Clear();

    [[nodiscard]] std::uint32_t size() const { return static_cast<std::uint32_t>(entries_.size()); }
    [[nodiscard]] std::uint32_t count() const;

   private:
    struct Entry {
        std::shared_ptr<KernelObject> object;
        std::uint16_t serial = 0;
        std::int32_t next_free = -1;
    };
    // The entry of a valid handle, or -1.
    [[nodiscard]] std::int32_t Find(std::uint32_t handle) const;

    mutable std::mutex mutex_;
    std::vector<Entry> entries_;  // guarded by mutex_, as are the fields below
    std::int32_t free_head_ = -1;
    std::uint16_t next_serial_ = 1;
    std::uint32_t count_ = 0;
};

}  // namespace biwa::rt
