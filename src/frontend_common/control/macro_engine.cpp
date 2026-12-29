// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Port of the engine half of src/yuzu/macro_recorder.cpp (same states, gates, codes and English texts). The Qt UI
// half (cue indicator, keyboard and gamepad shortcuts, macro.bind, macro.shortcuts) stays with the desktop.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <system_error>
#include <tuple>

#include "frontend_common/control/macro_engine.h"
#include "hid_core/frontend/emulated_controller.h"
#include "input_common/drivers/tas_input.h"
#include "input_common/drivers/virtual_gamepad.h"
#include "input_common/main.h"

import common.types;

namespace Control::Macro {

namespace {
namespace fs = std::filesystem;

constexpr int CountdownMaxMs = 120000;
// Bound capture and JSON-save memory even when noisy motion changes every frame.
constexpr std::size_t RecordingEventLimit = 60000;
constexpr const char* Suffix = ".edenmacro.json";
constexpr const char* SettingsFile = "marker_shortcuts.json";

bool OnlyKeys(const Json& params, std::initializer_list<const char*> allowed, std::string& error) {
    for (const auto& item : params.items()) {
        if (std::none_of(allowed.begin(), allowed.end(), [&](const char* key) { return item.key() == key; })) {
            error = "Unknown parameter \"" + item.key() + "\".";
            return false;
        }
    }
    return true;
}

bool TakeString(const Json& params, const char* key, bool required, std::string& out, std::string& error) {
    const auto it = params.find(key);
    if (it == params.end()) {
        if (required) {
            error = std::string{key} + " is required.";
            return false;
        }
        return true;
    }
    if (!it->is_string()) {
        error = std::string{key} + " must be a string.";
        return false;
    }
    out = it->get<std::string>();
    return true;
}

bool TakeInt(const Json& params, const char* key, int low, int high, bool required, int fallback, int& out,
             std::string& error) {
    const auto it = params.find(key);
    if (it == params.end()) {
        if (required) {
            error = std::string{key} + " is required.";
            return false;
        }
        out = fallback;
        return true;
    }
    if (!it->is_number()) {
        error = std::string{key} + " must be an integer.";
        return false;
    }
    const double number = it->get<double>();
    if (!std::isfinite(number) || std::trunc(number) != number) {
        error = std::string{key} + " must be an integer.";
        return false;
    }
    if (number < low || number > high) {
        error = std::string{key} + " is out of range.";
        return false;
    }
    out = static_cast<int>(number);
    return true;
}

bool CodecText(const std::string& text, int max_chars, std::string& error) {
    const int count = CodePoints(text);
    if (count < 0) {
        error = "The text contains control characters or invalid UTF-16.";
        return false;
    }
    if (count > max_chars) {
        error = "The text is longer than " + std::to_string(max_chars) + " characters.";
        return false;
    }
    return true;
}

bool CodecName(const std::string& name, std::string& error) {
    if (name.empty()) {
        error = "The name must not be empty.";
        return false;
    }
    if (!Trimmed(name)) {
        error = "The name must not start or end with whitespace.";
        return false;
    }
    return CodecText(name, MaxNameChars, error);
}

bool FileName(const std::string& name, std::string& error) {
    if (!CodecName(name, error)) {
        return false;
    }
    if (name.find_first_of("/\\:*?\"<>|") != std::string::npos) {
        error = "The macro name contains a character that cannot be used in a file name.";
        return false;
    }
    std::string stem = name.substr(0, name.find('.'));
    std::transform(stem.begin(), stem.end(), stem.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    static const char* reserved[] = {"CON",  "PRN",  "AUX",  "NUL",  "COM1", "COM2", "COM3", "COM4",
                                     "COM5", "COM6", "COM7", "COM8", "COM9", "LPT1", "LPT2", "LPT3",
                                     "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    if (name == "." || name == ".." ||
        std::any_of(std::begin(reserved), std::end(reserved), [&](const char* word) { return stem == word; })) {
        error = "The macro name is reserved by the file system.";
        return false;
    }
    return true;
}

float Clamp(float value, float low, float high) {
    if (!std::isfinite(value)) {
        return 0.F;
    }
    return std::min(high, std::max(low, value));
}

bool Absolute(const std::string& path) {
    return fs::path(path).is_absolute();
}

std::string Lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}
} // namespace

Engine::Engine(InputCommon::InputSubsystem& input_, Platform platform_)
    : input{input_}, platform{std::move(platform_)} {
    std::error_code code;
    fs::create_directories(platform.directory, code);
    if (code || !fs::is_directory(platform.directory, code)) {
        directory_error = "Cannot create the input_macros directory.";
    }
}

Engine::~Engine() {
    std::scoped_lock command{command_mutex};
    shutting_down = true;
    bool flush = false;
    {
        std::scoped_lock lock{mutex};
        flush = save_pending || state == "recording";
        can_advance.store(false, std::memory_order_release);
        if (!flush) {
            if (injected) {
                Neutral();
            }
            ReleaseExclusive();
        }
    }
    if (flush) {
        Finish();
    }
}

Json Engine::Handle(const std::string& method, const Json& params) {
    std::scoped_lock command{command_mutex};
    command_code = "invalid_params";
    std::string error;
    const auto failed = [&](const char* fallback) {
        return Error(command_code.empty() ? std::string{fallback} : command_code, error);
    };
    if (method == "macro.list") {
        if (!params.empty()) {
            return Error(command_code, "macro.list takes no parameters.");
        }
        return Success(List());
    }
    if (method == "macro.inspect") {
        if (!OnlyKeys(params, {"path", "name"}, error)) {
            return Error(command_code, error);
        }
        Document doc;
        std::string file;
        if (!ReadDocument(params, doc, file, error)) {
            return failed("invalid_params");
        }
        Json object = ToJson(doc);
        object["path"] = file;
        object["keyboard_shortcut"] = doc.keyboard_shortcut;
        object["gamepad_shortcut"] = doc.gamepad_shortcut;
        return Success(std::move(object));
    }
    if (method == "macro.record" || method == "macro.record_from") {
        if (!StartRecord(params, method == "macro.record_from", error)) {
            return failed("invalid_params");
        }
        return Success(Status());
    }
    if (method == "macro.play") {
        if (!Play(params, error)) {
            return failed("invalid_params");
        }
        return Success(Status());
    }
    if (method == "macro.stop") {
        if (!params.empty()) {
            return Error(command_code, "macro.stop takes no parameters.");
        }
        StopCommand();
        return Success(Status());
    }
    if (method == "macro.marker") {
        if (!OnlyKeys(params, {"name"}, error)) {
            return Error(command_code, error);
        }
        std::string requested;
        if (!TakeString(params, "name", false, requested, error)) {
            return Error(command_code, error);
        }
        {
            std::scoped_lock lock{mutex};
            if (state != "recording") {
                return Error("not_recording", "Markers can be added while recording.");
            }
        }
        if (!AddMarker(requested, error)) {
            return Error("invalid_params", error);
        }
        Json status = Status();
        {
            std::scoped_lock lock{mutex};
            if (!document.markers.empty()) {
                const Marker& marker = document.markers.back();
                status["marker"] = Json{{"name", marker.name}, {"frame", static_cast<std::int64_t>(marker.frame)}};
            }
        }
        return Success(std::move(status));
    }
    if (method == "macro.status") {
        if (!params.empty()) {
            return Error(command_code, "macro.status takes no parameters.");
        }
        return Success(Status());
    }
    return Error("unknown_method", "Unknown macro method.");
}

Json Engine::Status() {
    std::scoped_lock lock{mutex};
    return StatusLocked();
}

Json Engine::StatusLocked() const {
    std::string ignored;
    const bool paused = LiveLocked() && !platform.gate(player, ignored);
    return Json{{"state", state},
                {"cue", Cue()},
                {"name", document.name},
                {"path", path},
                {"player", player},
                {"frame", static_cast<std::int64_t>(frame)},
                {"duration_frames", static_cast<std::int64_t>(document.duration_frames)},
                {"countdown_remaining", CountdownRemaining()},
                {"paused", paused},
                {"error", failure}};
}

bool Engine::LiveLocked() const {
    return state == "countdown" || state == "recording" || state == "playing" || state == "branch_playing";
}

bool Engine::IsActive() const {
    std::scoped_lock lock{mutex};
    return LiveLocked();
}

bool Engine::OwnsInput() const {
    std::scoped_lock lock{mutex};
    return state == "playing" || state == "branch_playing";
}

void Engine::Stop() {
    std::scoped_lock command{command_mutex};
    StopCommand();
}

void Engine::StopCommand() {
    bool flush = false;
    {
        std::scoped_lock lock{mutex};
        flush = save_pending || state == "recording";
    }
    if (flush) {
        Finish();
    } else {
        Cancel();
    }
}

void Engine::AdvanceFrame() {
    if (!can_advance.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lock{mutex};
    if (!can_advance.load(std::memory_order_relaxed)) {
        return;
    }
    if (state == "recording") {
        RecordOne();
    } else if (state == "playing" || state == "branch_playing") {
        PlayOne();
    }
}

std::string Engine::Resolve(const Json& params, std::string& error) const {
    command_code = "invalid_params";
    const bool has_path = params.contains("path");
    const bool has_name = params.contains("name");
    if (has_path == has_name) {
        error = "Provide either path or name.";
        return {};
    }
    std::string requested;
    if (has_path) {
        if (!params.at("path").is_string()) {
            error = "path must be a string.";
            return {};
        }
        requested = params.at("path").get<std::string>();
        if (!Absolute(requested)) {
            error = "path must be absolute.";
            return {};
        }
        if (!platform.path_allowed(requested)) {
            error = "path must be under the app's files directory.";
            return {};
        }
    } else {
        if (!params.at("name").is_string()) {
            error = "name must be a string.";
            return {};
        }
        const auto name = params.at("name").get<std::string>();
        if (!CodecName(name, error)) {
            return {};
        }
        if (!directory_error.empty()) {
            command_code = "io_error";
            error = directory_error;
            return {};
        }
        for (const auto& candidate : LibraryFiles()) {
            Document doc;
            std::string ignored;
            if (Load(candidate, doc, ignored) && doc.name == name) {
                if (!requested.empty()) {
                    error = "More than one macro has that name; use its path.";
                    return {};
                }
                requested = candidate;
            }
        }
        if (requested.empty()) {
            command_code = "not_found";
            error = "The named macro was not found.";
            return {};
        }
    }
    std::error_code code;
    const auto status = fs::symlink_status(requested, code);
    if (!fs::exists(status)) {
        command_code = "not_found";
        error = "The macro file was not found.";
        return {};
    }
    if (fs::is_symlink(status)) {
        command_code = "invalid_file";
        error = "The macro path is a symbolic link.";
        return {};
    }
    if (!fs::is_regular_file(status)) {
        command_code = "invalid_file";
        error = "The macro path is not a file.";
        return {};
    }
    const auto canonical = fs::canonical(requested, code);
    if (code) {
        command_code = "io_error";
        error = "The macro path could not be resolved.";
        return {};
    }
    command_code.clear();
    return canonical.string();
}

std::string Engine::OutputPath(const std::string& name, const std::string& requested, std::string& error) const {
    command_code = "invalid_params";
    for (const auto& existing : LibraryFiles()) {
        Document doc;
        std::string ignored;
        if (Load(existing, doc, ignored) && doc.name == name) {
            command_code = "already_exists";
            error = "A macro with that name already exists.";
            return {};
        }
    }
    std::error_code code;
    const auto settings = fs::absolute(fs::path(platform.directory) / SettingsFile, code).lexically_normal();
    if (!requested.empty()) {
        if (!Absolute(requested)) {
            error = "The output path must be absolute.";
            return {};
        }
        if (!platform.path_allowed(requested)) {
            error = "The output path must be under the app's files directory.";
            return {};
        }
        const auto target = fs::path(requested).lexically_normal();
        if (target == settings) {
            error = "That path is the marker shortcut settings file.";
            return {};
        }
        const auto status = fs::symlink_status(target, code);
        if (fs::exists(status)) {
            if (fs::is_symlink(status) || !fs::is_regular_file(status)) {
                error = "The output path is a symbolic link or not a regular file.";
                return {};
            }
            command_code = "already_exists";
            error = "A file already exists at the output path.";
            return {};
        }
        if (!fs::is_directory(target.parent_path(), code)) {
            command_code = "io_error";
            error = "The output directory does not exist.";
            return {};
        }
        command_code.clear();
        return target.string();
    }
    if (!directory_error.empty()) {
        command_code = "io_error";
        error = directory_error;
        return {};
    }
    std::string file = (fs::path(platform.directory) / name).string();
    if (!file.ends_with(Suffix)) {
        file += Suffix;
    }
    const auto status = fs::symlink_status(file, code);
    if (fs::exists(status)) {
        if (fs::is_symlink(status) || !fs::is_regular_file(status)) {
            error = "The macro path is a symbolic link or not a regular file.";
            return {};
        }
        command_code = "already_exists";
        error = "A macro with that name already exists.";
        return {};
    }
    command_code.clear();
    return fs::absolute(file, code).lexically_normal().string();
}

bool Engine::ReadDocument(const Json& params, Document& doc, std::string& file, std::string& error) const {
    file = Resolve(params, error);
    if (file.empty()) {
        return false;
    }
    if (!Load(file, doc, error)) {
        command_code = "invalid_file";
        return false;
    }
    return true;
}

std::vector<std::string> Engine::LibraryFiles() const {
    std::vector<std::string> files;
    std::error_code code;
    for (fs::directory_iterator it(platform.directory, code), end; !code && it != end; it.increment(code)) {
        const auto& entry = *it;
        const auto name = entry.path().filename().string();
        if (!name.ends_with(Suffix) || entry.is_symlink(code) || !entry.is_regular_file(code)) {
            continue;
        }
        const auto canonical = fs::canonical(entry.path(), code);
        if (!code) {
            files.push_back(canonical.string());
        }
    }
    std::sort(files.begin(), files.end());
    for (const auto& file : platform.linked_files) {
        if (std::find(files.begin(), files.end(), file) == files.end()) {
            files.push_back(file);
        }
    }
    return files;
}

bool Engine::RememberPath(const std::string& file, std::string& error) {
    std::error_code code;
    const auto library = fs::canonical(platform.directory, code);
    const fs::path stored{file};
    if ((!code && stored.parent_path() == library && file.ends_with(Suffix)) ||
        std::find(platform.linked_files.begin(), platform.linked_files.end(), file) != platform.linked_files.end()) {
        return true;
    }
    if (platform.linked_files.size() >= 256) {
        error = "The external macro library is limited to 256 files.";
        return false;
    }
    platform.linked_files.push_back(file);
    platform.linked_files_changed(platform.linked_files, error);
    if (!error.empty()) {
        platform.linked_files.pop_back();
        return false;
    }
    return true;
}

Json Engine::List() const {
    Json macros = Json::array();
    Json errors = Json::array();
    if (!directory_error.empty()) {
        errors.push_back(directory_error);
    } else {
        for (const auto& file : LibraryFiles()) {
            std::error_code code;
            if (fs::is_symlink(fs::symlink_status(file, code))) {
                continue;
            }
            Document doc;
            std::string load_error;
            if (!Load(file, doc, load_error)) {
                errors.push_back(file + ": " + load_error);
                continue;
            }
            Json markers = Json::array();
            for (const Marker& marker : doc.markers) {
                markers.push_back(Json{{"name", marker.name}, {"frame", static_cast<std::int64_t>(marker.frame)}});
            }
            macros.push_back(Json{{"name", doc.name},
                                  {"path", file},
                                  {"game_id", doc.game_id},
                                  {"player", doc.player},
                                  {"duration_frames", static_cast<std::int64_t>(doc.duration_frames)},
                                  {"markers", std::move(markers)},
                                  {"keyboard_shortcut", doc.keyboard_shortcut},
                                  {"gamepad_shortcut", doc.gamepad_shortcut}});
        }
    }
    return Json{{"directory", platform.directory}, {"macros", std::move(macros)}, {"errors", std::move(errors)}};
}

std::string Engine::CurrentGameId() const {
    const std::uint64_t id = platform.program_id();
    if (id == 0) {
        return {};
    }
    char text[17];
    std::snprintf(text, sizeof(text), "%016llX", static_cast<unsigned long long>(id));
    return text;
}

bool Engine::StartRecord(const Json& params, bool branch, std::string& error) {
    command_code = "invalid_params";
    if (branch) {
        if (!OnlyKeys(params, {"path", "name", "marker", "new_name", "output_path", "player", "countdown_ms"},
                      error)) {
            return false;
        }
    } else if (!OnlyKeys(params, {"name", "player", "countdown_ms", "path"}, error)) {
        return false;
    }
    if (IsActive()) {
        command_code = "busy";
        error = "A macro is already running.";
        return false;
    }
    Document next;
    std::string output;
    std::string marker_name;
    bool branch_take = false;
    int next_player = 0;
    int delay = 3000;
    if (branch) {
        Document loaded;
        std::string source_path;
        if (!ReadDocument(params, loaded, source_path, error) || source_path.empty()) {
            return false;
        }
        if (!loaded.game_id.empty() && Lower(loaded.game_id) != Lower(CurrentGameId())) {
            error = "This macro belongs to a different game.";
            return false;
        }
        if (!TakeString(params, "marker", true, marker_name, error) || !CodecName(marker_name, error)) {
            command_code = "invalid_params";
            return false;
        }
        std::string new_name;
        if (!TakeString(params, "new_name", true, new_name, error) || !FileName(new_name, error)) {
            command_code = "invalid_params";
            return false;
        }
        if (!TakeInt(params, "player", 0, MaxPlayer, false, loaded.player, next_player, error) ||
            !TakeInt(params, "countdown_ms", 0, CountdownMaxMs, false, 3000, delay, error)) {
            command_code = "invalid_params";
            return false;
        }
        if (!MakePrefix(loaded, marker_name, new_name, next, error)) {
            command_code = error.find("no marker") != std::string::npos ? "not_found" : "invalid_params";
            return false;
        }
        if (next.events.size() >= RecordingEventLimit || next.duration_frames >= MaxFrames) {
            error = "This prefix reaches the recording memory limit; choose an earlier marker.";
            return false;
        }
        next.player = next_player;
        std::string requested;
        if (!TakeString(params, "output_path", false, requested, error)) {
            command_code = "invalid_params";
            return false;
        }
        output = OutputPath(new_name, requested, error);
        if (output.empty()) {
            return false;
        }
        branch_take = true;
    } else {
        std::string name;
        if (!TakeString(params, "name", true, name, error) || !FileName(name, error)) {
            return false;
        }
        if (!TakeInt(params, "player", 0, MaxPlayer, false, 0, next_player, error) ||
            !TakeInt(params, "countdown_ms", 0, CountdownMaxMs, false, 3000, delay, error)) {
            return false;
        }
        std::string requested;
        if (!TakeString(params, "path", false, requested, error)) {
            return false;
        }
        output = OutputPath(name, requested, error);
        if (output.empty()) {
            return false;
        }
        next.name = name;
        next.game_id = CurrentGameId();
        next.player = next_player;
    }
    if (auto* tas = input.GetTas(); tas && std::get<0>(tas->GetStatus()) != InputCommon::TasInput::TasState::Stopped) {
        command_code = "busy";
        error = "TAS is running.";
        return false;
    }
    if (!platform.gate(next_player, error)) {
        command_code = "not_ready";
        return false;
    }
    auto* controller = platform.controller_at(next_player);
    if (!controller || !controller->InputDevicesLoaded()) {
        command_code = "not_ready";
        error = "Controller input is not loaded.";
        return false;
    }
    if (!controller->IsConnected()) {
        command_code = "not_ready";
        error = "The selected controller is not connected.";
        return false;
    }
    {
        std::scoped_lock lock{mutex};
        if (LiveLocked()) {
            command_code = "busy";
            error = "A macro is already running.";
            return false;
        }
        document = std::move(next);
        path = output;
        player = next_player;
        frame = 0;
        prefix_frames = branch_take ? document.duration_frames : 0;
        branch_pending = branch_take;
        branch_marker = marker_name;
        failure.clear();
        save_pending = false;
        injected = false;
        countdown_ms = delay;
        countdown_spent = 0;
        countdown.reset();
        state = "countdown";
        can_advance.store(false, std::memory_order_release);
    }
    if (delay == 0) {
        BeginAfterCountdown();
    }
    command_code.clear();
    return true;
}

bool Engine::Play(const Json& params, std::string& error) {
    command_code = "invalid_params";
    if (!OnlyKeys(params, {"path", "name", "player"}, error)) {
        return false;
    }
    if (IsActive()) {
        command_code = "busy";
        error = "A macro is already running.";
        return false;
    }
    Document loaded;
    std::string file;
    if (!ReadDocument(params, loaded, file, error)) {
        return false;
    }
    if (!loaded.game_id.empty() && Lower(loaded.game_id) != Lower(CurrentGameId())) {
        error = "This macro belongs to a different game.";
        return false;
    }
    int next_player = loaded.player;
    if (!TakeInt(params, "player", 0, MaxPlayer, false, loaded.player, next_player, error)) {
        command_code = "invalid_params";
        return false;
    }
    loaded.player = next_player;
    if (auto* tas = input.GetTas(); tas && std::get<0>(tas->GetStatus()) != InputCommon::TasInput::TasState::Stopped) {
        command_code = "busy";
        error = "TAS is running.";
        return false;
    }
    if (!platform.gate(next_player, error)) {
        command_code = "not_ready";
        return false;
    }
    auto* controller = platform.controller_at(next_player);
    if (!controller || !controller->InputDevicesLoaded()) {
        command_code = "not_ready";
        error = "Controller input is not loaded.";
        return false;
    }
    if (!controller->IsConnected()) {
        command_code = "not_ready";
        error = "The selected controller is not connected.";
        return false;
    }
    if (input.GetVirtualGamepad() == nullptr) {
        command_code = "not_ready";
        error = "The virtual gamepad is not available.";
        return false;
    }
    platform.playback_starting(next_player);
    {
        std::scoped_lock lock{mutex};
        if (LiveLocked()) {
            command_code = "busy";
            error = "A macro is already running.";
            return false;
        }
        document = std::move(loaded);
        path = file;
        player = next_player;
        frame = 0;
        prefix_frames = 0;
        branch_pending = false;
        branch_marker.clear();
        failure.clear();
        save_pending = false;
        countdown.reset();
        countdown_spent = 0;
        if (auto* exclusive_controller = platform.controller_at(player)) {
            exclusive_controller->SetPlaybackExclusive(true);
        }
        exclusive = true;
        Neutral();
        state = "playing";
        std::string ignored;
        can_advance.store(platform.gate(player, ignored), std::memory_order_release);
    }
    command_code.clear();
    return true;
}

bool Engine::AddMarker(const std::string& requested, std::string& error) {
    std::scoped_lock lock{mutex};
    if (state != "recording") {
        error = "Markers can be added while recording.";
        return false;
    }
    std::string name = requested;
    const auto used = [this](const std::string& candidate) {
        return std::any_of(document.markers.begin(), document.markers.end(),
                           [&candidate](const Marker& marker) { return marker.name == candidate; });
    };
    if (name.empty()) {
        for (int number = 1; number <= MaxMarkers + 1; ++number) {
            name = "Marker" + std::to_string(number);
            if (!used(name)) {
                break;
            }
        }
    }
    if (!CodecName(name, error)) {
        return false;
    }
    if (used(name)) {
        error = "That marker name already exists.";
        return false;
    }
    if (document.markers.size() >= static_cast<std::size_t>(MaxMarkers)) {
        error = "The macro already has 1024 markers.";
        return false;
    }
    document.markers.push_back(Marker{name, frame});
    return true;
}

void Engine::Tick() {
    std::scoped_lock command{command_mutex};
    bool begin = false;
    bool flush = false;
    int refresh_player = -1;
    {
        std::scoped_lock lock{mutex};
        std::string ignored;
        const bool gate = platform.gate(player, ignored);
        if (state == "countdown") {
            const auto now = Clock::now();
            if (!gate) {
                if (countdown) {
                    countdown_spent +=
                        std::chrono::duration_cast<std::chrono::milliseconds>(now - *countdown).count();
                    countdown.reset();
                }
            } else {
                if (!countdown) {
                    countdown = now;
                }
                const auto running =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - *countdown).count();
                if (countdown_spent + running >= countdown_ms) {
                    begin = true;
                }
            }
        }
        const bool advancing = state == "recording" || state == "playing" || state == "branch_playing";
        if (!save_pending) {
            can_advance.store(advancing && gate, std::memory_order_release);
        }
        flush = save_pending;
        if (refresh_user_pending) {
            refresh_user_pending = false;
            refresh_player = player;
        }
    }
    if (refresh_player >= 0) {
        if (auto* controller = platform.controller_at(refresh_player)) {
            controller->RefreshUserInput();
        }
    }
    if (begin) {
        BeginAfterCountdown();
    }
    if (flush) {
        Finish();
    }
}

void Engine::Finish() {
    Document copy;
    std::string file;
    std::string prior_failure;
    bool write = false;
    {
        std::scoped_lock lock{mutex};
        if (!save_pending && state != "recording") {
            return;
        }
        can_advance.store(false, std::memory_order_release);
        if (injected) {
            Neutral();
        }
        ReleaseExclusive();
        countdown.reset();
        countdown_spent = 0;
        save_pending = false;
        prior_failure = failure;
        if (document.events.empty() || document.duration_frames < 1) {
            state = "error";
            failure = "No frames were captured.";
            branch_pending = false;
        } else {
            copy = document;
            file = path;
            write = true;
            state = "finished";
            failure.clear();
            branch_pending = false;
        }
    }
    if (write) {
        std::string save_error;
        std::error_code code;
        if (!Save(file, copy, save_error, false)) {
            std::scoped_lock lock{mutex};
            state = "error";
            failure = save_error;
        } else if (!RememberPath(fs::canonical(file, code).string(), save_error)) {
            std::scoped_lock lock{mutex};
            state = "error";
            failure = "Macro saved, but library registration failed: " + save_error;
        } else if (!prior_failure.empty()) {
            std::scoped_lock lock{mutex};
            state = "error";
            failure = prior_failure;
        }
    }
}

void Engine::Cancel() {
    std::scoped_lock lock{mutex};
    if (state != "countdown" && state != "playing" && state != "branch_playing") {
        return;
    }
    can_advance.store(false, std::memory_order_release);
    if (injected) {
        Neutral();
    }
    ReleaseExclusive();
    state = "idle";
    failure.clear();
    branch_pending = false;
    save_pending = false;
    countdown.reset();
    countdown_spent = 0;
}

void Engine::BeginAfterCountdown() {
    bool branch = false;
    {
        std::scoped_lock lock{mutex};
        if (state != "countdown") {
            return;
        }
        branch = branch_pending;
    }
    if (branch) {
        platform.playback_starting(player);
    }
    std::scoped_lock lock{mutex};
    if (state != "countdown") {
        return;
    }
    countdown.reset();
    countdown_spent = 0;
    frame = 0;
    failure.clear();
    if (branch_pending) {
        prefix_frames = document.duration_frames;
        if (auto* controller = platform.controller_at(player)) {
            controller->SetPlaybackExclusive(true);
        }
        exclusive = true;
        Neutral();
        state = "branch_playing";
    } else {
        prefix_frames = 0;
        state = "recording";
    }
    std::string ignored;
    can_advance.store(platform.gate(player, ignored), std::memory_order_release);
}

void Engine::Neutral() {
    auto* pad = input.GetVirtualGamepad();
    injected = false;
    if (pad == nullptr || player < 0 || player > MaxPlayer) {
        return;
    }
    const auto port = static_cast<std::size_t>(player);
    for (int button = 0; button < ButtonCount; ++button) {
        pad->SetButtonState(port, button, false);
    }
    pad->SetStickPosition(port, 0, 0.F, 0.F);
    pad->SetStickPosition(port, 1, 0.F, 0.F);
    pad->SetTriggerAxis(port, 0, 0.F);
    pad->SetTriggerAxis(port, 1, 0.F);
    for (int sensor = 0; sensor < 2; ++sensor) {
        pad->SetMotionSensor(port, sensor, 10000, 0.F, 0.F, 0.F, 0.F, 0.F, -1.F);
    }
}

void Engine::ReleaseExclusive() {
    if (!exclusive) {
        return;
    }
    if (auto* controller = platform.controller_at(player)) {
        controller->SetPlaybackExclusive(false);
    }
    exclusive = false;
}

void Engine::RecordOne() {
    auto* controller = platform.controller_at(player);
    if (!controller || !controller->InputDevicesLoaded()) {
        can_advance.store(false, std::memory_order_release);
        if (!document.events.empty() && document.duration_frames >= 1) {
            save_pending = true;
            failure = "Controller input is not loaded.";
        } else {
            state = "error";
            failure = "Controller input is not loaded.";
            if (injected) {
                Neutral();
            }
            ReleaseExclusive();
        }
        return;
    }
    if (save_pending || frame >= MaxFrames || document.events.size() >= RecordingEventLimit) {
        save_pending = true;
        can_advance.store(false, std::memory_order_release);
        return;
    }
    const Sample sample = Capture(player);
    if (document.events.empty() || sample != document.events.back().sample) {
        document.events.push_back(Event{frame, sample});
    }
    ++frame;
    document.duration_frames = frame;
    if (frame >= MaxFrames || document.events.size() >= RecordingEventLimit) {
        save_pending = true;
        can_advance.store(false, std::memory_order_release);
    }
}

void Engine::PlayOne() {
    auto* controller = platform.controller_at(player);
    if (input.GetVirtualGamepad() == nullptr || controller == nullptr || !controller->InputDevicesLoaded()) {
        if (injected) {
            Neutral();
        }
        ReleaseExclusive();
        can_advance.store(false, std::memory_order_release);
        state = "error";
        failure = input.GetVirtualGamepad() == nullptr ? "The virtual gamepad is not available."
                                                       : "Controller input is not loaded.";
        return;
    }
    if (state == "branch_playing" && frame >= prefix_frames) {
        Neutral();
        ReleaseExclusive();
        state = "recording";
        refresh_user_pending = true;
        RecordOne();
        return;
    }
    if (frame >= document.duration_frames) {
        if (injected) {
            Neutral();
        }
        ReleaseExclusive();
        can_advance.store(false, std::memory_order_release);
        state = "finished";
        failure.clear();
        return;
    }
    if (!Apply(SampleAt(document, frame))) {
        ReleaseExclusive();
        can_advance.store(false, std::memory_order_release);
        state = "error";
        failure = "The virtual gamepad is not available.";
        return;
    }
    ++frame;
}

Sample Engine::Capture(int index) const {
    Sample sample;
    auto* controller = platform.controller_at(index);
    if (!controller || !controller->InputDevicesLoaded()) {
        return sample;
    }
    const Core::HID::MappedInputSnapshot snapshot = controller->MappedSnapshot(true);
    const int buttons = std::min(ButtonCount, static_cast<int>(snapshot.buttons.size()));
    for (int button = 0; button < buttons; ++button) {
        if (snapshot.buttons[static_cast<std::size_t>(button)].value) {
            sample.buttons |= std::uint32_t{1} << button;
        }
    }
    if (snapshot.sticks.size() >= 2) {
        sample.sticks = {Clamp(snapshot.sticks[0].x.value, -1.F, 1.F), Clamp(snapshot.sticks[0].y.value, -1.F, 1.F),
                         Clamp(snapshot.sticks[1].x.value, -1.F, 1.F), Clamp(snapshot.sticks[1].y.value, -1.F, 1.F)};
    }
    if (snapshot.triggers.size() >= 2) {
        sample.triggers = {Clamp(snapshot.triggers[0].analog.value, 0.F, 1.F),
                           Clamp(snapshot.triggers[1].analog.value, 0.F, 1.F)};
    }
    for (std::size_t sensor = 0; sensor < sample.motion.size() && sensor < snapshot.motion.size(); ++sensor) {
        const auto& motion = snapshot.motion[sensor];
        const u64 delta = motion.delta_timestamp;
        sample.motion[sensor].delta_us =
            delta >= static_cast<u64>(MinMotionDeltaUs) && delta <= static_cast<u64>(MaxMotionDeltaUs)
                ? static_cast<std::int64_t>(delta)
                : sample.motion[sensor].delta_us;
        sample.motion[sensor].gyro = {Clamp(motion.gyro.x.value, -100.F, 100.F),
                                      Clamp(motion.gyro.y.value, -100.F, 100.F),
                                      Clamp(motion.gyro.z.value, -100.F, 100.F)};
        sample.motion[sensor].accel = {Clamp(motion.accel.x.value, -100.F, 100.F),
                                       Clamp(motion.accel.y.value, -100.F, 100.F),
                                       Clamp(motion.accel.z.value, -100.F, 100.F)};
    }
    return sample;
}

bool Engine::Apply(const Sample& sample) {
    auto* pad = input.GetVirtualGamepad();
    if (pad == nullptr || player < 0 || player > MaxPlayer) {
        return false;
    }
    const auto port = static_cast<std::size_t>(player);
    for (int button = 0; button < ButtonCount; ++button) {
        pad->SetButtonState(port, button, (sample.buttons & (std::uint32_t{1} << button)) != 0);
    }
    pad->SetStickPosition(port, 0, sample.sticks[0], sample.sticks[1]);
    pad->SetStickPosition(port, 1, sample.sticks[2], sample.sticks[3]);
    pad->SetTriggerAxis(port, 0, sample.triggers[0]);
    pad->SetTriggerAxis(port, 1, sample.triggers[1]);
    for (int sensor = 0; sensor < 2; ++sensor) {
        const Motion& motion = sample.motion[static_cast<std::size_t>(sensor)];
        pad->SetMotionSensor(port, sensor, static_cast<u64>(motion.delta_us), motion.gyro[0], motion.gyro[1],
                             motion.gyro[2], motion.accel[0], motion.accel[1], motion.accel[2]);
    }
    injected = true;
    return true;
}

std::int64_t Engine::CountdownRemaining() const {
    if (state != "countdown") {
        return 0;
    }
    const std::int64_t running =
        countdown ? std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - *countdown).count() : 0;
    const std::int64_t used = countdown_spent + running;
    return used >= countdown_ms ? 0 : static_cast<std::int64_t>(countdown_ms) - used;
}

std::string Engine::Cue() const {
    if (state == "countdown") {
        return "countdown";
    }
    if (state == "recording") {
        return "red";
    }
    if (state == "playing" || state == "branch_playing") {
        return "blue";
    }
    return "none";
}

} // namespace Control::Macro
