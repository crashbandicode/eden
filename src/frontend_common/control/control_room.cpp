// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "frontend_common/control/control_room.h"

namespace Control {

namespace {
Json Number(const std::optional<int>& value) {
    return value ? Json(*value) : Json(nullptr);
}

Json Text(const std::string& value) {
    return value.empty() ? Json(nullptr) : Json(value);
}

Json Unavailable() {
    return Error("not_ready", "The room window is not available");
}
} // namespace

Json RoomStatus(const RoomSnapshot& room) {
    using Role = RoomSnapshot::Role;
    const char* role = "none";
    switch (room.role) {
    case Role::None: role = "none"; break;
    case Role::Creating: role = "creating"; break;
    case Role::Joining: role = "joining"; break;
    case Role::Creator: role = "creator"; break;
    case Role::Guest: role = "guest"; break;
    case Role::OtherRoom: role = "room"; break;
    }
    const bool shown = !room.code.empty();
    return Json{{"role", role},
                {"members", Number(room.members)},
                {"capacity", Number(room.capacity)},
                {"attaching", Number(room.attaching)},
                {"admission", Text(room.admission)},
                {"code_shown", shown},
                {"seconds_left", shown ? Number(room.seconds_left) : Json(nullptr)},
                {"progress", Text(room.progress)},
                {"failure", Text(room.failure)},
                {"hold", Text(room.hold)}};
}

Json RoomRefusal(const std::string& hold) {
    // Fixed texts: a refusal never repeats what was sent.
    if (hold == "nickname") {
        return Error("nickname_required", "Enter a nickname of 4 to 20 characters in the room window first");
    }
    if (hold == "lan_online") {
        return Error("lan_online", "LAN Online is on; turn it off and restart Eden to use a room code");
    }
    if (hold == "interface") {
        return Error("no_interface", "Select a network interface in Eden's settings first");
    }
    if (hold == "joining" || hold == "busy") {
        return Error("busy", "A room attempt is under way; follow room.status or use room.leave");
    }
    if (hold == "in_room") {
        return Error("in_room", "Already in a room; use room.leave first");
    }
    if (hold == "closing") {
        return Error("closing", "The previous room or attempt is still closing; try again in a moment");
    }
    if (hold == "invalid_code") {
        return Error("invalid_code", "Expected an 8-character room code");
    }
    if (hold == "handed_over") {
        return Error("handed_over", "This room was handed over and admits nobody new");
    }
    if (hold == "already_hosting") {
        return Error("already_hosting", "This room's code is still valid; read it with room.code");
    }
    return Error("refused", "The room window did not start an attempt; inspect room.status");
}

Json RoomDispatch(const std::string& method, const Json& params, const RoomProvider& provider, Jobs& jobs) {
    const bool join = method == "room.join";
    if (!join && method != "room.create" && method != "room.code" && method != "room.status" &&
        method != "room.leave") {
        return Error("unknown_method", "Unknown room method");
    }
    const auto code = params.find("code");
    if (join ? (params.size() != 1 || code == params.end() || !code->is_string()) : !params.empty()) {
        return Error("invalid_params", join ? "room.join takes {code:string} only"
                                            : "This room method takes an empty parameter object");
    }
    RoomControl* rooms = provider ? provider() : nullptr;
    if (!rooms) {
        return Error("not_ready", "The room window is not available yet");
    }
    using Role = RoomSnapshot::Role;
    const auto room = rooms->Snapshot();
    if (method == "room.status") {
        return Success(RoomStatus(room));
    }
    if (method == "room.code") {
        // Only the room's creator has a code to hand out, and only while it is valid.
        if ((room.role == Role::Creator || room.role == Role::Creating) && !room.code.empty()) {
            return Success(Json{{"code", room.code}, {"seconds_left", Number(room.seconds_left)}});
        }
        return Error("no_code", "No room code to hand out: only the creator has one, while it is valid");
    }
    if (method == "room.leave") {
        return jobs.Enqueue(method, [provider] {
            auto* current = provider();
            return current ? current->Leave() : Unavailable();
        });
    }
    // Create and Join are refused where the window does not offer them.
    if (room.role == Role::Creating || room.role == Role::Joining) {
        return RoomRefusal("busy");
    }
    if (room.role == Role::Guest || room.role == Role::OtherRoom || (join && room.role == Role::Creator)) {
        return RoomRefusal("in_room");
    }
    if (join) {
        const auto& entry = code->get_ref<const std::string&>();
        if (!rooms->ValidCode(entry)) {
            return RoomRefusal("invalid_code");
        }
        return jobs.Enqueue(method, [provider, entry] {
            auto* current = provider();
            return current ? current->Join(entry) : Unavailable();
        });
    }
    if (room.role == Role::Creator && room.admission == "closed") {
        return RoomRefusal("handed_over");
    }
    if (room.role == Role::Creator && room.admission != "ended") {
        return RoomRefusal("already_hosting"); // New Code is offered once the code expired
    }
    return jobs.Enqueue(method, [provider] {
        auto* current = provider();
        return current ? current->Create() : Unavailable();
    });
}

} // namespace Control
