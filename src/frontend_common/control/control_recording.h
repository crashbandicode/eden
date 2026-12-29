// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>
#include <variant>

#include "frontend_common/control/control_protocol.h"

namespace Control {

/// recording.start's parameters: the desktop's rules (src/yuzu/recording_request.h, same ranges and texts) plus
/// take_id, the film runner's take, echoed in every recording.status so a clip receipt names its take.
struct RecordingRequest {
    enum class Format { Gif, Mp4 };
    Format format{Format::Gif};
    std::string path;
    int fps{};
    int width{};
    int duration_ms{};
    int bitrate_kbps{};
    std::string take_id;
};

/// Returns a request or an English error naming the offending field.
[[nodiscard]] std::variant<RecordingRequest, std::string> ParseRecordingStart(const Json& params);

/// recording.status's fields, as the desktop's GifRecorder::Status reports them, plus take_id.
struct RecordingState {
    std::string state = "idle"; ///< idle, recording, finished, error
    std::string path;
    std::string format;
    std::string encoder;
    std::string error;
    std::string take_id;
    long long frames{};
    long long dropped_frames{};
    long long elapsed_ms{};
    int duration_ms{};
    int fps{};
    int width{};
    int height{};
    int source_width{};
    int source_height{};
};

[[nodiscard]] Json RecordingStatus(const RecordingState& state);

} // namespace Control
