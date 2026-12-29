// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <unistd.h>

#include "frontend_common/control/control_dispatcher.h"

namespace Control {

namespace {
// The desktop's texts (src/yuzu/control_server.cpp), so both schemas describe room.* and jobs.get alike.
const Json& SharedParams() {
    static const Json params = {
        {"room.create", "{} -> job; presses Create Room of the room-by-code window (New Code once the code "
                        "expired); the job's result is room.status; follow room.status for progress"},
        {"room.code", "{} -> code (XXXX-XXXX as shown), seconds_left (null when the code does not rotate); the "
                      "creator only, while the code is valid, else no_code"},
        {"room.join", "{code:string, any form the code field takes} -> job; presses Join; invalid codes are "
                      "refused at once (invalid_code); follow room.status"},
        {"room.status", "{} -> role none|creating|joining|creator|guest|room, members, capacity, attaching, "
                        "admission open|ended|closed (creator), code_shown, seconds_left, progress, failure, hold; "
                        "never the code"},
        {"room.leave", "{} -> job; cancels an attempt under way, else Leave Room without its prompt (a creator "
                       "with guests hands the room over first); idempotent; result is room.status"},
        {"jobs.get", "{job} -> state queued|running|done|error and the final response"}};
    return params;
}

const Json& SharedErrors() {
    static const Json errors = Json::array({"invalid_json",      "invalid_request", "request_too_large", "response_too_large",
                                "unknown_method",    "invalid_params",  "busy",              "unknown_job",
                                "not_ready",         "exception",       "invalid_code",      "in_room",
                                "no_code",           "no_interface",    "nickname_required", "lan_online",
                                "closing",           "already_hosting", "handed_over",       "refused"});
    return errors;
}

const Json& SharedMethods() {
    static const Json methods = Json::array({"ping",        "schema",    "jobs.list",   "jobs.get",  "room.create",
                                 "room.code",   "room.join", "room.status", "room.leave"});
    return methods;
}
} // namespace

Dispatcher::Dispatcher(Jobs& jobs_, RoomProvider rooms_, Frontend frontend_)
    : jobs{jobs_}, rooms{std::move(rooms_)}, frontend{std::move(frontend_)},
      started{std::chrono::steady_clock::now()} {}

Json Dispatcher::Schema() const {
    Json methods = SharedMethods();
    for (const auto& method : frontend.methods) {
        methods.push_back(method);
    }
    Json params = SharedParams();
    params.update(frontend.params);
    Json errors = SharedErrors();
    for (const auto& code : frontend.errors) {
        if (std::find(errors.begin(), errors.end(), code) == errors.end()) {
            errors.push_back(code);
        }
    }
    return Json{{"protocol", Protocol},
                {"platform", frontend.platform},
                {"methods", std::move(methods)},
                {"params", std::move(params)},
                {"rooms", "room.* never write the code to the control log, an error text or the system log"},
                {"mutations", "Game and room operations return accepted/job. Inspect jobs.get with {job:id}."},
                {"errors", std::move(errors)},
                {"limits", Json{{"request_bytes", MaxRequest},
                                {"response_bytes", MaxResponse},
                                {"connections", MaxConnections},
                                {"idle_timeout_ms", frontend.idle_timeout_ms},
                                {"active_jobs", MaxActiveJobs},
                                {"job_history", MaxJobHistory},
                                {"requests_per_read", RequestsPerRead}}}};
}

Json Dispatcher::Handle(const std::string& method, const Json& params) {
    if (method == "ping") {
        const auto uptime =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
        return Success(Json{{"protocol", Protocol},
                            {"pid", static_cast<long long>(::getpid())},
                            {"uptime_ms", uptime.count()},
                            {"ready", true},
                            {"modal", false},
                            {"popup", false},
                            {"active_jobs", jobs.Active()},
                            {"background", false},
                            {"platform", frontend.platform}});
    }
    if (method == "schema") {
        return Success(Schema());
    }
    if (method == "jobs.list") {
        return jobs.List();
    }
    if (method == "jobs.get") {
        return jobs.Get(params);
    }
    if (IsRoomMethod(method)) {
        return RoomDispatch(method, params, rooms, jobs);
    }
    if (frontend.handler) {
        return frontend.handler(method, params);
    }
    return Error("unknown_method", "Unknown emulator control method");
}

} // namespace Control
