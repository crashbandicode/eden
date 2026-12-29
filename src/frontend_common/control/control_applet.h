// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "frontend_common/control/control_protocol.h"

namespace Control {

/// status.applet and applet.respond without Qt: the desktop's ForegroundApplet (src/yuzu/foreground_applet.cpp,
/// same fields, codes and texts). A frontend registers each applet it shows under its own token and clears it when
/// the applet closes; the newest registered applet is the foreground one. Thread-safe; the response runs unlocked.
class AppletTracker {
public:
    /// Performs the applet's own OK/Cancel; returns an empty string or the refusal text.
    using Response = std::function<std::string(bool cancel, const std::optional<std::string>& text)>;

    std::function<std::int64_t()> frame; ///< Emulated VI vsync count, for since_frame.

    void Show(std::uint64_t token, Json fields, const std::vector<std::string>& actions, bool accepts_text,
              Response response);
    void Clear(std::uint64_t token);
    void SetResponsePending(std::uint64_t token, bool pending);
    /// The foreground applet, or null.
    [[nodiscard]] Json Status() const;
    [[nodiscard]] Json Respond(const Json& params);

private:
    struct Entry {
        std::uint64_t token{};
        Json fields;
        std::vector<std::string> actions;
        bool accepts_text{};
        Response response;
        bool pending{};
    };
    mutable std::mutex mutex;
    std::vector<Entry> entries;
};

} // namespace Control
