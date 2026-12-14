// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <utility>
#include <version>

namespace VideoCore::Recording {
class Session;

#if defined(__cpp_lib_atomic_shared_ptr)
template <typename T>
using AtomicSharedPtr = std::atomic<std::shared_ptr<T>>;
#else
// libc++ (Android NDK r28) has no std::atomic<std::shared_ptr<T>> (P0718). The same load/store contract,
// serialized by a mutex; a replaced value is released after the lock is dropped.
template <typename T>
class AtomicSharedPtr {
public:
    std::shared_ptr<T> load(std::memory_order = std::memory_order_seq_cst) const {
        std::scoped_lock lock{mutex};
        return value;
    }

    void store(std::shared_ptr<T> desired, std::memory_order = std::memory_order_seq_cst) {
        {
            std::scoped_lock lock{mutex};
            value.swap(desired);
        }
    }

private:
    mutable std::mutex mutex;
    std::shared_ptr<T> value;
};
#endif

// One mailbox per renderer. Control calls can outlive its renderer, but never dereference it.
using SessionTarget = AtomicSharedPtr<Session>;

inline bool PublishSession(const std::weak_ptr<SessionTarget>& target, std::shared_ptr<Session> session) {
    if (auto live = target.lock()) {
        live->store(std::move(session));
        return true;
    }
    return false;
}
} // namespace VideoCore::Recording
