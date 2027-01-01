// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string>

#include "frontend_common/control/control_jobs.h"

/// room.* (Ruling 1328) without Qt: the same policy, answers and fixed refusal texts as ControlServer::Room on the
/// desktop. A frontend supplies RoomControl, whose functions are the ones its room-by-code buttons call.
namespace Control {

struct RoomSnapshot {
    enum class Role { None, Creating, Joining, Creator, Guest, OtherRoom };
    Role role = Role::None;
    std::string code; ///< The shown code, only while this process created the room and it is valid.
    std::optional<int> seconds_left;
    std::optional<int> members;
    std::optional<int> capacity;
    std::optional<int> attaching;
    std::string admission; ///< Creator only: open, ended or closed.
    bool new_code = false; ///< Creator only: New Code can be pressed now.
    std::string progress;  ///< Fixed texts.
    std::string failure;   ///< Fixed texts.
    std::string hold;      ///< Why the last press was held: nickname, lan_online, interface, joining, closing, ...
};

class RoomControl {
public:
    virtual ~RoomControl() = default;
    [[nodiscard]] virtual RoomSnapshot Snapshot() = 0;
    [[nodiscard]] virtual bool ValidCode(const std::string& code) = 0;
    /// Create Room, or New Code while hosting. Returns room.status's result, or RoomRefusal.
    virtual Json Create() = 0;
    virtual Json Join(const std::string& code) = 0;
    /// Cancel an attempt under way, else Leave Room without its prompt.
    virtual Json Leave() = 0;
};

/// room.status's result: never the code.
[[nodiscard]] Json RoomStatus(const RoomSnapshot& room);
/// The error for a held press; fixed texts only.
[[nodiscard]] Json RoomRefusal(const std::string& hold);
/// Returns the frontend's room, or null while it is not available (read again when a job runs).
using RoomProvider = std::function<RoomControl*()>;

/// The room.* dispatch. Create, join and leave run as jobs.
[[nodiscard]] Json RoomDispatch(const std::string& method, const Json& params, const RoomProvider& rooms,
                                Jobs& jobs);

} // namespace Control
