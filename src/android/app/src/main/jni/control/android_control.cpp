// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Eden's control socket on Android (CONTROL_PROTOCOL.md): the desktop's JSON lines and method names over an
// abstract-namespace Unix socket that adb forwards. Off unless ControlBridge.startFromIntent saw the start extra.
// Peers other than the shell user (adbd), root and this app are closed unread. The protocol, job model and room
// policy are the shared Qt-free ones (src/frontend_common/control); this file binds them to the Android frontend.
// room.* never log a code: the server logs their method and error code only, and nothing here logs at all.

#include <jni.h>
#include <unistd.h>

// Order matters with C++ modules on the NDK's libc++: every standard header (and nlohmann/json, which pulls many)
// comes before the first Eden header that imports a module (core/core.h, hid_core, video_core, ...). A standard
// header included textually after such an import is a redefinition error (zip_view.h). native.cpp does the same.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/stb.h"
#include "frontend_common/control/control_applet.h"
#include "frontend_common/control/control_dispatcher.h"
#include "frontend_common/control/control_input.h"
#include "frontend_common/control/control_jobs.h"
#include "frontend_common/control/control_posix_server.h"
#include "frontend_common/control/control_recording.h"
#include "frontend_common/control/control_room.h"
#include "frontend_common/control/control_settings.h"
#include "frontend_common/control/control_trace.h"
#include "frontend_common/control/macro_engine.h"
#include "frontend_common/shader_files.h"
#include "jni/control/android_control.h"

// Eden headers with module imports, after every standard header.
#include "core/core.h"
#include "core/debugger/guest_trace.h"
#include "core/hle/service/ldn/ldn_mitm_runtime.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_util.h"
#include "jni/native.h"
#include "video_core/recording/h264_encoder.h"
#include "video_core/recording/session.h"
#include "video_core/recording/session_target.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_vulkan/translated_shader_counts.h"
import common.android;
import common.scm;
import common.settings;

namespace {

using Control::Json;

constexpr uid_t RootUid = 0;
constexpr uid_t ShellUid = 2000; // AID_SHELL: adbd, which carries `adb forward`

/// The macro engine the presenting thread advances (null until control starts).
std::atomic<Control::Macro::Engine*> active_engine{nullptr};

/// One worker thread for jobs, in order, like the desktop's GUI-thread jobs. Process lifetime.
class Worker {
public:
    void Post(std::function<void()> task) {
        {
            std::scoped_lock lock{mutex};
            tasks.push_back(std::move(task));
            if (!started) {
                started = true;
                std::thread([this] { Run(); }).detach();
            }
        }
        ready.notify_one();
    }

private:
    void Run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock{mutex};
                ready.wait(lock, [this] { return !tasks.empty(); });
                task = std::move(tasks.front());
                tasks.pop_front();
            }
            task();
        }
    }

    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::function<void()>> tasks;
    bool started = false;
};

/// ControlBridge's static functions (Kotlin), resolved once on the thread that started the server.
struct Bridge {
    jclass type = nullptr;
    jmethodID load_game = nullptr;
    jmethodID game_path = nullptr;
    jmethodID game_menu = nullptr;
    jmethodID room_create = nullptr;
    jmethodID room_join = nullptr;
    jmethodID room_leave = nullptr;
    jmethodID room_leave_pending = nullptr;
    jmethodID save_settings = nullptr;
    jmethodID applet_respond = nullptr;
};

std::string TakeString(JNIEnv* env, jstring value) {
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return "exception";
    }
    if (value == nullptr) {
        return {};
    }
    auto text = Common::Android::GetJString(env, value);
    env->DeleteLocalRef(value);
    return text;
}

bool TakeBool(JNIEnv* env, jboolean value) {
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    return value == JNI_TRUE;
}

template <typename Predicate>
bool WaitFor(Predicate predicate, std::chrono::milliseconds limit) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    return true;
}

/// The room-by-code dialog's buttons (P2PRoomActions through ControlBridge) for the shared room.* policy.
class AndroidRoom final : public Control::RoomControl {
public:
    explicit AndroidRoom(const Bridge& bridge_) : bridge{bridge_} {}

    Control::RoomSnapshot Snapshot() override {
        auto room = AndroidP2P::ControlSnapshot();
        std::scoped_lock lock{mutex};
        room.hold = hold;
        return room;
    }

    bool ValidCode(const std::string& code) override {
        return AndroidP2P::ControlCodeValid(code);
    }

    Json Create() override {
        JNIEnv* env = Common::Android::GetEnvForThread();
        auto held = TakeString(env, static_cast<jstring>(
                                        env->CallStaticObjectMethod(bridge.type, bridge.room_create)));
        return Pressed(std::move(held));
    }

    Json Join(const std::string& code) override {
        JNIEnv* env = Common::Android::GetEnvForThread();
        const auto length = static_cast<jsize>(code.size());
        jbyteArray bytes = env->NewByteArray(length);
        if (bytes == nullptr) {
            env->ExceptionClear();
            return Pressed("busy");
        }
        env->SetByteArrayRegion(bytes, 0, length, reinterpret_cast<const jbyte*>(code.data()));
        auto held = TakeString(env, static_cast<jstring>(
                                        env->CallStaticObjectMethod(bridge.type, bridge.room_join, bytes)));
        // Wipe the Java copy as the dialog does (code.fill(0)).
        const std::vector<jbyte> zeros(code.size(), 0);
        env->SetByteArrayRegion(bytes, 0, length, zeros.data());
        env->DeleteLocalRef(bytes);
        return Pressed(std::move(held));
    }

    Json Leave() override {
        JNIEnv* env = Common::Android::GetEnvForThread();
        const bool pending = TakeBool(env, env->CallStaticBooleanMethod(bridge.type, bridge.room_leave));
        if (pending) {
            // A room by code with guests is handed over first; the leave ends, or a cancelled hand-over keeps it.
            WaitFor(
                [&] {
                    return !TakeBool(env,
                                     env->CallStaticBooleanMethod(bridge.type, bridge.room_leave_pending));
                },
                std::chrono::seconds{20});
        }
        {
            std::scoped_lock lock{mutex};
            hold.clear();
        }
        return Control::Success(Control::RoomStatus(Snapshot()));
    }

private:
    Json Pressed(std::string held) {
        if (held == "exception") {
            held = "refused";
        }
        {
            std::scoped_lock lock{mutex};
            hold = held;
        }
        if (!held.empty()) {
            return Control::RoomRefusal(held);
        }
        return Control::Success(Control::RoomStatus(Snapshot()));
    }

