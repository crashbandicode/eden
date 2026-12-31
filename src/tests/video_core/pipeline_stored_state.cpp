// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The list of pipelines on the disk (vulkan.bin) is built before a game starts. Its keys name the
// driver version they were seen with. A game asks with the version in use, so after a driver update
// the whole old list was built at every start and none of it was ever found.

#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"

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
