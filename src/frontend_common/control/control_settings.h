// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <string>

#include "frontend_common/control/control_protocol.h"

namespace Control {

/// settings.list/get/set/save and log.filter without Qt: the desktop adapter's rules (src/yuzu/control_adapter.cpp:
/// DescribeSetting, FindSetting, SetValidated, same texts) over the shared Settings. The frontend supplies what
/// differs: its extra scopes (the desktop's "ui"), whether a game runs, a modal check, applying and saving.
class SettingsControl {
public:
    struct Frontend {
        std::function<bool()> powered_on;
        std::function<bool()> modal = [] { return false; };
        std::function<void()> apply;            ///< System::ApplySettings and anything the frontend refreshes.
        std::function<void()> save;             ///< Write the configuration file.
        std::function<void()> stop_ldn_listener; ///< Before ldn_mitm/network_interface change (desktop behaviour).
    };

    explicit SettingsControl(Frontend frontend);

    /// settings.*, log.filter; unknown_method otherwise.
    [[nodiscard]] Json Handle(const std::string& method, const Json& params);

private:
    Frontend frontend;
};

} // namespace Control
