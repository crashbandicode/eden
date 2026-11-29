// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <utility>

namespace VideoCore::Recording {
class Session;

// One mailbox per renderer. Control calls can outlive its renderer, but never dereference it.
using SessionTarget = std::atomic<std::shared_ptr<Session>>;

inline bool PublishSession(const std::weak_ptr<SessionTarget>& target, std::shared_ptr<Session> session) {
    if (auto live = target.lock()) {
        live->store(std::move(session));
        return true;
    }
    return false;
}
} // namespace VideoCore::Recording
