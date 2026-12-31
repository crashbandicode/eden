// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <mutex>
#include <utility>

namespace Vulkan {

/// Puts the pipelines of the list on the disk into a cache. Many threads build at the same time.
template <typename Cache>
class StoredPipelines {
public:
    explicit StoredPipelines(Cache& cache_, std::mutex& mutex_) : cache{cache_}, mutex{mutex_} {}

    /// The list can hold a key more than once: per driver version, or again after a build failed.
    /// The first entry that can be built is used, so a failed one never hides a good one.
    template <typename Func>
    void Build(const typename Cache::key_type& key, Func&& build) {
        {
            std::scoped_lock lock{mutex};
            if (cache.contains(key)) {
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
};

} // namespace Vulkan
