// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "frontend_common/control/control_protocol.h"

/**
 * Input macro document model and its on-disk codec ("eden-input-macro", version 1), without Qt: the same format,
 * rules and texts as the desktop's src/yuzu/macro_file.{h,cpp} (which this replaces when the desktop moves onto
 * the shared library). Strings are UTF-8 here; the desktop's UTF-16 rules become: well-formed UTF-8, no control
 * characters (Unicode Cc), lengths counted in code points.
 *
 * JSON layout (all keys mandatory, unknown keys rejected, numbers are JSON numbers, integers integral):
 *   { "format": "eden-input-macro", "version": 1, "name": "...", "game_id": "" | 16 hex digits, "player": 0..9,
 *     "duration_frames": 1..216000, "bindings": {"keyboard": "...", "gamepad": "..."},
 *     "parent": {"name": "...", "marker": "..."}, "markers": [{"name", "frame"}], "events": [
 *       {"frame", "buttons": 22-bit mask, "sticks": [lx,ly,rx,ry], "triggers": [l,r],
 *        "motion": [{"delta_us", "gyro": [x,y,z], "accel": [x,y,z]}, {...}]} ] }
 * Every time is a frame number of the emulated display. Events are sparse full-state snapshots by frame.
 */
namespace Control::Macro {

constexpr int ButtonCount = 22;
constexpr std::uint64_t MaxFrames = 216000;
constexpr int MaxEvents = 216000;
constexpr std::int64_t MaxFileBytes = std::int64_t{64} * 1024 * 1024;
constexpr int MaxMarkers = 1024;
constexpr int MaxNameChars = 128;
constexpr int MaxShortcutChars = 256;
constexpr int GameIdChars = 16;
constexpr int MaxPlayer = 9;
constexpr std::int64_t MinMotionDeltaUs = 1;
constexpr std::int64_t MaxMotionDeltaUs = 1000000;
constexpr int FormatVersion = 1;
constexpr std::uint32_t ButtonMask = (std::uint32_t{1} << ButtonCount) - 1;

struct Motion {
    std::int64_t delta_us{10000};
    std::array<float, 3> gyro{};
    std::array<float, 3> accel{0, 0, -1};
    bool operator==(const Motion&) const = default;
};

struct Sample {
    std::uint32_t buttons{};
    std::array<float, 4> sticks{};
    std::array<float, 2> triggers{};
    std::array<Motion, 2> motion{};
    bool operator==(const Sample&) const = default;
};

struct Event {
    std::uint64_t frame{};
    Sample sample;
};

struct Marker {
    std::string name;
    std::uint64_t frame{};
};

struct Document {
    std::string name;
    std::string game_id;
    int player{};
    std::uint64_t duration_frames{};
    std::vector<Event> events;
    std::vector<Marker> markers;
    std::string keyboard_shortcut;
    std::string gamepad_shortcut;
    std::string parent_name;
    std::string parent_marker;
};

const char* FormatName();
/// The 22 button names in bit order (identical to input.schema's buttons).
const std::array<const char*, ButtonCount>& ButtonNames();

/// Code points in text, or -1 for malformed UTF-8 or a control character.
int CodePoints(const std::string& text);
/// Unicode whitespace trim test (as QString::trimmed).
bool Trimmed(const std::string& text);

bool Validate(const Document& document, std::string& error);
bool Load(const std::string& path, Document& out, std::string& error);
/// Validates, then writes atomically (temporary file + rename). Refuses an existing file unless overwrite,
/// and a symbolic link or non-regular file always. Never creates directories.
bool Save(const std::string& path, const Document& document, std::string& error, bool overwrite = false);
Json ToJson(const Document& document);
bool FromJson(const Json& object, Document& out, std::string& error);
bool MakePrefix(const Document& source, const std::string& marker_name, const std::string& new_name, Document& out,
                std::string& error);
const Sample& SampleAt(const Document& document, std::uint64_t frame);

} // namespace Control::Macro
