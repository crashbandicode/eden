// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>

#include "frontend_common/control/control_applet.h"

namespace Control {

void AppletTracker::Show(std::uint64_t token, Json fields, const std::vector<std::string>& actions,
                         bool accepts_text, Response response) {
    using namespace std::chrono;
    fields["since_ms"] = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    fields["since_frame"] = frame ? frame() : 0;
    fields["actions"] = actions;
    fields["accepts_text"] = accepts_text;
    std::scoped_lock lock{mutex};
    std::erase_if(entries, [token](const Entry& entry) { return entry.token == token; });
    entries.push_back({token, std::move(fields), actions, accepts_text, std::move(response)});
}

void AppletTracker::Clear(std::uint64_t token) {
    std::scoped_lock lock{mutex};
    std::erase_if(entries, [token](const Entry& entry) { return entry.token == token; });
}

void AppletTracker::SetResponsePending(std::uint64_t token, bool pending) {
    std::scoped_lock lock{mutex};
    for (auto& entry : entries) {
        if (entry.token == token) entry.pending = pending;
    }
}

Json AppletTracker::Status() const {
    std::scoped_lock lock{mutex};
    if (entries.empty()) {
        return nullptr;
    }
    const auto& current = entries.back();
    Json fields = current.fields;
    fields["response_pending"] = current.pending;
    if (current.pending) {
        fields["actions"] = Json::array();
        fields["accepts_text"] = false;
    }
    return fields;
}

Json AppletTracker::Respond(const Json& params) {
    const auto action_it = params.find("action");
    const std::string action = action_it != params.end() && action_it->is_string() ? action_it->get<std::string>() : "";
    const bool cancel = action == "cancel";
    const bool has_text = params.contains("text");
    if ((!cancel && action != "ok") || params.size() != (has_text ? 2u : 1u) ||
        (has_text && (cancel || !params.at("text").is_string()))) {
        return Error("invalid_params", "Use action ok or cancel; only ok accepts optional string text");
    }
    Response response;
    Json kind;
    {
        std::scoped_lock lock{mutex};
        if (entries.empty()) {
            return Error("no_applet", "No frontend applet is visible");
        }
        const auto& current = entries.back();
        if (current.pending) {
            return Error("busy", "Wait for the guest to check or finish the current response");
        }
        if (std::find(current.actions.begin(), current.actions.end(), action) == current.actions.end() ||
            (has_text && !current.accepts_text)) {
            return Error("applet_response_rejected", "Check the applet's actions and accepts_text in status");
        }
        // The callback may close its applet and clear the entry; copy what is needed first.
        response = current.response;
        kind = current.fields.value("kind", Json(nullptr));
    }
    const auto error = response(cancel, has_text ? std::optional{params.at("text").get<std::string>()} : std::nullopt);
    if (!error.empty()) {
        return Error("applet_response_rejected", error);
    }
    return Success(Json{{"kind", kind}, {"action", action}});
}

} // namespace Control