    const Bridge& bridge;
    std::mutex mutex;
    std::string hold;
};

/// recording.* with the phone's hardware encoder: the desktop's MP4 path (GifRecorder: shared video_core
/// recording Session fed by the renderer's readback) without Qt. Files only under the app's own external files
/// directory, so `adb pull` fetches them and nothing else is written.
class AndroidRecorder {
public:
    void SetRoot(std::string root_) {
        std::scoped_lock lock{mutex};
        root = std::move(root_);
        while (root.size() > 1 && root.back() == '/') {
            root.pop_back();
        }
    }

    Json Handle(const std::string& method, const Json& params) {
        std::scoped_lock lock{mutex};
        if (method == "recording.start") {
            if (auto refused = StartLocked(params); !refused.empty()) {
                return Control::Error("recording_failed", refused);
            }
        } else if (method == "recording.stop") {
            StopLocked();
        } else if (method != "recording.status") {
            return Control::Error("unknown_method", "Unknown recording method");
        }
        return Control::Success(StatusLocked());
    }

    /// Every 100 ms: live stats, the duration limit, and a stop when emulation ended or the encoder failed.
    void Tick() {
        std::scoped_lock lock{mutex};
        if (!session || state.state != "recording") {
            return;
        }
        const auto stats = session->Stats();
        if (stats.state == VideoCore::Recording::SessionStats::State::Error || target.expired()) {
            state.error = stats.error.empty() ? std::string{"Emulation stopped while recording."} : stats.error;
            StopLocked();
            return;
        }
        if (ElapsedMs() >= state.duration_ms) {
            StopLocked();
        }
    }

private:
    long long ElapsedMs() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
            .count();
    }

    bool Inside(const std::string& path) const {
        if (root.empty() || !path.starts_with(root + "/") || path.find("/../") != std::string::npos ||
            path.find("/./") != std::string::npos) {
            return false;
        }
        return true;
    }

    std::string StartLocked(const Json& params) {
        if (state.state == "recording") {
            return "A recording is already active.";
        }
        const auto parsed = Control::ParseRecordingStart(params);
        if (const auto* message = std::get_if<std::string>(&parsed)) {
            return *message;
        }
        const auto& request = std::get<Control::RecordingRequest>(parsed);
        if (request.format != Control::RecordingRequest::Format::Mp4) {
            return "GIF recording is desktop-only; use format mp4";
        }
        if (!Inside(request.path)) {
            return "path must be under the app's files directory: " + root + "/";
        }
        auto& session_ref = EmulationSession::GetInstance();
        auto& system = session_ref.System();
        if (!system.IsPoweredOn() || system.IsShuttingDown() || !session_ref.IsRunning() || session_ref.IsPaused() ||
            !EmulationSession::LoadingComplete()) {
            return "Start a game and wait for it to finish loading before recording.";
        }
        if (Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Null) {
            return "Recording requires a graphics renderer.";
        }
        // The desktop's height rule (UISettings::CalculateWidth(720, aspect)).
        u32 aspect_width = 720 * 16 / 9;
        switch (Settings::values.aspect_ratio.GetValue()) {
        case Settings::AspectRatio::R4_3: aspect_width = 720 * 4 / 3; break;
        case Settings::AspectRatio::R21_9: aspect_width = 720 * 21 / 9; break;
        case Settings::AspectRatio::R16_10: aspect_width = 720 * 16 / 10; break;
        default: break;
        }
        int height = std::max(1, static_cast<int>(static_cast<u32>(request.width) * 720U / aspect_width));
        height -= height % 2;
        if (height < 2) {
            return "Recording height is too small for MP4.";
        }
        std::string session_error;
        VideoCore::Recording::SessionConfig config{std::filesystem::path(request.path),
                                                   static_cast<u32>(request.width), static_cast<u32>(height),
                                                   static_cast<u32>(request.fps),
                                                   static_cast<u32>(request.bitrate_kbps)};
        auto created = VideoCore::Recording::Session::Create(config, VideoCore::Recording::CreateEncoderCandidates(),
                                                             session_error);
        if (!created) {
            return session_error.empty() ? std::string{"The encoder did not open."} : session_error;
        }
        target = system.Renderer().RecordingTarget();
        if (!VideoCore::Recording::PublishSession(target, created)) {
            return "Emulation stopped while opening the encoder.";
        }
        session = std::move(created);
        state = {};
        state.state = "recording";
        state.path = request.path;
        state.format = "mp4";
        state.encoder = session->Stats().encoder;
        state.take_id = request.take_id;
        state.duration_ms = request.duration_ms;
        state.fps = request.fps;
        state.width = request.width;
        state.height = height;
        started = std::chrono::steady_clock::now();
        return {};
    }

    void StopLocked() {
        if (state.state != "recording" || !session) {
            return;
        }
        session->Stop();
        VideoCore::Recording::PublishSession(target, nullptr);
        Take(session->Stats());
        state.state = session->Stats().state == VideoCore::Recording::SessionStats::State::Finished &&
                              state.error.empty()
                          ? "finished"
                          : "error";
        session.reset();
    }

    void Take(const VideoCore::Recording::SessionStats& stats) {
        state.frames = static_cast<long long>(stats.frames);
        state.dropped_frames = static_cast<long long>(stats.dropped_frames);
        state.elapsed_ms = stats.elapsed_us / 1000;
        state.source_width = static_cast<int>(stats.source_width);
        state.source_height = static_cast<int>(stats.source_height);
        state.encoder = stats.encoder;
        if (!stats.error.empty() && state.error.empty()) {
            state.error = stats.error;
        }
    }

    Json StatusLocked() {
        if (session && state.state == "recording") {
            Take(session->Stats());
        }
        return Control::RecordingStatus(state);
    }

    std::mutex mutex;
    std::string root;
    Control::RecordingState state;
    std::shared_ptr<VideoCore::Recording::Session> session;
    std::weak_ptr<VideoCore::Recording::SessionTarget> target;
    std::chrono::steady_clock::time_point started{};
};

