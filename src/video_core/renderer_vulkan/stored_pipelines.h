// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <mutex>
#include <unordered_set>
#include <utility>

namespace Vulkan {

/// Puts the pipelines of the list on the disk into a cache. Many threads build at the same time.
template <typename Cache>
class StoredPipelines {
public:
    explicit StoredPipelines(Cache& cache_, std::mutex& mutex_) : cache{cache_}, mutex{mutex_} {}

    /// The list can hold a key more than once
    template <typename Func>
    void Build(const typename Cache::key_type& key, Func&& build) {
        {
            std::scoped_lock lock{mutex};
            if (!taken.insert(key.Hash()).second) {
                return;
            }
        }
        auto pipeline{build()};
        std::scoped_lock lock{mutex};
        if (pipeline) {
            cache.emplace(key, std::move(pipeline));
        }
    }

private:
    Cache& cache;
    std::mutex& mutex;
    std::unordered_set<size_t> taken;
};

} // namespace Vulkan
