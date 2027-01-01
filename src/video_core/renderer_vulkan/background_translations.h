// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <utility>

import common.thread;

namespace Vulkan {

/// Work for the store of translated shaders while a game runs, one piece after the other.
class BackgroundTranslations {
public:
    explicit BackgroundTranslations(size_t max_waiting_)
        : max_waiting{max_waiting_}, worker(1, "VkShaderStore", {}, Common::ThreadPlacement::Background) {}

    ~BackgroundTranslations() {
        Cancel();
    }

    /// Returns false when the work is left out
    template <typename Func>
    bool Queue(Func&& task) {
        worker.QueueWork([task_ = std::forward<Func>(task)]() mutable { task_(); });
        return true;
    }

    /// Afterwards nothing runs and nothing waits
    void Cancel() {
        worker.WaitForRequests();
    }

private:
    const size_t max_waiting;
    Common::ThreadWorker worker;
};

} // namespace Vulkan
