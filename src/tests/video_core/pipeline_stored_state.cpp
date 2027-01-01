// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The list of pipelines on the disk (vulkan.bin) is built before a game starts. Its keys name the
// driver version they were seen with. A game asks with the version in use, so after a driver update
// the whole old list was built at every start and none of it was ever found.

#include <algorithm>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/stored_pipelines.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace {

using Vulkan::DynamicFeatures;
using Vulkan::GraphicsPipelineCacheKey;

constexpr DynamicFeatures BEFORE_UPDATE{
    .driver_id = 8,
    .driver_version = 0x80212000,
    .has_extended_dynamic_state = true,
    .has_extended_dynamic_state_2 = true,
    .has_provoking_vertex = true,
    .has_provoking_vertex_first_mode = true,
    .has_provoking_vertex_last_mode = true,
};

/// The key a game asks for with a device
std::unique_ptr<GraphicsPipelineCacheKey> KeyOf(const DynamicFeatures& features) {
    auto key = std::make_unique<GraphicsPipelineCacheKey>();
    key->unique_hashes = {0, 0x1234, 0, 0, 0, 0x5678};
    auto& state = key->state;
    state.driver_id = features.driver_id;
    state.driver_version = features.driver_version;
    state.extended_dynamic_state.Assign(features.has_extended_dynamic_state ? 1 : 0);
    state.extended_dynamic_state_2.Assign(features.has_extended_dynamic_state_2 ? 1 : 0);
    state.alpha_test_ref = 7;
    return key;
}

} // Anonymous namespace

TEST_CASE("Stored pipelines: the driver in use finds them", "[video_core][stored-pipelines]") {
    const auto stored = KeyOf(BEFORE_UPDATE);
    REQUIRE(stored->state.PrepareStored(BEFORE_UPDATE));
    REQUIRE(*stored == *KeyOf(BEFORE_UPDATE));
}

TEST_CASE("Stored pipelines: found again after a driver update", "[video_core][stored-pipelines]") {
    DynamicFeatures updated{BEFORE_UPDATE};
    updated.driver_version = 0x80320040;
    const auto stored = KeyOf(BEFORE_UPDATE);
    REQUIRE(stored->state.PrepareStored(updated));
    REQUIRE(*stored == *KeyOf(updated));
    REQUIRE(stored->Hash() == KeyOf(updated)->Hash());
}

TEST_CASE("Stored pipelines: a device that never asks for them", "[video_core][stored-pipelines]") {
    DynamicFeatures other{BEFORE_UPDATE};
    other.has_extended_dynamic_state_2 = false;
    REQUIRE_FALSE(KeyOf(BEFORE_UPDATE)->state.PrepareStored(other));

    other = BEFORE_UPDATE;
    other.has_provoking_vertex_last_mode = false;
    const auto last = KeyOf(BEFORE_UPDATE);
    last->state.provoking_vertex_last.Assign(1);
    REQUIRE(last->state.PrepareStored(BEFORE_UPDATE));
    REQUIRE_FALSE(last->state.PrepareStored(other));

    last->state.xfb_enabled.Assign(1);
    REQUIRE_FALSE(last->state.PrepareStored(BEFORE_UPDATE));
}

// An entry of an earlier Eden or driver can lack a value that the shader translation reads today.
// Its build fails then, and the game stores the pipeline a second time.
TEST_CASE("Stored pipelines: a failed entry does not hide a later one",
          "[video_core][stored-pipelines]") {
    struct Hash {
        size_t operator()(const GraphicsPipelineCacheKey& key) const {
            return key.Hash();
        }
    };
    std::unordered_map<GraphicsPipelineCacheKey, std::unique_ptr<int>, Hash> cache;
    std::mutex mutex;
    Vulkan::StoredPipelines stored{cache, mutex};
    const auto key = KeyOf(BEFORE_UPDATE);
    int builds{};

    stored.Build(*key, [&] {
        ++builds;
        return std::unique_ptr<int>{};
    });
    CHECK(cache.empty());
    for (int value = 2; value <= 3; ++value) {
        // The second time it is built already
        stored.Build(*key, [&] {
            ++builds;
            return std::make_unique<int>(value);
        });
        REQUIRE(cache.size() == 1);
        CHECK(*cache.at(*key) == 2);
    }
    CHECK(builds == 2);
}

namespace {

/// A driver whose cache grows each time somebody has asked for its size
struct GrowingDriver {
    static inline size_t size{};
    static inline size_t growth{};
    static inline VkResult failure{};

    static VKAPI_ATTR VkResult VKAPI_CALL Get(VkDevice, VkPipelineCache, size_t* out_size,
                                              void* data) {
        if (data == nullptr) {
            *out_size = size;
            size += growth;
            return VK_SUCCESS;
        }
        if (failure != VK_SUCCESS) {
            return failure;
        }
        const bool fits{*out_size >= size};
        *out_size = (std::min)(*out_size, size);
        std::fill_n(static_cast<char*>(data), *out_size, 'x');
        return fits ? VK_SUCCESS : VK_INCOMPLETE;
    }
    static VKAPI_ATTR void VKAPI_CALL Destroy(VkDevice, VkPipelineCache,
                                              const VkAllocationCallbacks*) {}

    GrowingDriver(size_t size_, size_t growth_, VkResult failure_ = VK_SUCCESS) {
        size = size_;
        growth = growth_;
        failure = failure_;
        dld.vkGetPipelineCacheData = &Get;
        dld.vkDestroyPipelineCache = &Destroy;
    }

    std::vector<char> Data() const {
        const Vulkan::vk::PipelineCache cache{reinterpret_cast<VkPipelineCache>(1),
                                              reinterpret_cast<VkDevice>(1), dld};
        return cache.Data();
    }

    Vulkan::vk::DeviceDispatch dld{};
};

} // Anonymous namespace

TEST_CASE("Driver cache: saved while other threads build", "[video_core][stored-pipelines]") {
    CHECK(GrowingDriver{1000, 0}.Data() == std::vector<char>(1000, 'x'));
    // What is there at the time of the copy, not what fitted when the size was asked for
    CHECK(GrowingDriver{1000, 500}.Data().size() == 1500);
    // Whatever is left in the buffer must not replace a good file
    CHECK(GrowingDriver{1000, 0, VK_ERROR_OUT_OF_HOST_MEMORY}.Data().empty());
    CHECK(GrowingDriver{0, 0}.Data().empty());
}