class Controller {
public:
    bool Start(JNIEnv* env, jclass type, const std::string& name, const std::string& log_path,
               const std::string& files_dir, uid_t app_uid, std::string& error) {
        std::scoped_lock lock{start_mutex};
        if (server.Active()) {
            error = "already listening";
            return false;
        }
        if (!Resolve(env, type)) {
            error = "bridge unavailable";
            return false;
        }
        if (!jobs) {
            jobs = std::make_unique<Control::Jobs>([this](std::function<void()> task) { worker.Post(std::move(task)); },
                                                   [this](const Json& event) { server.Log(event); });
            room = std::make_unique<AndroidRoom>(bridge);
            auto& session = EmulationSession::GetInstance();
            input = std::make_unique<Control::Input>(
                session.GetInputSubsystem(),
                [](std::size_t player) -> const Core::HID::EmulatedController* {
                    return EmulationSession::GetInstance().System().HIDCore().GetEmulatedController(
                        Service::HID::IndexToNpadIdType(player));
                },
                [] { return Settings::values.motion_enabled.GetValue(); });
            // Lease expiry, as the desktop's 20 ms GUI timer; process lifetime like the controller.
            std::thread([this] {
                for (unsigned tick = 1;; ++tick) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{Control::Input::ExpiryIntervalMs});
                    input->Expire();
                    if (tick % 5 == 0) {
                        recorder.Tick(); // 100 ms, as the desktop's status timer
                    }
                }
            }).detach();
            dispatcher = std::make_unique<Control::Dispatcher>(
                *jobs, [this]() -> Control::RoomControl* { return room.get(); }, Frontend());
        }
        applets.frame = [] {
            auto& system = EmulationSession::GetInstance().System();
            return system.IsPoweredOn() ? static_cast<std::int64_t>(system.GetGuestTrace().CurrentFrame()) : 0;
        };
        recorder.SetRoot(files_dir);
        files_root = files_dir;
        while (files_root.size() > 1 && files_root.back() == '/') {
            files_root.pop_back();
        }
        if (!macros) {
            macros = std::make_unique<Control::Macro::Engine>(EdenMacroInput(), MacroPlatform());
            active_engine.store(macros.get(), std::memory_order_release);
            // The macro engine's 16 ms timer (countdown, gates, deferred saves), as the desktop's.
            std::thread([this] {
                for (;;) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{Control::Macro::Engine::TickMs});
                    macros->Tick();
                }
            }).detach();
        }
        if (!trace) {
            const std::string root = files_root;
            trace = std::make_unique<Control::Trace>(
                EmulationSession::GetInstance().System(), [root](const std::string& candidate) {
                    return !root.empty() && candidate.starts_with(root + "/") &&
                           candidate.find("/../") == std::string::npos;
                });
            // The desktop's trace timers: drain every 20 ms, tracepoint poll every 50 ms; boot check once per boot.
            std::thread([this] {
                bool checked = false;
                for (unsigned tick = 1;; ++tick) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{20});
                    auto& session = EmulationSession::GetInstance();
                    const bool powered = session.System().IsPoweredOn();
                    if (powered && !checked && session.IsRunning()) {
                        checked = true;
                        trace->ValidateBoot();
                    } else if (!powered && checked) {
                        checked = false;
                        trace->AfterStop();
                    }
                    trace->Drain();
                    if (tick % 5 == 0) {
                        trace->PollTracepoint();
                    }
                }
            }).detach();
        }
        if (!settings) {
            Control::SettingsControl::Frontend frontend;
            frontend.powered_on = [] { return EmulationSession::GetInstance().System().IsPoweredOn(); };
            frontend.apply = [] { EmulationSession::GetInstance().System().ApplySettings(); };
            frontend.save = [this] {
                // NativeConfig.saveGlobalConfig, what the settings screens call.
                JNIEnv* save_env = Common::Android::GetEnvForThread();
                TakeBool(save_env, save_env->CallStaticBooleanMethod(bridge.type, bridge.save_settings));
            };
            frontend.stop_ldn_listener = [] { EmulationSession::GetInstance().System().GetLdnMitm().Stop(); };
            settings = std::make_unique<Control::SettingsControl>(std::move(frontend));
        }
        Control::PosixServer::Options options;
        options.abstract_name = name;
        options.allowed_uids = {RootUid, ShellUid, app_uid};
        options.log_path = log_path;
        // Group-readable: the adb shell is in ext_data_rw and reads it for the contract tests; no other app can
        // reach another app's Android/data, and the log never holds a room code.
        options.log_mode = 0640;
        return server.Start(std::move(options),
                            [this](const std::string& method, const Json& params) {
                                return dispatcher->Handle(method, params);
                            },
                            error);
    }

    void Stop() {
        server.Stop();
    }

