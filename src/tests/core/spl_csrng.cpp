// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <random>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/spl/spl_module.h"

import common.settings;

namespace {

std::array<std::uint32_t, 4> Draw(std::mt19937 rng) {
    std::array<std::uint32_t, 4> out{};
    for (auto& value : out) {
        value = rng();
    }
    return out;
}

/// Restores the two seed settings a case changes.
struct SeedSettings {
    SeedSettings() : enabled(Settings::values.rng_seed_enabled.GetValue()), seed(Settings::values.rng_seed.GetValue()) {}
    ~SeedSettings() {
        Settings::values.rng_seed_enabled.SetValue(enabled);
        Settings::values.rng_seed.SetValue(seed);
    }
    bool enabled;
    std::uint32_t seed;
};

} // namespace

TEST_CASE("csrng without a fixed seed is not derived from the start time", "[core][spl][csrng]") {
    SeedSettings restore;
    Settings::values.rng_seed_enabled.SetValue(false);
    // Two services made in the same second: a clock seed gives both the same sequence.
    const auto first = Draw(Service::SPL::MakeCsrngGenerator());
    const auto second = Draw(Service::SPL::MakeCsrngGenerator());
    CHECK(first != second);
}

TEST_CASE("csrng with a fixed seed keeps its sequence", "[core][spl][csrng]") {
    SeedSettings restore;
    Settings::values.rng_seed_enabled.SetValue(true);
    Settings::values.rng_seed.SetValue(12345);
    CHECK(Draw(Service::SPL::MakeCsrngGenerator()) == Draw(std::mt19937(12345)));
}