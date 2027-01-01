// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <utility>

import common.thread;

namespace Vulkan {

/// Work for the store of translated shaders while a game runs, one piece after the other. All of it can be
/// left out: the next start makes what is missing. So the end of a game waits for the piece in hand only,
/// and shaders that come faster than they can be translated do not pile up in memory.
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
        if (waiting.fetch_add(1, std::memory_order_relaxed) >= max_waiting) {
            waiting.fetch_sub(1, std::memory_order_relaxed);
            return false;
        }
        worker.QueueWork([this, task_ = std::forward<Func>(task)]() mutable {
            if (!cancelled.load(std::memory_order_relaxed)) {
                task_();
            }
            waiting.fetch_sub(1, std::memory_order_relaxed);
        });
        return true;
    }

    /// Afterwards nothing runs and nothing waits
    void Cancel() {
        cancelled = true;
        worker.WaitForRequests();
        cancelled = false;
    }

private:
    const size_t max_waiting;
    std::atomic<size_t> waiting{};
    std::atomic<bool> cancelled{};
    Common::ThreadWorker worker;
};

} // namespace Vulkan