private:
    bool Resolve(JNIEnv* env, jclass type) {
        if (bridge.type != nullptr) {
            return true;
        }
        Bridge resolved;
        resolved.type = static_cast<jclass>(env->NewGlobalRef(type));
        resolved.load_game = env->GetStaticMethodID(type, "loadGame", "(Ljava/lang/String;)Ljava/lang/String;");
        resolved.game_path = env->GetStaticMethodID(type, "gamePath", "()Ljava/lang/String;");
        resolved.game_menu = env->GetStaticMethodID(type, "pressGameMenu", "(I)Z");
        resolved.room_create = env->GetStaticMethodID(type, "roomCreate", "()Ljava/lang/String;");
        resolved.room_join = env->GetStaticMethodID(type, "roomJoin", "([B)Ljava/lang/String;");
        resolved.room_leave = env->GetStaticMethodID(type, "roomLeave", "()Z");
        resolved.room_leave_pending = env->GetStaticMethodID(type, "roomLeavePending", "()Z");
        resolved.save_settings = env->GetStaticMethodID(type, "saveSettings", "()Z");
        resolved.applet_respond =
            env->GetStaticMethodID(type, "appletRespond", "(JZLjava/lang/String;)Ljava/lang/String;");
        if (env->ExceptionCheck() || !resolved.load_game || !resolved.game_path || !resolved.game_menu ||
            !resolved.room_create || !resolved.room_join || !resolved.room_leave || !resolved.room_leave_pending ||
            !resolved.save_settings || !resolved.applet_respond) {
            env->ExceptionClear();
            if (resolved.type) {
                env->DeleteGlobalRef(resolved.type);
            }
            return false;
        }
        bridge = resolved;
        return true;
    }


    std::string GamePath() {
        JNIEnv* env = Common::Android::GetEnvForThread();
        auto path = TakeString(env, static_cast<jstring>(env->CallStaticObjectMethod(bridge.type, bridge.game_path)));
        return path == "exception" ? std::string{} : path;
    }

    Json Status() {
        auto& session = EmulationSession::GetInstance();
        auto& system = session.System();
        const bool powered = system.IsPoweredOn();
        const auto stats = session.ControlPerfStats();
        std::string program_id;
        if (powered) {
            char text[17];
            std::snprintf(text, sizeof(text), "%llx",
                          static_cast<unsigned long long>(system.GetApplicationProcessProgramID()));
            program_id = text;
        }
        return Json{{"ready", true},
                    {"game_operation_pending", game_job_pending.load()},
                    {"powered_on", powered},
                    {"running", session.IsRunning() && !session.IsPaused()},
                    {"shutting_down", powered && system.IsShuttingDown()},
                    {"loading_complete", powered && EmulationSession::LoadingComplete()},
                    {"game_fps", stats.results.average_game_fps},
                    {"system_fps", stats.results.system_fps},
                    {"shaders_building", powered && session.IsRunning() ? session.ShadersBuilding() : 0},
                    {"stats_age_ms", stats.age_ms},
                    {"last_frame_age_ms", -1},
                    {"game_path", GamePath()},
                    {"title", ""},
                    {"commit", std::string(Common::g_scm_rev)}, // array of unknown bound: no Json constructor
                    {"modal", false},
                    {"program_id", program_id},
                    {"applet", applets.Status()}};
    }

    Json QueueGame(const std::string& method, std::function<Json()> operation) {
        game_job_pending = true;
        auto accepted = jobs->Enqueue(method, [this, op = std::move(operation)] {
            Json result;
            try {
                result = op();
            } catch (...) {
                game_job_pending = false;
                throw;
            }
            game_job_pending = false;
            // The returned status describes completion (desktop QueueGame).
            if (result.contains("result") && result["result"].is_object() &&
                result["result"].contains("game_operation_pending")) {
                result["result"]["game_operation_pending"] = false;
            }
            return result;
        });
        if (!accepted.value("ok", false)) {
            game_job_pending = false;
        }
        return accepted;
    }

    Json Game(const std::string& method, const Json& params) {
        if (game_job_pending.load()) {
            return Control::Error("busy", "Another game operation is still running; inspect jobs.list");
        }
        auto& session = EmulationSession::GetInstance();
        if (method == "game.load") {
            const auto path = params.find("path");
            if (path == params.end() || !path->is_string() || path->get_ref<const std::string&>().empty()) {
                return Control::Error("invalid_path",
                                      "path must name a game of Eden's game list: its path or program id");
            }
            if (session.System().IsPoweredOn()) {
                return Control::Error("game_loaded", "Stop the current game before loading another");
            }
            return QueueGame(method, [this, entry = path->get<std::string>()] {
                JNIEnv* env = Common::Android::GetEnvForThread();
                jstring jpath = Common::Android::ToJString(env, entry);
                auto refused =
                    TakeString(env, static_cast<jstring>(env->CallStaticObjectMethod(bridge.type, bridge.load_game,
                                                                                      jpath)));
                env->DeleteLocalRef(jpath);
                if (refused == "invalid_path") {
                    return Control::Error("invalid_path",
                                          "path must name a game of Eden's game list: its path or program id");
                }
                if (!refused.empty()) {
                    return Control::Error("not_ready", "Eden's game list is not loaded yet; try again");
                }
                // As on the desktop, the job ends once the game is powered on; follow status.loading_complete.
                if (!WaitFor([] { return EmulationSession::GetInstance().IsRunning(); }, std::chrono::seconds{90})) {
                    return Control::Error("load_failed", "Game did not start; inspect the screen and logs");
                }
                return Control::Success(Status());
            });
        }
        if (method == "game.pause" || method == "game.resume" || method == "game.stop") {
            if (!session.IsRunning()) {
                return Control::Error("no_game", "No game is loaded");
            }
            const int action = method == "game.pause" ? 0 : method == "game.resume" ? 1 : 2;
            return QueueGame(method, [this, action] {
                auto& current = EmulationSession::GetInstance();
                if (!current.IsRunning()) {
                    return Control::Error("no_game", "Game stopped before operation began");
                }
                if (action == 2) {
                    input->Reset(); // as the desktop's game.stop: injected inputs go neutral first
                }
                JNIEnv* env = Common::Android::GetEnvForThread();
                // The in-game menu's own items (EmulationFragment); the control asks no confirmation.
                if (!TakeBool(env, env->CallStaticBooleanMethod(bridge.type, bridge.game_menu, action))) {
                    return Control::Error("not_ready", "The game screen is not available");
                }
                const auto settled = action == 0   ? WaitFor([&] { return current.IsPaused(); }, std::chrono::seconds{5})
                                     : action == 1 ? WaitFor([&] { return !current.IsPaused(); }, std::chrono::seconds{5})
                                                   : WaitFor([&] { return !current.IsRunning(); }, std::chrono::seconds{30});
                if (!settled) {
                    return Control::Error("timeout", "The game did not reach the requested state in time");
                }
                return Control::Success(Status());
            });
        }
        return Control::Error("unknown_method", "Unknown emulator control method");
    }

    static InputCommon::InputSubsystem& EdenMacroInput() {
        return EmulationSession::GetInstance().GetInputSubsystem();
    }

    /// The desktop's GateFor/DevicesReady texts; Android has no modal dialogs over the game screen to gate on.
    Control::Macro::Engine::Platform MacroPlatform() {
        Control::Macro::Engine::Platform macro;
        macro.directory = files_root + "/input_macros";
        macro.gate = [](int index, std::string& error) {
            auto& session = EmulationSession::GetInstance();
            auto& system = session.System();
            if (system.IsShuttingDown()) {
                error = "The game is shutting down.";
                return false;
            }
            if (!EmulationSession::LoadingComplete()) {
                error = "The game is still loading.";
                return false;
            }
            if (!system.IsPoweredOn()) {
                error = "The game is not running.";
                return false;
            }
            if (!session.IsRunning() || session.IsPaused()) {
                error = "Emulation is paused.";
                return false;
            }
            if (index >= 0 && index <= Control::Macro::MaxPlayer) {
                if (auto* controller = system.HIDCore().GetEmulatedControllerByIndex(static_cast<std::size_t>(index));
                    controller && controller->IsConfiguring()) {
                    error = "Controller input is being configured.";
                    return false;
                }
            }
            error.clear();
            return true;
        };
        macro.controller_at = [](int index) -> Core::HID::EmulatedController* {
            if (index < 0 || index > Control::Macro::MaxPlayer) {
                return nullptr;
            }
            return EmulationSession::GetInstance().System().HIDCore().GetEmulatedControllerByIndex(
                static_cast<std::size_t>(index));
        };
        macro.program_id = []() -> std::uint64_t {
            auto& system = EmulationSession::GetInstance().System();
            return system.IsPoweredOn() ? system.GetApplicationProcessProgramID() : 0;
        };
        macro.playback_starting = [this](int index) { input->ResetPlayer(index); };
        const std::string root = files_root;
        macro.path_allowed = [root](const std::string& candidate) {
            return !root.empty() && candidate.starts_with(root + "/") && candidate.find("/../") == std::string::npos;
        };
        // Linked library files (outside input_macros, still under the files directory) persist beside it.
        const std::string links = macro.directory + "/linked_files.json";
        macro.linked_files_changed = [links](const std::vector<std::string>& files, std::string& error) {
            std::ofstream out(links, std::ios::trunc);
            out << Json(files).dump() << '\n';
            if (!out) {
                error = "Cannot write the linked macro list.";
            }
        };
        if (std::ifstream in{links}) {
            const Json stored = Json::parse(in, nullptr, false);
            if (stored.is_array()) {
                for (const auto& entry : stored) {
                    if (entry.is_string() && macro.path_allowed(entry.get<std::string>())) {
                        macro.linked_files.push_back(entry.get<std::string>());
                    }
                }
            }
        }
        return macro;
    }

    /// The desktop's LdnStatus (control_adapter.cpp), same fields.
    static Json LdnStatus() {
        auto& system = EmulationSession::GetInstance().System();
        const auto status = system.GetLdnMitm().GetStatus();
        const bool selected = Settings::values.ldn_mitm.GetValue();
        const auto& ip = status.configuration.address;
        return Json{{"configured_backend", selected ? "ldn_mitm" : "room"},
                    {"active_backend", status.running ? "ldn_mitm" : (selected ? "none" : "room")},
                    {"running", status.running},
                    {"configured_interface", Settings::values.network_interface.GetValue()},
                    {"interface", status.configuration.interface_name},
                    {"ip", std::to_string(ip[0]) + "." + std::to_string(ip[1]) + "." + std::to_string(ip[2]) + "." +
                               std::to_string(ip[3])},
                    {"port", status.configuration.port},
                    {"role", status.role},
                    {"peers", static_cast<long long>(status.peers)},
                    {"pending_commands", static_cast<long long>(status.pending_commands)},
                    {"counters", Json{{"received", std::to_string(static_cast<unsigned long long>(status.received))},
                                      {"sent", std::to_string(static_cast<unsigned long long>(status.sent))},
                                      {"malformed", std::to_string(static_cast<unsigned long long>(status.malformed))}}},
                    {"last_error", status.last_error},
                    {"airplane_mode", Settings::values.airplane_mode.GetValue()},
                    {"lan_online", Settings::values.lan_online.GetValue()}};
    }

    /// The desktop's shaders.status and shaders.clear
    Json Shaders(const std::string& method, const Json& params) {
        namespace ShaderFiles = FrontendCommon::ShaderFiles;
        const bool clears = method == "shaders.clear";
        const auto text = [&params](const char* name, const char* fallback) -> std::string {
            const auto it = params.find(name);
            return it == params.end() ? fallback : it->is_string() ? it->get<std::string>() : "?";
        };
        const auto id_text = text("program_id", "");
        const auto program_id = ShaderFiles::ParseProgramId(id_text);
        const auto kind = ShaderFiles::ParseKind(text("kind", "vulkan"));
        if ((!program_id && (clears || !id_text.empty())) || (clears && !kind)) {
            return Control::Error("invalid_params",
                                  "program_id must be hexadecimal; kind must be translated, driver, vulkan or all");
        }
        if (clears) {
            if (EmulationSession::GetInstance().System().IsPoweredOn()) {
                return Control::Error("emulation_running", "Stop emulation before clearing shaders");
            }
            if (!ShaderFiles::Clear(*program_id, *kind)) {
                return Control::Error("clear_failed", "A shader file could not be deleted");
            }
        }
        Json files = Json::array();
        if (program_id) {
            for (const auto& file : ShaderFiles::List(*program_id)) {
                files.push_back({{"name", file.name}, {"bytes", file.bytes}});
            }
        }
        const auto& counts = Vulkan::GetTranslatedShaderCounts();
        return Control::Success({{"files", std::move(files)},
                                 {"active", counts.active.load()},
                                 {"loaded", counts.loaded.load()},
                                 {"translated", counts.translated.load()},
                                 {"stored", counts.stored.load()},
                                 {"damaged", counts.damaged.load()},
                                 {"compared", counts.compared.load()},
                                 {"different", counts.different.load()}});
    }

    /// ldn.* as the desktop adapter answers them (UI-free core calls).
    Json Ldn(const std::string& method, const Json& params) {
        auto& system = EmulationSession::GetInstance().System();
        if (method == "ldn.configure") {
            const auto backend = params.find("backend");
            const auto interface_name = params.find("interface");
            if (backend == params.end() || !backend->is_string() || (*backend != "room" && *backend != "ldn_mitm") ||
                (interface_name != params.end() && !interface_name->is_string())) {
                return Control::Error("invalid_params",
                                      "backend must be room or ldn_mitm; interface must be a string when supplied");
            }
            for (const auto& item : params.items()) {
                if (item.key() != "backend" && item.key() != "interface") {
                    return Control::Error("invalid_params", "Unknown ldn.configure parameter: " + item.key());
                }
            }
            if (system.IsPoweredOn()) {
                return Control::Error("not_runtime_modifiable", "Stop emulation before changing this setting");
            }
            const bool mitm = *backend == "ldn_mitm";
            const auto selected_interface = interface_name == params.end() ? Settings::values.network_interface.GetValue()
                                                                           : interface_name->get<std::string>();
            if (Settings::values.ldn_mitm.GetValue() != mitm ||
                Settings::values.network_interface.GetValue() != selected_interface) {
                system.GetLdnMitm().Stop();
            }
            Settings::values.ldn_mitm = mitm;
            Settings::values.network_interface = selected_interface;
            system.ApplySettings();
        } else if (method == "ldn.start" || method == "ldn.stop" || method == "ldn.status") {
            if (!params.empty()) {
                return Control::Error("invalid_params", "This LDN method takes an empty parameter object");
            }
            if (method == "ldn.start") {
                if (!Settings::values.ldn_mitm.GetValue()) {
                    return Control::Error("ldn_not_selected",
                                          "Select the ldn_mitm backend with ldn.configure before starting it");
                }
                std::string error;
                const auto configuration = Service::LDN::Mitm::SelectedConfiguration(error);
                if (!configuration) {
                    return Control::Error("invalid_configuration", error);
                }
                if (!system.GetLdnMitm().Start(*configuration, error)) {
                    return Control::Error("ldn_start_failed", error);
                }
            } else if (method == "ldn.stop") {
                system.GetLdnMitm().Stop();
            }
        } else {
            return Control::Error("unknown_method", "Unknown LDN control method");
        }
        return Control::Success(LdnStatus());
    }

    /// renderer.screenshot: the next presented guest frame as PNG (the desktop's renderer path), as a job.
    Json Screenshot(const Json& params) {
        const auto path = params.find("path");
        if (path == params.end() || !path->is_string() || params.size() != 1) {
            return Control::Error("invalid_params", "renderer.screenshot takes {path:absolute .png}");
        }
        const auto target = path->get<std::string>();
        if (!target.ends_with(".png") || !files_root.size() || !target.starts_with(files_root + "/") ||
            target.find("/../") != std::string::npos) {
            return Control::Error("invalid_path", "path must be a .png under the app's files directory: " + files_root + "/");
        }
        auto& session = EmulationSession::GetInstance();
        auto& system = session.System();
        if (!system.IsPoweredOn() || system.IsShuttingDown() || !session.IsRunning() || session.IsPaused() ||
            !EmulationSession::LoadingComplete() ||
            Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Null) {
            return Control::Error("not_running", "Start or resume a game with an active renderer");
        }
        if (std::FILE* existing = std::fopen(target.c_str(), "rb")) {
            std::fclose(existing);
            return Control::Error("invalid_path", "path already exists; screenshots never overwrite");
        }
        if (system.Renderer().IsScreenshotPending()) {
            return Control::Error("busy", "The renderer already has a pending screenshot");
        }
        return jobs->EnqueueAsync("renderer.screenshot", [target](Control::Jobs::Complete complete) {
            constexpr u32 height = 720;
            u32 width = 720 * 16 / 9;
            switch (Settings::values.aspect_ratio.GetValue()) {
            case Settings::AspectRatio::R4_3: width = 720 * 4 / 3; break;
            case Settings::AspectRatio::R21_9: width = 720 * 21 / 9; break;
            case Settings::AspectRatio::R16_10: width = 720 * 16 / 10; break;
            default: break;
            }
            auto pixels = std::make_shared<std::vector<u8>>(static_cast<std::size_t>(width) * height * 4);
            auto done = std::make_shared<std::once_flag>();
            auto finish = [complete, done](Json response) {
                std::call_once(*done, [&] { complete(std::move(response)); });
            };
            auto& renderer = EmulationSession::GetInstance().System().Renderer();
            const bool requested = renderer.RequestScreenshot(
                pixels->data(),
                [pixels, finish, target, width](bool inverted) {
                    // Off the render thread: convert BGRA to RGBA, flip if needed, encode, publish atomically.
                    std::thread([pixels, finish, target, width, inverted] {
                        auto& data = *pixels;
                        const std::size_t row = static_cast<std::size_t>(width) * 4;
                        const std::size_t rows = data.size() / row;
                        std::vector<u8> rgba(data.size());
                        for (std::size_t y = 0; y < rows; ++y) {
                            const u8* source = data.data() + (inverted ? rows - 1 - y : y) * row;
                            u8* out = rgba.data() + y * row;
                            for (std::size_t x = 0; x < row; x += 4) {
                                out[x] = source[x + 2];
                                out[x + 1] = source[x + 1];
                                out[x + 2] = source[x];
                                out[x + 3] = 0xff;
                            }
                        }
                        std::vector<u8> png;
                        const auto sink = [](void* context, void* bytes, int size) {
                            auto* buffer = static_cast<std::vector<u8>*>(context);
                            buffer->insert(buffer->end(), static_cast<u8*>(bytes), static_cast<u8*>(bytes) + size);
                        };
                        const bool encoded = stbi_write_png_to_func(sink, &png, static_cast<int>(width),
                                                                    static_cast<int>(rows), 4, rgba.data(),
                                                                    static_cast<int>(row)) != 0;
                        const std::string temporary = target + ".part";
                        std::FILE* file = encoded ? std::fopen(temporary.c_str(), "wb") : nullptr;
                        bool written = file && std::fwrite(png.data(), 1, png.size(), file) == png.size();
                        written = file && std::fclose(file) == 0 && written;
                        if (!written || std::rename(temporary.c_str(), target.c_str()) != 0) {
                            std::remove(temporary.c_str());
                            finish(Control::Error("capture_failed", "The frame could not be encoded or saved"));
                            return;
                        }
                        finish(Control::Success(Json{{"path", target},
                                                     {"width", width},
                                                     {"height", rows},
                                                     {"backend", "renderer"},
                                                     {"applet", nullptr}}));
                    }).detach();
                },
                Layout::DefaultFrameLayout(width, height));
            if (!requested) {
                finish(Control::Error("busy", "The renderer already has a pending screenshot"));
                return;
            }
            std::thread([finish] {
                std::this_thread::sleep_for(std::chrono::seconds{5});
                finish(Control::Error("capture_timeout", "No frame was presented within five seconds"));
            }).detach();
        });
    }

    /// status and game.*; ping, schema, jobs.* and room.* are the shared Dispatcher's.
    Json Handle(const std::string& method, const Json& params) {
        if (method == "status") {
            return Control::Success(Status());
        }
        if (method.starts_with("game.")) {
            return Game(method, params);
        }
        if (method.starts_with("input.")) {
            if (macros->OwnsInput() && method != "input.schema" && method != "input.state") {
                return Control::Error("input_busy", "Macro playback owns input; use macro.stop first");
            }
            return input->Handle(method, params);
        }
        if (method.starts_with("trace.") || method == "modules.list" || method == "symbols.load") {
            if (game_job_pending.load()) {
                return Control::Error("busy", "Wait for the game operation to complete");
            }
            return trace->Handle(method, params);
        }
        if (method.starts_with("tracepoint.")) {
            if (method == "tracepoint.arm" && game_job_pending.load()) {
                return Control::Error("busy", "Wait for the game operation to complete");
            }
            return trace->HandleTracepoint(method, params);
        }
        if (method == "applet.respond") {
            return applets.Respond(params);
        }
        if (method == "macro.bind" || method == "macro.shortcuts") {
            return Control::Error("not_on_android", "Macro shortcuts bind desktop keyboard and gamepad keys for a "
                                                    "person; scripts call macro.play");
        }
        if (method.starts_with("macro.")) {
            return macros->Handle(method, params);
        }
        if (method.starts_with("recording.")) {
            return recorder.Handle(method, params);
        }
        if (method.starts_with("settings.") || method == "log.filter") {
            return settings->Handle(method, params);
        }
        if (method == "shaders.status" || method == "shaders.clear") {
            return Shaders(method, params);
        }
        if (method.starts_with("ldn.")) {
            return Ldn(method, params);
        }
        if (method == "renderer.screenshot") {
            return Screenshot(params);
        }
        return Control::Error("unknown_method", "Unknown emulator control method");
    }

    Control::Dispatcher::Frontend Frontend() {
        Control::Dispatcher::Frontend frontend;
        frontend.platform = "android";
        frontend.methods = Json::array({"status", "game.load", "game.pause", "game.resume", "game.stop", "input.schema",
                                         "input.state", "input.button", "input.stick", "input.motion", "input.touch",
                                         "input.trigger", "input.ring", "input.reset", "recording.start",
                                         "recording.stop", "recording.status", "settings.list",
                                         "settings.get", "settings.set", "settings.save", "log.filter",
                                         "shaders.status", "shaders.clear",
                                         "ldn.configure", "ldn.start", "ldn.stop", "ldn.status",
                                         "renderer.screenshot", "macro.list", "macro.inspect", "macro.record",
                                         "macro.record_from", "macro.marker", "macro.play", "macro.stop",
                                         "macro.status", "applet.respond", "trace.configure",
                                         "trace.arm", "trace.disarm", "trace.list", "trace.counters", "trace.read",
                                         "trace.clear", "trace.unmapped_access", "modules.list", "symbols.load",
                                         "tracepoint.arm", "tracepoint.status", "tracepoint.cancel"});
        frontend.params = {
            {"game.load", "{path: a game of Eden's game list, by its listed path or program id (hex)} -> job; "
                          "launches it as a tap in the list does; the job ends once the game is powered on; "
                          "follow status.loading_complete"},
            {"game.pause", "{} -> job; the in-game menu's Pause"},
            {"game.resume", "{} -> job; the in-game menu's Resume"},
            {"game.stop", "{} -> job; the in-game menu's Exit, without a prompt; ends once emulation stopped"},
            {"input.button", "{player:0,button:a | buttons:[l,r],state:press|release|tap,duration_ms:100,"
                             "lease_ms:1000}; buttons = one atomic chord; see input.schema"},
            {"recording.start", "{path:absolute .mp4 under the app's files directory, format:mp4, fps?:1..60=60, "
                                "width?:even 160..1920=1920, duration_ms?:100..600000=30000, bitrate_kbps?:500..50000, "
                                "take_id?:[A-Za-z0-9._-]{1,64}}; the phone's hardware H.264 encoder; no overwrite; "
                                "requires a running loaded game; GIF is desktop-only"},
            {"recording.stop", "{} -> finalize the recording; idempotent"},
            {"recording.status", "{} -> state, path, format, encoder, frames, dropped_frames, elapsed_ms, duration_ms, "
                                 "fps, width, height, source_width, source_height, error, take_id"},
            {"settings.get", "{key: core.<name> from settings.list} -> the setting; values are strings, tokens and passwords redacted"},
            {"settings.set", "{key, value} validated like the desktop; mute with core.volume 0; settings.save persists"},
            {"log.filter", "{filter: nonempty string <= 4096} -> sets the global log filter"},
            {"shaders.status", "{program_id?:hex} -> files[name,bytes] of that game and, for the last started game, active,loaded,translated,stored,damaged,compared,different: Vulkan shaders taken from the disk, translated, written, refused; the last two with core.verify_translated_shader_cache"},
            {"shaders.clear", "{program_id:hex, kind?:translated|driver|vulkan|all=vulkan}; no game running; deletes the shader files of a game, -> as shaders.status"},
            {"ldn.configure", "{backend:room|ldn_mitm,interface?:string}; stopped emulation only, validates all parameters before applying, stops old listeners when configuration changes; settings.save persists; does not change airplane_mode or lan_online"},
            {"ldn.start", "{} -> LDN status; starts selected ldn_mitm listeners on the selected real IPv4 interface, UDP/TCP 11452; idempotent; no game or frontend room needed"},
            {"ldn.stop", "{} -> LDN status; closes owned ldn_mitm listeners/peers; idempotent; does not stop Eden or LAN Online"},
            {"ldn.status", "{} -> configured_backend,active_backend,running,configured_interface,interface,ip,port,role,peers,counters{received,sent,malformed},last_error,airplane_mode,lan_online; counters are decimal strings; running reports actual listeners"},
            {"macro.list", "{} -> directory, macros, errors"},
            {"macro.inspect", "{name|path} -> full macro document and path"},
            {"macro.record", "{name, player?:0..9=0, path?:absolute under the files directory, countdown_ms?:3000}; new named recording, no overwrite"},
            {"macro.play", "{name|path, player?:0..9}; immediately replay saved inputs; requires matching initial game state"},
            {"macro.record_from", "{name|path, marker, new_name, output_path?:absolute, player?:0..9, countdown_ms?:3000}; replay prefix blue then record new tail red"},
            {"macro.stop", "{} -> finalize recording or stop playback and release its inputs"},
            {"macro.marker", "{name?:string}; mark current recording position"},
            {"macro.status", "{} -> state, cue, name, path, player, frame, duration_frames, countdown_remaining, paused, error"},
            {"trace.configure", "{run_directory:absolute existing directory under the files directory,label:[A-Za-z0-9][A-Za-z0-9_.-]{0,79}}; before boot, creates label.trace.jsonl exclusively"},
            {"trace.arm", "as on the desktop; arming needs x86-64 Dynarmic, so a phone answers trace_unsupported"},
            {"trace.disarm", "{id?:u64=0}; zero disarms all; counters retained"},
            {"trace.list", "{} -> points[id,state,target,address,hits,matched,recorded,dropped,return_overflow],output,output_error,file_lost"},
            {"trace.counters", "{} -> same snapshot as trace.list; hit counts are not rate-limited"},
            {"trace.read", "{after?:u64=0,limit?:1..128=128} -> records,next,lost,evicted"},
            {"trace.clear", "{}; guest stopped only; clears points and retained records, sequence stays monotonic"},
            {"trace.unmapped_access", "{mode?:log|fault,modules?:[name]}; fault needs x86-64 Dynarmic (fault_unsupported on a phone)"},
            {"modules.list", "{} -> modules[name,build_id,base,size]"},
            {"symbols.load", "{module:string,elf:matching ELF64 AArch64 path under the files directory}"},
            {"tracepoint.arm", "as on the desktop; needs x86-64 Dynarmic, so a phone answers tracepoint_unsupported"},
            {"tracepoint.status", "{} -> id, state, registers, memory.hex/error; only latest result retained"},
            {"tracepoint.cancel", "{} -> disarm pending tracepoint; idempotent; never suspends the guest"},
            {"applet.respond", "{action:ok|cancel,text?:string}; see status.applet for available actions and accepts_text"},
            {"renderer.screenshot", "{path: absolute .png under the app's files directory}; returns job, PNG from the next presented guest frame; result path,width,height,backend,applet; never overwrites"}};
        frontend.errors = Json::array({"invalid_path", "no_game", "game_loaded", "load_failed", "timeout",
                                        "recording_failed", "unknown_setting", "modal_active",
                                        "not_runtime_modifiable", "invalid_value", "ldn_not_selected",
                                        "invalid_configuration", "ldn_start_failed", "not_running",
                                        "capture_failed", "capture_timeout", "input_busy", "not_recording",
                                        "not_found", "invalid_file", "already_exists", "io_error",
                                        "not_on_android", "no_applet", "applet_response_rejected", "invalid_trace",
                                        "trace_busy", "trace_output", "trace_not_found", "trace_unsupported",
                                        "trace_unmapped", "fault_unsupported", "symbols_invalid",
                                        "invalid_tracepoint", "tracepoint_unsupported", "tracepoint_unmapped"});
        frontend.handler = [this](const std::string& method, const Json& params) { return Handle(method, params); };
        return frontend;
    }
    std::mutex start_mutex;
    Control::PosixServer server;
    Worker worker;
    Bridge bridge;
    std::unique_ptr<Control::Jobs> jobs;
    std::unique_ptr<AndroidRoom> room;
    std::unique_ptr<Control::Input> input;
    std::unique_ptr<Control::Macro::Engine> macros;
    std::unique_ptr<Control::Trace> trace;

