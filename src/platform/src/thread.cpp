// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Biwa contributors

#include "biwa/platform/thread.h"

#include <format>
#include <system_error>
#include <utility>

#include "biwa/platform/fault.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace biwa::platform {
namespace {

#ifdef _WIN32
DWORD WINAPI Trampoline(LPVOID body) {
    const std::unique_ptr<std::function<void()>> run(static_cast<std::function<void()>*>(body));
    PrepareThreadForFaults();
    (*run)();
    return 0;
}
#else
void* Trampoline(void* body) {
    const std::unique_ptr<std::function<void()>> run(static_cast<std::function<void()>*>(body));
    PrepareThreadForFaults();
    (*run)();
    return nullptr;
}
#endif

}  // namespace

HostThread::~HostThread() {
    if (handle_ != nullptr) {
#ifdef _WIN32
        CloseHandle(static_cast<HANDLE>(handle_));
#else
        auto* thread = static_cast<pthread_t*>(handle_);
        pthread_detach(*thread);
        delete thread;
#endif
    }
}

HostThread::HostThread(HostThread&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}

HostThread& HostThread::operator=(HostThread&& other) noexcept {
    if (this != &other) {
        HostThread old(std::move(*this));
        handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
}

Result<HostThread> HostThread::Start(std::function<void()> body, std::size_t stack_size) {
    auto run = std::make_unique<std::function<void()>>(std::move(body));
    HostThread thread;
#ifdef _WIN32
    HANDLE handle =
        CreateThread(nullptr, stack_size, Trampoline, run.get(), STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (handle == nullptr) {
        return Failf(Errc::kIo, "cannot start a thread: Windows error {}", GetLastError());
    }
    thread.handle_ = handle;
#else
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, stack_size);
    auto handle = std::make_unique<pthread_t>();
    const int error = pthread_create(handle.get(), &attributes, Trampoline, run.get());
    pthread_attr_destroy(&attributes);
    if (error != 0) {
        return Failf(Errc::kIo, "cannot start a thread: {}", std::generic_category().message(error));
    }
    thread.handle_ = handle.release();
#endif
    [[maybe_unused]] std::function<void()>* const owned = run.release();  // the thread owns it now
    return thread;
}

void HostThread::Join() {
    if (handle_ == nullptr) {
        return;
    }
#ifdef _WIN32
    WaitForSingleObject(static_cast<HANDLE>(handle_), INFINITE);
    CloseHandle(static_cast<HANDLE>(handle_));
#else
    auto* thread = static_cast<pthread_t*>(handle_);
    pthread_join(*thread, nullptr);
    delete thread;
#endif
    handle_ = nullptr;
}

}  // namespace biwa::platform
