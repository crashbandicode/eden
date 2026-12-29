// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <nlohmann/json.hpp>

/// Qt-free half of Eden's control protocol (CONTROL_PROTOCOL.md): JSON lines, envelopes, limits and the log policy.
/// The values here are the desktop server's (src/yuzu/control_server.cpp); tests/control checks both answer alike.
namespace Control {

using Json = nlohmann::json;

inline constexpr std::size_t MaxRequest = 1024 * 1024;
inline constexpr std::size_t MaxResponse = 16 * 1024 * 1024;
inline constexpr std::size_t MaxLog = 4 * 1024 * 1024;
inline constexpr int MaxConnections = 32;
inline constexpr int MaxActiveJobs = 32;
inline constexpr int MaxJobHistory = 128;
inline constexpr int RequestsPerRead = 16;
inline constexpr int DefaultIdleTimeoutMs = 15000;
inline constexpr int Protocol = 1;

[[nodiscard]] Json Success(Json result = Json::object());
[[nodiscard]] Json Error(std::string_view code, std::string_view message);

struct Request {
    std::optional<Json> id; ///< Absent ids are absent in the reply too (as Qt drops an undefined value).
    std::string method;
    Json params = Json::object();
};

/// One request line (without its newline). Returns the request, or the complete error response to send.
[[nodiscard]] std::variant<Request, Json> ParseRequest(std::string_view line);

/// room.* may carry a room code in parameters and replies: their log lines keep the method and error code only.
[[nodiscard]] bool IsRoomMethod(std::string_view method);

/// The control log's request and reply lines (without time fields).
[[nodiscard]] Json RequestLogLine(const Request& request);
[[nodiscard]] Json ReplyLogLine(const Request& request, const Json& response);

/// An exception thrown by a handler, as the reply: room.* get a fixed text.
[[nodiscard]] Json ExceptionReply(std::string_view method, const char* what);

/// Sets the reply's id the way the desktop does (absent stays absent).
void SetId(Json& response, const std::optional<Json>& id);

/// Compact JSON plus newline; a reply over MaxResponse becomes response_too_large with the same id.
[[nodiscard]] std::string Serialize(const Json& response);

/// True for a JSON number that is an integer within [minimum, maximum] (the desktop's strict-integer rule).
[[nodiscard]] bool Integer(const Json& value, long long minimum, long long maximum);

} // namespace Control