public:
    /// status.applet / applet.respond: the Kotlin applets (software keyboard) register what they show.
    Control::AppletTracker applets;

    /// The applet's own OK/Cancel, on the main thread (ControlBridge.appletRespond).
    std::string AppletRespond(std::uint64_t token, bool cancel, const std::optional<std::string>& text) {
        JNIEnv* env = Common::Android::GetEnvForThread();
        jstring jtext = text ? Common::Android::ToJString(env, *text) : nullptr;
        auto refusal = TakeString(env, static_cast<jstring>(env->CallStaticObjectMethod(
                                           bridge.type, bridge.applet_respond, static_cast<jlong>(token),
                                           cancel ? JNI_TRUE : JNI_FALSE, jtext)));
        if (jtext) {
            env->DeleteLocalRef(jtext);
        }
        return refusal == "exception" ? std::string{"The applet did not take the response."} : refusal;
    }

private:
    std::unique_ptr<Control::SettingsControl> settings;
    std::string files_root;
    AndroidRecorder recorder;
    std::unique_ptr<Control::Dispatcher> dispatcher;
    std::atomic<bool> game_job_pending{false};
};

Controller& Instance() {
    // Process lifetime: never destroyed, so the worker and server threads never outlive it.
    static auto* controller = new Controller;
    return *controller;
}

} // namespace

