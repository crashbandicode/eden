// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Port of src/yuzu/macro_file.cpp (same format, rules and English texts) to std::string and nlohmann::json.

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string_view>
#include <system_error>
#include <vector>

#include "frontend_common/control/macro_file.h"

namespace Control::Macro {

namespace {

constexpr double StickLimit = 1.0;
constexpr double TriggerLimit = 1.0;
constexpr double MotionLimit = 100.0;

bool InRange(double value, double low, double high) {
    return value >= low && value <= high;
}

bool Fail(std::string& error, std::string message) {
    error = std::move(message);
    return false;
}

std::string Num(double value) {
    char text[32];
    std::snprintf(text, sizeof(text), "%g", value);
    return text;
}

/// Decodes one UTF-8 sequence at text[i]; returns the code point or -1, advancing i.
long Decode(const std::string& text, std::size_t& i) {
    const auto byte = [&](std::size_t at) { return static_cast<unsigned char>(text[at]); };
    const unsigned char lead = byte(i);
    int length = 0;
    long code = 0;
    if (lead < 0x80) {
        ++i;
        return lead;
    } else if ((lead & 0xE0) == 0xC0) {
        length = 2;
        code = lead & 0x1F;
    } else if ((lead & 0xF0) == 0xE0) {
        length = 3;
        code = lead & 0x0F;
    } else if ((lead & 0xF8) == 0xF0) {
        length = 4;
        code = lead & 0x07;
    } else {
        return -1;
    }
    if (i + static_cast<std::size_t>(length) > text.size()) {
        return -1;
    }
    for (int k = 1; k < length; ++k) {
        const unsigned char next = byte(i + static_cast<std::size_t>(k));
        if ((next & 0xC0) != 0x80) {
            return -1;
        }
        code = (code << 6) | (next & 0x3F);
    }
    // Overlong forms, surrogates and values past U+10FFFF are malformed.
    static constexpr long Minimum[5] = {0, 0, 0x80, 0x800, 0x10000};
    if (code < Minimum[length] || (code >= 0xD800 && code <= 0xDFFF) || code > 0x10FFFF) {
        return -1;
    }
    i += static_cast<std::size_t>(length);
    return code;
}

bool Space(long code) {
    // QChar::isSpace: Unicode White_Space.
    return (code >= 0x09 && code <= 0x0D) || code == 0x20 || code == 0x85 || code == 0xA0 || code == 0x1680 ||
           (code >= 0x2000 && code <= 0x200A) || code == 0x2028 || code == 0x2029 || code == 0x202F ||
           code == 0x205F || code == 0x3000;
}

std::string TextError(const std::string& text, int max_chars) {
    const int count = CodePoints(text);
    if (count < 0) {
        return "contains control characters or invalid UTF-16";
    }
    if (count > max_chars) {
        return "is longer than " + std::to_string(max_chars) + " characters";
    }
    return {};
}

std::string NameError(const std::string& name) {
    if (name.empty()) {
        return "must not be empty";
    }
    if (!Trimmed(name)) {
        return "must not start or end with whitespace";
    }
    return TextError(name, MaxNameChars);
}

std::string SampleError(const Sample& sample) {
    if ((sample.buttons & ~ButtonMask) != 0) {
        return "buttons has bits outside the " + std::to_string(ButtonCount) + " button mask";
    }
    for (const float stick : sample.sticks) {
        if (!InRange(static_cast<double>(stick), -StickLimit, StickLimit)) {
            return "sticks must be finite numbers in [-1, 1]";
        }
    }
    for (const float trigger : sample.triggers) {
        if (!InRange(static_cast<double>(trigger), 0.0, TriggerLimit)) {
            return "triggers must be finite numbers in [0, 1]";
        }
    }
    for (const Motion& motion : sample.motion) {
        if (motion.delta_us < MinMotionDeltaUs || motion.delta_us > MaxMotionDeltaUs) {
            return "motion delta_us must be in [" + std::to_string(MinMotionDeltaUs) + ", " +
                   std::to_string(MaxMotionDeltaUs) + "]";
        }
        for (const auto* axes : {&motion.gyro, &motion.accel}) {
            for (const float value : *axes) {
                if (!InRange(static_cast<double>(value), -MotionLimit, MotionLimit)) {
                    return "motion gyro/accel must be finite numbers in [-100, 100]";
                }
            }
        }
    }
    return {};
}

// The shortest of 6 or 9 significant digits that reads back as exactly the same float.
double FloatValue(float value) {
    const double exact = static_cast<double>(value);
    char text[40];
    std::snprintf(text, sizeof(text), "%.6g", exact);
    const double short_form = std::strtod(text, nullptr);
    if (static_cast<float>(short_form) == value) {
        return short_form;
    }
    std::snprintf(text, sizeof(text), "%.9g", exact);
    return std::strtod(text, nullptr);
}

template <std::size_t N>
Json FloatArray(const std::array<float, N>& values) {
    Json array = Json::array();
    for (const float value : values) {
        array.push_back(FloatValue(value));
    }
    return array;
}

Json EventToJson(const Event& event) {
    Json motion = Json::array();
    for (const Motion& m : event.sample.motion) {
        motion.push_back(Json{{"delta_us", m.delta_us}, {"gyro", FloatArray(m.gyro)}, {"accel", FloatArray(m.accel)}});
    }
    return Json{{"frame", static_cast<std::int64_t>(event.frame)},
                {"buttons", static_cast<std::int64_t>(event.sample.buttons)},
                {"sticks", FloatArray(event.sample.sticks)},
                {"triggers", FloatArray(event.sample.triggers)},
                {"motion", std::move(motion)}};
}

bool KeysExactly(const Json& object, std::initializer_list<const char*> keys, std::string& detail) {
    for (const char* key : keys) {
        if (!object.contains(key)) {
            detail = std::string{"missing key \""} + key + "\"";
            return false;
        }
    }
    if (object.size() != keys.size()) {
        for (const auto& item : object.items()) {
            if (std::none_of(keys.begin(), keys.end(), [&](const char* key) { return item.key() == key; })) {
                detail = "unknown key \"" + item.key() + "\"";
                return false;
            }
        }
    }
    return true;
}

bool ReadObject(const Json& value, std::initializer_list<const char*> keys, std::string& detail) {
    if (!value.is_object()) {
        detail = "must be an object";
        return false;
    }
    return KeysExactly(value, keys, detail);
}

bool ReadString(const Json& value, std::string& out, std::string& detail) {
    if (!value.is_string()) {
        detail = "must be a string";
        return false;
    }
    out = value.get<std::string>();
    return true;
}

bool ReadInteger(const Json& value, std::int64_t low, std::int64_t high, std::int64_t& out, std::string& detail) {
    if (!value.is_number()) {
        detail = "must be a number";
        return false;
    }
    const double number = value.get<double>();
    if (!InRange(number, static_cast<double>(low), static_cast<double>(high)) ||
        number != static_cast<double>(static_cast<std::int64_t>(number))) {
        detail = "must be an integer in [" + std::to_string(low) + ", " + std::to_string(high) + "]";
        return false;
    }
    out = static_cast<std::int64_t>(number);
    return true;
}

template <std::size_t N>
bool ReadFloats(const Json& value, double low, double high, std::array<float, N>& out, std::string& detail) {
    if (!value.is_array() || value.size() != N) {
        detail = "must be an array of " + std::to_string(N) + " numbers";
        return false;
    }
    for (std::size_t i = 0; i < N; ++i) {
        const Json& item = value[i];
        if (!item.is_number() || !InRange(item.get<double>(), low, high)) {
            detail = "must contain only numbers in [" + Num(low) + ", " + Num(high) + "]";
            return false;
        }
        out[i] = static_cast<float>(item.get<double>());
    }
    return true;
}

bool ReadMotion(const Json& value, Motion& out, std::string& detail) {
    if (!ReadObject(value, {"delta_us", "gyro", "accel"}, detail)) {
        return false;
    }
    std::int64_t delta = 0;
    if (!ReadInteger(value.at("delta_us"), MinMotionDeltaUs, MaxMotionDeltaUs, delta, detail)) {
        detail = "delta_us " + detail;
        return false;
    }
    out.delta_us = delta;
    if (!ReadFloats(value.at("gyro"), -MotionLimit, MotionLimit, out.gyro, detail)) {
        detail = "gyro " + detail;
        return false;
    }
    if (!ReadFloats(value.at("accel"), -MotionLimit, MotionLimit, out.accel, detail)) {
        detail = "accel " + detail;
        return false;
    }
    return true;
}

bool ReadEvent(const Json& value, Event& out, std::string& detail) {
    if (!ReadObject(value, {"frame", "buttons", "sticks", "triggers", "motion"}, detail)) {
        return false;
    }
    std::int64_t number = 0;
    if (!ReadInteger(value.at("frame"), 0, static_cast<std::int64_t>(MaxFrames), number, detail)) {
        detail = "frame " + detail;
        return false;
    }
    out.frame = static_cast<std::uint64_t>(number);
    if (!ReadInteger(value.at("buttons"), 0, ButtonMask, number, detail)) {
        detail = "buttons " + detail;
        return false;
    }
    out.sample.buttons = static_cast<std::uint32_t>(number);
    if (!ReadFloats(value.at("sticks"), -StickLimit, StickLimit, out.sample.sticks, detail)) {
        detail = "sticks " + detail;
        return false;
    }
    if (!ReadFloats(value.at("triggers"), 0.0, TriggerLimit, out.sample.triggers, detail)) {
        detail = "triggers " + detail;
        return false;
    }
    const Json& motion = value.at("motion");
    if (!motion.is_array() || motion.size() != 2) {
        detail = "motion must be an array of 2 objects";
        return false;
    }
    for (std::size_t i = 0; i < 2; ++i) {
        if (!ReadMotion(motion[i], out.sample.motion[i], detail)) {
            detail = "motion[" + std::to_string(i) + "] " + detail;
            return false;
        }
    }
    return true;
}

} // namespace

const char* FormatName() {
    return "eden-input-macro";
}

const std::array<const char*, ButtonCount>& ButtonNames() {
    static const std::array<const char*, ButtonCount> names{
        "a",    "b",  "x",     "y",    "lstick",  "rstick",  "l",    "r",       "zl",       "zr",      "plus",
        "minus", "left", "up", "right", "down", "sl_left", "sr_left", "home", "capture", "sl_right", "sr_right"};
    return names;
}

int CodePoints(const std::string& text) {
    int count = 0;
    for (std::size_t i = 0; i < text.size();) {
        const long code = Decode(text, i);
        if (code < 0 || code <= 0x1F || (code >= 0x7F && code <= 0x9F)) {
            return -1;
        }
        ++count;
    }
    return count;
}

bool Trimmed(const std::string& text) {
    std::vector<long> codes;
    for (std::size_t i = 0; i < text.size();) {
        const long code = Decode(text, i);
        if (code < 0) {
            return true; // malformed text is reported by CodePoints
        }
        codes.push_back(code);
    }
    return codes.empty() || (!Space(codes.front()) && !Space(codes.back()));
}

bool Validate(const Document& document, std::string& error) {
    if (const auto why = NameError(document.name); !why.empty()) {
        return Fail(error, "name " + why);
    }
    if (!document.game_id.empty()) {
        const bool ok = document.game_id.size() == GameIdChars &&
                        std::all_of(document.game_id.begin(), document.game_id.end(), [](char c) {
                            return std::string_view{"0123456789abcdefABCDEF"}.find(c) != std::string_view::npos;
                        });
        if (!ok) {
            return Fail(error, "game_id must be empty or " + std::to_string(GameIdChars) + " hexadecimal digits");
        }
    }
    if (document.player < 0 || document.player > MaxPlayer) {
        return Fail(error, "player must be in [0, " + std::to_string(MaxPlayer) + "]");
    }
    if (document.duration_frames < 1 || document.duration_frames > MaxFrames) {
        return Fail(error, "duration_frames must be in [1, " + std::to_string(MaxFrames) + "]");
    }
    if (const auto why = TextError(document.keyboard_shortcut, MaxShortcutChars); !why.empty()) {
        return Fail(error, "keyboard shortcut " + why);
    }
    if (const auto why = TextError(document.gamepad_shortcut, MaxShortcutChars); !why.empty()) {
        return Fail(error, "gamepad shortcut " + why);
    }
    if (document.parent_name.empty() != document.parent_marker.empty()) {
        return Fail(error, "parent name and parent marker must be set together");
    }
    if (!document.parent_name.empty()) {
        if (const auto why = NameError(document.parent_name); !why.empty()) {
            return Fail(error, "parent name " + why);
        }
        if (const auto why = NameError(document.parent_marker); !why.empty()) {
            return Fail(error, "parent marker " + why);
        }
        if (document.parent_name == document.name) {
            return Fail(error, "a macro cannot be its own parent");
        }
    }
    if (document.events.empty()) {
        return Fail(error, "the macro has no recorded frames");
    }
    if (document.events.size() > static_cast<std::size_t>(MaxEvents)) {
        return Fail(error, "more than " + std::to_string(MaxEvents) + " events");
    }
    if (document.events.front().frame != 0) {
        return Fail(error, "the first event must be at frame 0");
    }
    for (std::size_t i = 0; i < document.events.size(); ++i) {
        const Event& event = document.events[i];
        if (i > 0 && event.frame <= document.events[i - 1].frame) {
            return Fail(error, "events[" + std::to_string(i) + "]: frames must be strictly ascending");
        }
        if (event.frame >= document.duration_frames) {
            return Fail(error, "events[" + std::to_string(i) + "]: frame is not before duration_frames");
        }
        if (const auto why = SampleError(event.sample); !why.empty()) {
            return Fail(error, "events[" + std::to_string(i) + "]: " + why);
        }
    }
    if (document.markers.size() > static_cast<std::size_t>(MaxMarkers)) {
        return Fail(error, "more than " + std::to_string(MaxMarkers) + " markers");
    }
    std::set<std::string> names;
    for (std::size_t i = 0; i < document.markers.size(); ++i) {
        const Marker& marker = document.markers[i];
        if (const auto why = NameError(marker.name); !why.empty()) {
            return Fail(error, "markers[" + std::to_string(i) + "]: name " + why);
        }
        if (!names.insert(marker.name).second) {
            return Fail(error, "markers[" + std::to_string(i) + "]: duplicate marker name");
        }
        if (marker.frame > document.duration_frames) {
            return Fail(error, "markers[" + std::to_string(i) + "]: frame is after duration_frames");
        }
    }
    error.clear();
    return true;
}

Json ToJson(const Document& document) {
    Json events = Json::array();
    for (const Event& event : document.events) {
        events.push_back(EventToJson(event));
    }
    Json markers = Json::array();
    for (const Marker& marker : document.markers) {
        markers.push_back(Json{{"name", marker.name}, {"frame", static_cast<std::int64_t>(marker.frame)}});
    }
    return Json{{"format", FormatName()},
                {"version", FormatVersion},
                {"name", document.name},
                {"game_id", document.game_id},
                {"player", document.player},
                {"duration_frames", static_cast<std::int64_t>(document.duration_frames)},
                {"bindings", Json{{"keyboard", document.keyboard_shortcut}, {"gamepad", document.gamepad_shortcut}}},
                {"parent", Json{{"name", document.parent_name}, {"marker", document.parent_marker}}},
                {"markers", std::move(markers)},
                {"events", std::move(events)}};
}

bool FromJson(const Json& object, Document& out, std::string& error) {
    std::string detail;
    const auto format = object.find("format");
    if (format == object.end() || !format->is_string() || *format != FormatName()) {
        return Fail(error, std::string{"not an "} + FormatName() + " file");
    }
    const auto version = object.find("version");
    if (version == object.end() || !version->is_number() || version->get<double>() != FormatVersion) {
        return Fail(error, "unsupported macro file version");
    }
    if (!KeysExactly(object,
                     {"format", "version", "name", "game_id", "player", "duration_frames", "bindings", "parent",
                      "markers", "events"},
                     detail)) {
        return Fail(error, detail);
    }
    Document parsed;
    std::int64_t number = 0;
    if (!ReadString(object.at("name"), parsed.name, detail)) {
        return Fail(error, "name " + detail);
    }
    if (!ReadString(object.at("game_id"), parsed.game_id, detail)) {
        return Fail(error, "game_id " + detail);
    }
    if (!ReadInteger(object.at("player"), 0, MaxPlayer, number, detail)) {
        return Fail(error, "player " + detail);
    }
    parsed.player = static_cast<int>(number);
    if (!ReadInteger(object.at("duration_frames"), 1, static_cast<std::int64_t>(MaxFrames), number, detail)) {
        return Fail(error, "duration_frames " + detail);
    }
    parsed.duration_frames = static_cast<std::uint64_t>(number);
    const Json& bindings = object.at("bindings");
    if (!ReadObject(bindings, {"keyboard", "gamepad"}, detail)) {
        return Fail(error, "bindings " + detail);
    }
    if (!ReadString(bindings.at("keyboard"), parsed.keyboard_shortcut, detail) ||
        !ReadString(bindings.at("gamepad"), parsed.gamepad_shortcut, detail)) {
        return Fail(error, "bindings " + detail);
    }
    const Json& parent = object.at("parent");
    if (!ReadObject(parent, {"name", "marker"}, detail)) {
        return Fail(error, "parent " + detail);
    }
    if (!ReadString(parent.at("name"), parsed.parent_name, detail) ||
        !ReadString(parent.at("marker"), parsed.parent_marker, detail)) {
        return Fail(error, "parent " + detail);
    }
    const Json& markers = object.at("markers");
    if (!markers.is_array()) {
        return Fail(error, "markers must be an array");
    }
    if (markers.size() > static_cast<std::size_t>(MaxMarkers)) {
        return Fail(error, "more than " + std::to_string(MaxMarkers) + " markers");
    }
    for (std::size_t i = 0; i < markers.size(); ++i) {
        Marker item;
        if (!ReadObject(markers[i], {"name", "frame"}, detail) || !ReadString(markers[i].at("name"), item.name, detail)) {
            return Fail(error, "markers[" + std::to_string(i) + "]: " + detail);
        }
        if (!ReadInteger(markers[i].at("frame"), 0, static_cast<std::int64_t>(MaxFrames), number, detail)) {
            return Fail(error, "markers[" + std::to_string(i) + "]: frame " + detail);
        }
        item.frame = static_cast<std::uint64_t>(number);
        parsed.markers.push_back(std::move(item));
    }
    const Json& events = object.at("events");
    if (!events.is_array()) {
        return Fail(error, "events must be an array");
    }
    if (events.size() > static_cast<std::size_t>(MaxEvents)) {
        return Fail(error, "more than " + std::to_string(MaxEvents) + " events");
    }
    parsed.events.resize(events.size());
    for (std::size_t i = 0; i < events.size(); ++i) {
        if (!ReadEvent(events[i], parsed.events[i], detail)) {
            return Fail(error, "events[" + std::to_string(i) + "]: " + detail);
        }
    }
    if (!Validate(parsed, error)) {
        return false;
    }
    out = std::move(parsed);
    error.clear();
    return true;
}

bool Load(const std::string& path, Document& out, std::string& error) {
    namespace fs = std::filesystem;
    std::error_code code;
    if (path.empty() || !fs::exists(path, code)) {
        return Fail(error, "The macro file does not exist.");
    }
    if (!fs::is_regular_file(path, code)) {
        return Fail(error, "The macro path is not a regular file.");
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return Fail(error, std::string{"Cannot open the macro file: "} + std::strerror(errno));
    }
    const auto limit = static_cast<std::size_t>(MaxFileBytes);
    // The file may grow after any size check: never read more than the limit plus one byte.
    std::string data(limit + 1, '\0');
    file.read(data.data(), static_cast<std::streamsize>(data.size()));
    if (file.bad()) {
        return Fail(error, "Cannot read the macro file.");
    }
    data.resize(static_cast<std::size_t>(file.gcount()));
    if (data.size() > limit) {
        return Fail(error, "The macro file is larger than " + std::to_string(MaxFileBytes / (1024 * 1024)) + " MiB.");
    }
    Json json = Json::parse(data, nullptr, false);
    data.clear();
    data.shrink_to_fit();
    if (json.is_discarded()) {
        return Fail(error, "The macro file is not valid JSON.");
    }
    if (!json.is_object()) {
        return Fail(error, "The macro file must contain a JSON object.");
    }
    return FromJson(json, out, error);
}

bool Save(const std::string& path, const Document& document, std::string& error, bool overwrite) {
    namespace fs = std::filesystem;
    if (!Validate(document, error)) {
        return false;
    }
    if (path.empty()) {
        return Fail(error, "No macro file path was given.");
    }
    const auto check_target = [&]() -> std::string {
        std::error_code code;
        const auto status = fs::symlink_status(path, code);
        if (fs::is_symlink(status)) {
            return "The destination is a symbolic link.";
        }
        if (fs::exists(status)) {
            if (!fs::is_regular_file(status)) {
                return "The destination is not a regular file.";
            }
            if (!overwrite) {
                return "The destination already exists.";
            }
        }
        return {};
    };
    if (const auto why = check_target(); !why.empty()) {
        return Fail(error, why);
    }
    std::string bytes = ToJson(document).dump(-1, ' ', false, Json::error_handler_t::replace);
    bytes.push_back('\n');
    if (bytes.size() > static_cast<std::size_t>(MaxFileBytes)) {
        return Fail(error, "The macro is larger than " + std::to_string(MaxFileBytes / (1024 * 1024)) +
                               " MiB once saved.");
    }
    const std::string temporary = path + ".saving";
    {
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        if (!file) {
            return Fail(error, "Cannot create the macro file.");
        }
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        file.flush();
        if (!file) {
            file.close();
            std::remove(temporary.c_str());
            return Fail(error, "Cannot write the macro file.");
        }
    }
    // The commit renames over the destination, so look again just before publishing.
    if (const auto why = check_target(); !why.empty()) {
        std::remove(temporary.c_str());
        return Fail(error, why);
    }
    if (std::rename(temporary.c_str(), path.c_str()) != 0) {
        std::remove(temporary.c_str());
        return Fail(error, "Cannot finish the macro file.");
    }
    error.clear();
    return true;
}

bool MakePrefix(const Document& source, const std::string& marker_name, const std::string& new_name, Document& out,
                std::string& error) {
    std::string detail;
    if (!Validate(source, detail)) {
        return Fail(error, "The source macro is invalid: " + detail);
    }
    if (const auto why = NameError(new_name); !why.empty()) {
        return Fail(error, "The new macro name " + why);
    }
    if (new_name == source.name) {
        return Fail(error, "The new macro needs a name different from its parent.");
    }
    const auto marker = std::ranges::find(source.markers, marker_name, &Marker::name);
    if (marker == source.markers.end()) {
        return Fail(error, "The source macro has no marker named \"" + marker_name + "\".");
    }
    const std::uint64_t cut = marker->frame;
    Document prefix;
    prefix.name = new_name;
    prefix.game_id = source.game_id;
    prefix.player = source.player;
    prefix.duration_frames = cut;
    prefix.parent_name = source.name;
    prefix.parent_marker = marker->name;
    const auto end = std::ranges::lower_bound(source.events, cut, {}, &Event::frame);
    prefix.events.assign(source.events.begin(), end);
    std::ranges::copy_if(source.markers, std::back_inserter(prefix.markers),
                         [cut](const Marker& m) { return m.frame <= cut; });
    out = std::move(prefix);
    error.clear();
    return true;
}

const Sample& SampleAt(const Document& document, std::uint64_t frame) {
    static const Sample neutral{};
    const auto after = std::ranges::upper_bound(document.events, frame, {}, &Event::frame);
    if (after == document.events.begin()) {
        return neutral;
    }
    return std::prev(after)->sample;
}

} // namespace Control::Macro
