// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <functional>
#include <string>

#include "frontend_common/control/control_jobs.h"
#include "frontend_common/control/control_room.h"

namespace Control {

/// The methods every frontend answers the same way (ping, schema, jobs.*, room.*), with the frontend's own methods
/// (status, game.*, ...) passed to its handler. The schema lists the shared methods and the frontend's, so a client
/// discovers one interface. Used by the Android frontend and by the tests' POSIX fixture.
class Dispatcher {
public:
    using Handler = std::function<Json(const std::string& method, const Json& params)>;

    struct Frontend {
        std::string platform;            ///< "android", "fixture", ...
        Json methods = Json::array();    ///< The frontend's method names.
        Json params = Json::object();    ///< Their parameter descriptions.
        Json errors = Json::array();     ///< Error codes beyond the shared ones.
        Handler handler;                 ///< Everything not shared; unknown_method when it does not answer.
        int idle_timeout_ms = DefaultIdleTimeoutMs;
    };

    Dispatcher(Jobs& jobs, RoomProvider rooms, Frontend frontend);

    [[nodiscard]] Json Handle(const std::string& method, const Json& params);
    [[nodiscard]] Json Schema() const;

private:
    Jobs& jobs;
    RoomProvider rooms;
    Frontend frontend;
    std::chrono::steady_clock::time_point started;
};

} // namespace Control
