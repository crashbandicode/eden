// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The Android frontend's control stack without Android: the shared PosixServer, Jobs, Dispatcher and room policy
// (src/frontend_common/control) with a stand-in room, like the Qt fixture's. tests/control/test_posix_control.py runs
// the desktop's room contract against it, plus the peer check and limits of the POSIX server.
//
//   eden-control-posix-fixture --control-socket @NAME [--control-log PATH] [--allow-uid UID]...
// Without --allow-uid only the caller's own uid is allowed (the app's own uid on Android).

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <functional>
#include <string>
#include <vector>

#include <pthread.h>
#include <unistd.h>

#include "frontend_common/control/control_applet.h"
#include "frontend_common/control/control_dispatcher.h"
#include "frontend_common/control/control_posix_server.h"
#include "frontend_common/control/control_recording.h"
#include "frontend_common/control/macro_file.h"

namespace {

using Control::Json;
using Role = Control::RoomSnapshot::Role;

constexpr const char* FixtureCode = "K7QM-4XRP";

/// The code field's rule as the adapter applies it: Crockford Base32, any case, hyphen or space, O/I/L as 0/1.
std::string Canonical(std::string text) {
    std::string out;
    for (char c : text) {
        if (c == '-' || c == ' ') {
            continue;
        }
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
        if (c == 'O') {
            c = '0';
        } else if (c == 'I' || c == 'L') {
            c = '1';
        }
        static const std::string alphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
        if (alphabet.find(c) == std::string::npos) {
            return {};
        }
        out.push_back(c);
    }
    return out.size() == 8 ? out : std::string{};
}

class FixtureRoom final : public Control::RoomControl {
public:
    Control::RoomSnapshot Snapshot() override {
        std::scoped_lock lock{mutex};
        Control::RoomSnapshot room;
        room.role = role;
        room.hold = hold;
        if (role == Role::Creator) {
            room.members = 1;
            room.capacity = 8;
            room.attaching = 0;
            room.admission = admission;
            if (admission == "open") {
                room.code = FixtureCode;
                room.seconds_left = seconds_left;
            }
            room.new_code = admission == "ended" || (!room.code.empty() && seconds_left <= 290);
        } else if (role == Role::Guest) {
            room.members = 2;
            room.capacity = 8;
        }
        return room;
    }

    bool ValidCode(const std::string& code) override {
        return !Canonical(code).empty();
    }

    Json Create() override {
        {
            std::scoped_lock lock{mutex};
            if (!hold.empty()) {
                return Control::RoomRefusal(hold);
            }
            role = Role::Creator;
            admission = "open";
            seconds_left = 299;
            label = FixtureCode;
            line = std::string{"Room code: "} + FixtureCode + " - 4:59 - waiting for players";
        }
        return Control::Success(Control::RoomStatus(Snapshot()));
    }

    Json Join(const std::string& code) override {
        {
            std::scoped_lock lock{mutex};
            const auto canonical = Canonical(code);
            input = canonical.substr(0, 4) + "-" + canonical.substr(4); // the field's display form
            if (!hold.empty()) {
                return Control::RoomRefusal(hold);
            }
            role = Role::Joining;
        }
        return Control::Success(Control::RoomStatus(Snapshot()));
    }

    Json Leave() override {
        {
            std::scoped_lock lock{mutex};
            role = Role::None;
            admission.clear();
            label.clear();
            line.clear();
        }
        return Control::Success(Control::RoomStatus(Snapshot()));
    }

    Json Fixture(const Json& params, bool& attached) {
        const auto action = params.value("action", std::string{});
        std::scoped_lock lock{mutex};
        if (action == "detach") {
            attached = false;
        } else if (action == "age") {
            seconds_left = 290;
        } else if (action == "expire") {
            admission = "ended";
            label.clear();
        } else if (action == "hand_over") {
            admission = "closed";
            label.clear();
        } else if (action == "admit") {
            role = Role::Guest;
        } else if (action == "hold") {
            hold = params.value("reason", std::string{});
        } else if (action == "peek") {
            return Control::Success(Json{{"label", label}, {"status", line}, {"input", input}});
        } else {
            return Control::Error("invalid_params", "Unknown fixture room action");
        }
        return Control::Success();
    }

private:
    std::mutex mutex;
    Role role = Role::None;
    std::string admission;
    int seconds_left = 299;
    std::string hold;
    std::string label;
    std::string line;
    std::string input;
};

class Worker {
public:
    Worker() : thread{[this] { Run(); }} {}
    ~Worker() {
        {
            std::scoped_lock lock{mutex};
            stopping = true;
        }
        ready.notify_one();
        thread.join();
    }
    void Post(std::function<void()> task) {
        {
            std::scoped_lock lock{mutex};
            tasks.push_back(std::move(task));
        }
        ready.notify_one();
    }

private:
    void Run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock{mutex};
                ready.wait(lock, [this] { return stopping || !tasks.empty(); });
                if (tasks.empty()) {
                    return;
                }
                task = std::move(tasks.front());
                tasks.pop_front();
            }
            task();
        }
    }

    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::function<void()>> tasks;
    bool stopping = false;
    std::thread thread;
};

} // namespace

