// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <mutex>
#include <string>

#include "frontend_common/control/control_protocol.h"

namespace Core::HID {
class EmulatedController;
}
namespace InputCommon {
class InputSubsystem;
}

namespace Control {

/// input.* without Qt: the desktop's ControlInput (src/yuzu/control_input.cpp) on the shared JSON, plus the atomic
/// chord (input.button with buttons:[..]). Every held input has a lease; the frontend calls Expire() every 20 ms
/// (the desktop's GUI timer, Android's control ticker). Thread-safe.
class Input {
public:
    using ControllerFor = std::function<const Core::HID::EmulatedController*(std::size_t player)>;
    using MotionEnabled = std::function<bool()>;

    Input(InputCommon::InputSubsystem& subsystem, ControllerFor controller_for, MotionEnabled motion_enabled);
    ~Input();

    [[nodiscard]] Json Handle(const std::string& method, const Json& params);
    /// Releases every input this session holds (game.stop and shutdown do this).
    void Reset();
    void ResetPlayer(int player);
    /// Releases expired leases.
    void Expire();

    static constexpr int ExpiryIntervalMs = 20;

private:
    using Clock = std::chrono::steady_clock;
    [[nodiscard]] long long NowMs() const;
    void ExpireLocked();
    void ResetLocked();
    [[nodiscard]] Json Button(std::size_t player, long long deadline, const Json& params);

    InputCommon::InputSubsystem& subsystem;
    ControllerFor controller_for;
    MotionEnabled motion_enabled;
    Clock::time_point started;
    std::mutex mutex;
    std::array<std::array<long long, 22>, 10> buttons{};
    std::array<std::array<long long, 2>, 10> sticks{};
    std::array<std::array<long long, 2>, 10> motions{};
    std::array<std::array<long long, 2>, 10> triggers{};
    std::array<long long, 10> rings{};
    std::array<long long, 16> touches{};
};

} // namespace Control
