// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Eden's control socket on Android (CONTROL_PROTOCOL.md): the desktop's JSON lines and method names over an
// abstract-namespace Unix socket that adb forwards. Off unless ControlBridge.startFromIntent saw the start extra.
// Peers other than the shell user (adbd), root and this app are closed unread. The protocol, job model and room
// policy are the shared Qt-free ones (src/frontend_common/control); this file binds them to the Android frontend.
// room.* never log a code: the server logs their method and error code only, and nothing here logs at all.

#include <jni.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/core.h"
#include "frontend_common/control/control_dispatcher.h"
#include "frontend_common/control/control_input.h"
#include "frontend_common/control/control_jobs.h"
#include "frontend_common/control/control_posix_server.h"
#include "frontend_common/control/control_room.h"
#include "jni/control/android_control.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_util.h"
#include "jni/native.h"

import common.android;
import common.scm;
import common.settings;

namespace {

using Control::Json;

constexpr uid_t RootUid = 0;
constexpr uid_t ShellUid = 2000; // AID_SHELL: adbd, which carries `adb forward`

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

class Controller {
public:
    bool Start(JNIEnv* env, jclass type, const std::string& name, const std::string& log_path, uid_t app_uid,
               std::string& error) {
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
                for (;;) {
                    std::this_thread::sleep_for(std::chrono::milliseconds{Control::Input::ExpiryIntervalMs});
                    input->Expire();
                }
            }).detach();
            dispatcher = std::make_unique<Control::Dispatcher>(
                *jobs, [this]() -> Control::RoomControl* { return room.get(); }, Frontend());
        }
        Control::PosixServer::Options options;
        options.abstract_name = name;
        options.allowed_uids = {RootUid, ShellUid, app_uid};
        options.log_path = log_path;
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
        if (env->ExceptionCheck() || !resolved.load_game || !resolved.game_path || !resolved.game_menu ||
            !resolved.room_create || !resolved.room_join || !resolved.room_leave || !resolved.room_leave_pending) {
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
                    {"commit", Common::g_scm_rev},
                    {"modal", false},
                    {"program_id", program_id},
                    {"applet", nullptr}};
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

    /// status and game.*; ping, schema, jobs.* and room.* are the shared Dispatcher's.
    Json Handle(const std::string& method, const Json& params) {
        if (method == "status") {
            return Control::Success(Status());
        }
        if (method.starts_with("game.")) {
            return Game(method, params);
        }
        if (method.starts_with("input.")) {
            return input->Handle(method, params);
        }
        return Control::Error("unknown_method", "Unknown emulator control method");
    }

    Control::Dispatcher::Frontend Frontend() {
        Control::Dispatcher::Frontend frontend;
        frontend.platform = "android";
        frontend.methods = Json::array({"status", "game.load", "game.pause", "game.resume", "game.stop", "input.schema",
                                         "input.state", "input.button", "input.stick", "input.motion", "input.touch",
                                         "input.trigger", "input.ring", "input.reset"});
        frontend.params = {
            {"game.load", "{path: a game of Eden's game list, by its listed path or program id (hex)} -> job; "
                          "launches it as a tap in the list does; the job ends once the game is powered on; "
                          "follow status.loading_complete"},
            {"game.pause", "{} -> job; the in-game menu's Pause"},
            {"game.resume", "{} -> job; the in-game menu's Resume"},
            {"game.stop", "{} -> job; the in-game menu's Exit, without a prompt; ends once emulation stopped"},
            {"input.button", "{player:0,button:a | buttons:[l,r],state:press|release|tap,duration_ms:100,"
                             "lease_ms:1000}; buttons = one atomic chord; see input.schema"}};
        frontend.errors = Json::array({"invalid_path", "no_game", "game_loaded", "load_failed", "timeout"});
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
    std::unique_ptr<Control::Dispatcher> dispatcher;
    std::atomic<bool> game_job_pending{false};
};

Controller& Instance() {
    // Process lifetime: never destroyed, so the worker and server threads never outlive it.
    static auto* controller = new Controller;
    return *controller;
}

} // namespace

extern "C" {

JNIEXPORT jstring JNICALL Java_org_yuzu_yuzu_1emu_control_ControlBridge_nativeStart(JNIEnv* env, jclass type,
                                                                                    jstring socket_name,
                                                                                    jstring log_path,
                                                                                    jint app_uid) {
    std::string error;
    const auto name = Common::Android::GetJString(env, socket_name);
    const auto log = Common::Android::GetJString(env, log_path);
    if (app_uid < 0 ||
        !Instance().Start(env, type, name, log, static_cast<uid_t>(app_uid), error)) {
        return Common::Android::ToJString(env, error.empty() ? std::string{"invalid uid"} : error);
    }
    return Common::Android::ToJString(env, std::string{});
}

JNIEXPORT void JNICALL Java_org_yuzu_yuzu_1emu_control_ControlBridge_nativeStop([[maybe_unused]] JNIEnv* env,
                                                                               [[maybe_unused]] jclass type) {
    Instance().Stop();
}

} // extern "C"
