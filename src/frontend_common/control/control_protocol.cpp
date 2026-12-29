// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>

#include "frontend_common/control/control_protocol.h"

namespace Control {

Json Success(Json result) {
    return Json{{"ok", true}, {"result", std::move(result)}};
}

Json Error(std::string_view code, std::string_view message) {
    return Json{{"ok", false}, {"error", Json{{"code", code}, {"message", message}}}};
}

void SetId(Json& response, const std::optional<Json>& id) {
    if (id) {
        response["id"] = *id;
    } else {
        response.erase("id");
    }
}

std::variant<Request, Json> ParseRequest(std::string_view line) {
    Json document = Json::parse(line.begin(), line.end(), nullptr, false);
    if (document.is_discarded() || !document.is_object()) {
        return Error("invalid_json", "Expected one JSON object per line");
    }
    std::optional<Json> id;
    if (const auto it = document.find("id"); it != document.end()) {
        id = *it;
    }
    const auto method = document.find("method");
    const auto params = document.find("params");
    const bool bad_method = method == document.end() || !method->is_string() ||
                            method->get_ref<const std::string&>().empty() ||
                            method->get_ref<const std::string&>().size() > 128;
    const bool bad_params = params != document.end() && !params->is_object();
    const bool bad_id = id && (id->is_array() || id->is_object());
    if (bad_method || bad_params || bad_id) {
        auto response = Error("invalid_request", "method must be a string, params an object, id a scalar");
        SetId(response, id);
        return response;
    }
    Request request;
    request.id = std::move(id);
    request.method = method->get<std::string>();
    if (params != document.end()) {
        request.params = *params;
    }
    return request;
}

bool IsRoomMethod(std::string_view method) {
    return method.starts_with("room.");
}

Json RequestLogLine(const Request& request) {
    Json line{{"event", "request"}, {"method", request.method}};
    line["id"] = request.id.value_or(nullptr);
    if (!IsRoomMethod(request.method)) {
        const auto target = request.params.find("target");
        line["target"] = target != request.params.end() ? *target : Json(nullptr);
    }
    return line;
}

Json ReplyLogLine(const Request& request, const Json& response) {
    Json error = response.contains("error") ? response.at("error") : Json(nullptr);
    if (IsRoomMethod(request.method) && error.is_object()) {
        error = Json{{"code", error.value("code", Json(nullptr))}};
    }
    Json line{{"event", "reply"}, {"ok", response.value("ok", false)}, {"error", error}};
    line["id"] = request.id.value_or(nullptr);
    return line;
}

Json ExceptionReply(std::string_view method, const char* what) {
    return Error("exception", IsRoomMethod(method) ? std::string_view{"Room operation failed"}
                                                   : std::string_view{what ? what : "exception"});
}

std::string Serialize(const Json& response) {
    // Replace invalid UTF-8 rather than throw: a reply is always sent.
    auto bytes = response.dump(-1, ' ', false, Json::error_handler_t::replace);
    if (bytes.size() > MaxResponse) {
        auto error = Error("response_too_large", "Use a narrower target, brief mode, or a smaller range");
        if (response.contains("id")) {
            error["id"] = response.at("id");
        }
        bytes = error.dump(-1, ' ', false, Json::error_handler_t::replace);
    }
    bytes.push_back('\n');
    return bytes;
}

bool Integer(const Json& value, long long minimum, long long maximum) {
    if (value.is_number_integer()) {
        // Unsigned values above the signed range compare as out of range.
        if (value.is_number_unsigned() &&
            value.get<unsigned long long>() > static_cast<unsigned long long>(maximum)) {
            return false;
        }
        const auto number = value.get<long long>();
        return number >= minimum && number <= maximum;
    }
    if (value.is_number_float()) {
        const double number = value.get<double>();
        return std::isfinite(number) && std::trunc(number) == number &&
               number >= static_cast<double>(minimum) && number <= static_cast<double>(maximum);
    }
    return false;
}

} // namespace Control