int main(int argc, char** argv) {
    std::string name;
    std::string log_path;
    std::vector<uid_t> allowed;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string key = argv[i];
        const std::string value = argv[i + 1];
        if (key == "--control-socket") {
            name = value.starts_with("@") ? value.substr(1) : value;
        } else if (key == "--control-log") {
            log_path = value;
        } else if (key == "--allow-uid") {
            allowed.push_back(static_cast<uid_t>(std::strtoul(value.c_str(), nullptr, 10)));
        } else {
            std::cerr << "unknown option\n";
            return 2;
        }
    }
    if (allowed.empty()) {
        allowed.push_back(::getuid());
    }

    // Block the stop signals before any thread starts, then wait for one of them on this thread.
    sigset_t stop;
    sigemptyset(&stop);
    sigaddset(&stop, SIGTERM);
    sigaddset(&stop, SIGINT);
    pthread_sigmask(SIG_BLOCK, &stop, nullptr);

    Control::PosixServer server;
    auto worker = std::make_unique<Worker>();
    Control::Jobs jobs{[&worker](std::function<void()> task) { worker->Post(std::move(task)); },
                       [&server](const Json& event) { server.Log(event); }};
    FixtureRoom room;
    Control::RecordingState recording;
    Control::AppletTracker applets;
    applets.frame = [] { return std::int64_t{0}; };
    Json last_response;
    std::atomic<bool> attached{true};
    Control::Dispatcher::Frontend frontend;
    frontend.platform = "fixture";
    frontend.methods = Json::array({"status", "fixture.room", "recording.start", "recording.stop", "recording.status",
                                       "fixture.macro_roundtrip", "fixture.applet", "applet.respond"});
    frontend.handler = [&](const std::string& method, const Json& params) -> Json {
        if (method == "status") {
            return Control::Success(Json{{"ready", true}, {"powered_on", false}, {"running", false}});
        }
        if (method == "applet.respond") {
            return applets.Respond(params);
        }
        if (method == "fixture.applet") {
            // A stand-in keyboard: show (kind, cancel?, refuse?), clear, or read the last response.
            const auto action = params.value("action", std::string{});
            if (action == "show") {
                std::vector<std::string> actions{"ok"};
                if (params.value("cancel", true)) {
                    actions.push_back("cancel");
                }
                const bool refuse = params.value("refuse", false);
                applets.Show(7, Json{{"kind", params.value("kind", std::string{"software_keyboard"})}, {"mode", "normal"}},
                             actions, true, [&last_response, refuse](bool cancel, const std::optional<std::string>& text) {
                                 if (refuse) {
                                     return std::string{"The text does not satisfy this keyboard's character or length restrictions."};
                                 }
                                 last_response = Json{{"cancel", cancel}, {"text", text ? Json(*text) : Json(nullptr)}};
                                 return std::string{};
                             });
            } else if (action == "clear") {
                applets.Clear(7);
            } else if (action == "last") {
                return Control::Success(Json{{"last", last_response}, {"status", applets.Status()}});
            } else {
                return Control::Error("invalid_params", "Unknown fixture applet action");
            }
            return Control::Success();
        }
        if (method == "fixture.macro_roundtrip") {
            // The shared macro codec: load a file and save it again (no overwrite).
            Control::Macro::Document document;
            std::string error;
            if (!Control::Macro::Load(params.value("path", std::string{}), document, error) ||
                !Control::Macro::Save(params.value("out", std::string{}), document, error)) {
                return Control::Error("invalid_file", error);
            }
            return Control::Success(Json{{"events", document.events.size()}, {"markers", document.markers.size()}});
        }
        if (method == "recording.start") {
            // The shared request rules with a stand-in recorder (no game, no encoder).
            const auto parsed = Control::ParseRecordingStart(params);
            if (const auto* message = std::get_if<std::string>(&parsed)) {
                return Control::Error("recording_failed", *message);
            }
            const auto& request = std::get<Control::RecordingRequest>(parsed);
            recording = {};
            recording.state = "recording";
            recording.path = request.path;
            recording.format = request.format == Control::RecordingRequest::Format::Mp4 ? "mp4" : "gif";
            recording.encoder = "fixture";
            recording.take_id = request.take_id;
            recording.duration_ms = request.duration_ms;
            recording.fps = request.fps;
            recording.width = request.width;
            return Control::Success(Control::RecordingStatus(recording));
        }
        if (method == "recording.stop") {
            if (recording.state == "recording") {
                recording.state = "finished";
            }
            return Control::Success(Control::RecordingStatus(recording));
        }
        if (method == "recording.status") {
            return Control::Success(Control::RecordingStatus(recording));
        }
        if (method == "fixture.room") {
            bool keep = attached.load();
            auto result = room.Fixture(params, keep);
            attached = keep;
            return result;
        }
        return Control::Error("unknown_method", "Unknown emulator control method");
    };
    if (const char* idle = std::getenv("EDEN_CONTROL_IDLE_TIMEOUT_MS")) {
        frontend.idle_timeout_ms = std::atoi(idle);
    }
    Control::Dispatcher dispatcher{
        jobs, [&]() -> Control::RoomControl* { return attached.load() ? &room : nullptr; }, frontend};

    Control::PosixServer::Options options;
    options.abstract_name = name;
    options.allowed_uids = allowed;
    options.log_path = log_path;
    options.idle_timeout_ms = frontend.idle_timeout_ms;
    std::string error;
    if (!server.Start(options, [&](const std::string& method, const Json& params) {
            return dispatcher.Handle(method, params);
        }, error)) {
        std::cerr << "control socket: " << error << "\n";
        return 1;
    }
    int received = 0;
    sigwait(&stop, &received);
    server.Stop();
    worker.reset();
    return 0;
}
