// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cctype>

#include "frontend_common/control/control_recording.h"

namespace Control {

namespace {
bool Read(const Json& params, const char* key, int fallback, int minimum, int maximum, int& result) {
    const auto it = params.find(key);
    if (it == params.end()) {
        result = fallback;
        return true;
    }
    if (!Integer(*it, minimum, maximum)) {
        return false;
    }
    result = static_cast<int>(it->get<double>());
    return true;
}

bool EndsWith(const std::string& path, const char* suffix) {
    const std::string tail = suffix;
    if (path.size() <= tail.size()) {
        return false;
    }
    return std::equal(tail.rbegin(), tail.rend(), path.rbegin(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
}

bool Absolute(const std::string& path) {
    return path.starts_with("/") || (path.size() > 2 && path[1] == ':' && (path[2] == '\\' || path[2] == '/'));
}
} // namespace

std::variant<RecordingRequest, std::string> ParseRecordingStart(const Json& params) {
    RecordingRequest request;
    if (const auto format = params.find("format"); format != params.end()) {
        if (!format->is_string()) {
            return std::string{"format must be \"gif\" or \"mp4\""};
        }
        if (*format == "mp4") {
            request.format = RecordingRequest::Format::Mp4;
        } else if (*format != "gif") {
            return std::string{"format must be \"gif\" or \"mp4\""};
        }
    }
    const bool mp4 = request.format == RecordingRequest::Format::Mp4;
    const std::string path_error = mp4 ? "path must be an absolute path ending in .mp4"
                                       : "path must be an absolute path ending in .gif";
    const auto path = params.find("path");
    if (path == params.end() || !path->is_string()) {
        return path_error;
    }
    request.path = path->get<std::string>();
    // Final extension only (QFileInfo::suffix), case-insensitive.
    if (!Absolute(request.path) || !EndsWith(request.path, mp4 ? ".mp4" : ".gif")) {
        return path_error;
    }
    if (!Read(params, "fps", mp4 ? 60 : 10, 1, mp4 ? 60 : 30, request.fps)) {
        return std::string{mp4 ? "fps must be an integer from 1 to 60 for mp4" : "fps must be an integer from 1 to 30 for gif"};
    }
    if (!Read(params, "width", mp4 ? 1920 : 640, 160, mp4 ? 1920 : 1280, request.width) ||
        (mp4 && request.width % 2 != 0)) {
        return std::string{mp4 ? "width must be an even integer from 160 to 1920 for mp4"
                               : "width must be an integer from 160 to 1280 for gif"};
    }
    if (!Read(params, "duration_ms", 30000, 100, mp4 ? 600000 : 120000, request.duration_ms)) {
        return std::string{mp4 ? "duration_ms must be an integer from 100 to 600000 for mp4"
                               : "duration_ms must be an integer from 100 to 120000 for gif"};
    }
    if (!mp4 && params.contains("bitrate_kbps")) {
        return std::string{"bitrate_kbps applies to mp4 only"};
    }
    if (mp4 && !Read(params, "bitrate_kbps", 0, 500, 50000, request.bitrate_kbps)) {
        return std::string{"bitrate_kbps must be an integer from 500 to 50000 for mp4"};
    }
    if (const auto take = params.find("take_id"); take != params.end()) {
        const bool valid = take->is_string() && !take->get_ref<const std::string&>().empty() &&
                           take->get_ref<const std::string&>().size() <= 64 &&
                           std::all_of(take->get_ref<const std::string&>().begin(),
                                       take->get_ref<const std::string&>().end(), [](char c) {
                                           return std::isalnum(static_cast<unsigned char>(c)) || c == '.' ||
                                                  c == '_' || c == '-';
                                       });
        if (!valid) {
            return std::string{"take_id must be 1 to 64 characters of A-Z, a-z, 0-9, '.', '_' or '-'"};
        }
        request.take_id = take->get<std::string>();
    }
    return request;
}

Json RecordingStatus(const RecordingState& s) {
    return Json{{"state", s.state},
                {"path", s.path},
                {"frames", s.frames},
                {"dropped_frames", s.dropped_frames},
                {"elapsed_ms", s.elapsed_ms},
                {"duration_ms", s.duration_ms},
                {"fps", s.fps},
                {"width", s.width},
                {"height", s.height},
                {"source_width", s.source_width},
                {"source_height", s.source_height},
                {"format", s.format},
                {"encoder", s.encoder},
                {"error", s.error},
                {"take_id", s.take_id.empty() ? Json(nullptr) : Json(s.take_id)}};
}

} // namespace Control
