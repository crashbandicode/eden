// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "frontend_common/control/macro_file.h"

namespace Core::HID {
class EmulatedController;
}
namespace InputCommon {
class InputSubsystem;
}

namespace Control::Macro {

/// The input macro engine (macro.record/marker/record_from/stop/play/status/list/inspect): the desktop's
/// MacroRecorder (src/yuzu/macro_recorder.cpp) without its Qt UI (indicator, keyboard shortcuts, bindings), one
/// implementation for every frontend. Recording samples the player's mapped controller state once per presented
/// frame; playback applies one sample per presented frame through the virtual gamepad, exclusively.
///
/// Threads: Handle, Tick and Stop may come from any thread (they serialize on one command lock, the desktop's GUI
/// thread role). AdvanceFrame comes from the presenting thread and only takes the timeline lock.
class Engine {
public:
    struct Platform {
        std::string directory;  ///< The macro library (created if missing).
        /// Game running, loaded, not paused, no modal, controller not configuring; else false and a fixed text.
        std::function<bool(int player, std::string& error)> gate;
        std::function<Core::HID::EmulatedController*(int player)> controller_at;
        std::function<std::uint64_t()> program_id; ///< 0 without a game.
        /// Before playback takes a player (the desktop resets that player's control-socket leases).
        std::function<void(int player)> playback_starting = [](int) {};
        /// Whether a caller-given absolute file path may be read or written (Android: the app's own files only).
        std::function<bool(const std::string& path)> path_allowed = [](const std::string&) { return true; };
        /// The linked (outside the directory) library files changed; persist them if the frontend keeps them.
        std::function<void(const std::vector<std::string>& files, std::string& error)> linked_files_changed =
            [](const std::vector<std::string>&, std::string&) {};
        std::vector<std::string> linked_files; ///< Restored at start.
    };

    static constexpr int TickMs = 16;

    Engine(InputCommon::InputSubsystem& input, Platform platform);
    ~Engine();

    [[nodiscard]] Json Handle(const std::string& method, const Json& params);
    [[nodiscard]] Json Status();
    [[nodiscard]] bool IsActive() const;
    [[nodiscard]] bool OwnsInput() const;
    void Stop();
    /// Every TickMs from the frontend's timer: countdown, gates, deferred saves.
    void Tick();
    /// Once per presented frame.
    void AdvanceFrame();

private:
    using Clock = std::chrono::steady_clock;
    Json StatusLocked() const;
    bool LiveLocked() const;
    std::string Resolve(const Json& params, std::string& error) const;
    std::string OutputPath(const std::string& name, const std::string& requested, std::string& error) const;
    bool ReadDocument(const Json& params, Document& doc, std::string& file, std::string& error) const;
    Json List() const;
    std::vector<std::string> LibraryFiles() const;
    bool RememberPath(const std::string& file, std::string& error);
    bool StartRecord(const Json& params, bool branch, std::string& error);
    bool Play(const Json& params, std::string& error);
    bool AddMarker(const std::string& name, std::string& error);
    void StopCommand();
    void Finish();
    void Cancel();
    void BeginAfterCountdown();
    void Neutral();          // mutex held
    void ReleaseExclusive(); // mutex held
    void RecordOne();        // mutex held
    void PlayOne();          // mutex held
    Sample Capture(int player) const;
    bool Apply(const Sample& sample); // mutex held
    std::int64_t CountdownRemaining() const; // mutex held
    std::string Cue() const;                 // mutex held
    std::string CurrentGameId() const;

    InputCommon::InputSubsystem& input;
    Platform platform;
    std::string directory_error;
    mutable std::recursive_mutex command_mutex;
    mutable std::string command_code;
    bool shutting_down{false};

    mutable std::mutex mutex;
    Document document;
    std::string state{"idle"};
    std::string path;
    std::string failure;
    std::string branch_marker;
    std::uint64_t frame{};
    std::uint64_t prefix_frames{};
    int player{};
    bool branch_pending{};
    bool save_pending{};
    bool injected{};
    bool exclusive{false};
    bool refresh_user_pending{false};
    std::atomic_bool can_advance{false};
    std::optional<Clock::time_point> countdown;
    int countdown_ms{};
    std::int64_t countdown_spent{0};
};

} // namespace Control::Macro
