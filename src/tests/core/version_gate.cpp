// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/version_gate.h"

namespace {

struct Version {
    u8 major;
    u8 minor;
    u8 micro;
};

struct Firmware {
    Version installed;
    int lookups{};

    bool Allows(u32 gate) {
        return Service::VersionGateAllows(gate, [this] {
            ++lookups;
            return installed;
        });
    }
};

} // Anonymous namespace

// Every guest service request passes this check, and the lookup behind it reads the
// firmware-version title from the system NAND: on the Ally the game fell to half rate.
TEST_CASE("An ungated command does not look the firmware version up", "[service]") {
    Firmware firmware{.installed{19, 0, 1}};
    REQUIRE(firmware.Allows(0));
    REQUIRE(firmware.lookups == 0);
}

TEST_CASE("A gated command looks the firmware version up once", "[service]") {
    Firmware firmware{.installed{19, 0, 1}};
    REQUIRE(firmware.Allows(Service::MakeVersionGate({13, 0, 0})));
    REQUIRE(firmware.lookups == 1);
}

TEST_CASE("Version gates keep their since and until meaning", "[service]") {
    Firmware firmware{.installed{13, 2, 1}};
    // since
    REQUIRE(firmware.Allows(Service::MakeVersionGate({13, 2, 1})));
    REQUIRE(firmware.Allows(Service::MakeVersionGate({13, 2, 0})));
    REQUIRE(firmware.Allows(Service::MakeVersionGate({12, 9, 9})));
    REQUIRE_FALSE(firmware.Allows(Service::MakeVersionGate({13, 2, 2})));
    REQUIRE_FALSE(firmware.Allows(Service::MakeVersionGate({13, 3, 0})));
    REQUIRE_FALSE(firmware.Allows(Service::MakeVersionGate({14, 0, 0})));
    // until
    REQUIRE(firmware.Allows(Service::MakeVersionGate({0, 0, 0}, {13, 2, 1})));
    REQUIRE(firmware.Allows(Service::MakeVersionGate({0, 0, 0}, {14, 0, 0})));
    REQUIRE_FALSE(firmware.Allows(Service::MakeVersionGate({0, 0, 0}, {13, 2, 0})));
    REQUIRE_FALSE(firmware.Allows(Service::MakeVersionGate({0, 0, 0}, {12, 0, 0})));
    // both
    REQUIRE(firmware.Allows(Service::MakeVersionGate({13, 0, 0}, {13, 9, 9})));
    REQUIRE_FALSE(firmware.Allows(Service::MakeVersionGate({13, 3, 0}, {13, 9, 9})));
    REQUIRE_FALSE(firmware.Allows(Service::MakeVersionGate({1, 0, 0}, {13, 0, 0})));
}