namespace AndroidControl {
void OnFrameDisplayed() {
    if (auto* engine = active_engine.load(std::memory_order_acquire)) {
        engine->AdvanceFrame();
    }
}
} // namespace AndroidControl

extern "C" {

JNIEXPORT jstring JNICALL Java_org_yuzu_yuzu_1emu_control_ControlBridge_nativeStart(JNIEnv* env, jclass type,
                                                                                    jstring socket_name,
                                                                                    jstring log_path,
                                                                                    jstring files_dir,
                                                                                    jint app_uid) {
    std::string error;
    const auto name = Common::Android::GetJString(env, socket_name);
    const auto log = Common::Android::GetJString(env, log_path);
    const auto files = Common::Android::GetJString(env, files_dir);
    if (app_uid < 0 ||
        !Instance().Start(env, type, name, log, files, static_cast<uid_t>(app_uid), error)) {
        return Common::Android::ToJString(env, error.empty() ? std::string{"invalid uid"} : error);
    }
    return Common::Android::ToJString(env, std::string{});
}

JNIEXPORT void JNICALL Java_org_yuzu_yuzu_1emu_control_ControlBridge_nativeAppletShow(
    JNIEnv* env, [[maybe_unused]] jclass type, jlong token, jstring fields_json, jobjectArray actions,
    jboolean accepts_text) {
    Json fields = Json::parse(Common::Android::GetJString(env, fields_json), nullptr, false);
    if (!fields.is_object()) {
        return;
    }
    std::vector<std::string> names;
    const jsize count = actions ? env->GetArrayLength(actions) : 0;
    for (jsize i = 0; i < count; ++i) {
        auto* item = static_cast<jstring>(env->GetObjectArrayElement(actions, i));
        names.push_back(Common::Android::GetJString(env, item));
        env->DeleteLocalRef(item);
    }
    const auto id = static_cast<std::uint64_t>(token);
    Instance().applets.Show(id, std::move(fields), names, accepts_text == JNI_TRUE,
                            [id](bool cancel, const std::optional<std::string>& text) {
                                return Instance().AppletRespond(id, cancel, text);
                            });
}

JNIEXPORT void JNICALL Java_org_yuzu_yuzu_1emu_control_ControlBridge_nativeAppletClear(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jclass type, jlong token) {
    Instance().applets.Clear(static_cast<std::uint64_t>(token));
}

JNIEXPORT void JNICALL Java_org_yuzu_yuzu_1emu_control_ControlBridge_nativeStop([[maybe_unused]] JNIEnv* env,
                                                                               [[maybe_unused]] jclass type) {
    Instance().Stop();
}

} // extern "C"
