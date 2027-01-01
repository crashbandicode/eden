// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "core/arm/nce/thread_pointers.h"

import common.types;

namespace {

struct Pointers {
    u64 tpidr_el0{};
    u64 tpidrro_el0{};
};

} // Anonymous namespace

// The game crashed now and then right after loading, before its first picture: a new guest thread ran with
// a null thread pointer, so its first lock failed.
TEST_CASE("NCE: an interrupt before a thread's first run keeps its thread pointers", "[core][nce]") {
    Pointers core{.tpidr_el0 = 0x1111, .tpidrro_el0 = 0x2222}; // Loaded by the scheduler
    Pointers new_thread{};

    // An interrupt is waiting, so the run does not begin and nothing is copied. The same thread runs next.
    REQUIRE(core.tpidrro_el0 == 0x2222);
    REQUIRE(core.tpidr_el0 == 0x1111);

    Core::GiveThreadPointers(core, new_thread);
    REQUIRE(new_thread.tpidrro_el0 == 0x2222);
    REQUIRE(new_thread.tpidr_el0 == 0x1111);

    // What the guest writes comes back
    new_thread.tpidr_el0 = 0x3333;
    new_thread.tpidrro_el0 = 0x4444; // Not the guest's to change
    Core::TakeThreadPointers(core, new_thread);
    REQUIRE(core.tpidr_el0 == 0x3333);
    REQUIRE(core.tpidrro_el0 == 0x2222);
}
