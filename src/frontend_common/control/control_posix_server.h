// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sys/types.h>

#include "frontend_common/control/control_protocol.h"

namespace Control {

/// Linux/Android control endpoint: one abstract-namespace Unix socket, JSON lines as on the desktop.
/// Nothing listens unless Start is called (Android: only when the start intent asked for it). Every accepted
/// connection is checked with SO_PEERCRED; a peer whose uid is not allowed is closed before a byte is read.
/// No TCP. Requests are dispatched on the server thread; slow work goes to Jobs.
class PosixServer {
public:
    struct Options {
        std::string abstract_name;       ///< Without the leading NUL; [A-Za-z0-9._-], 1..100 characters.
        std::vector<uid_t> allowed_uids; ///< E.g. shell (2000), root (0) and the app's own uid.
        std::string log_path;            ///< Control log (JSON lines, owner-only); empty = no log.
        unsigned log_mode = 0600;        ///< File mode of the log (Android: 0640, so adb reads it).
        int idle_timeout_ms = DefaultIdleTimeoutMs;
    };
    using Handler = std::function<Json(const std::string& method, const Json& params)>;

    PosixServer() = default;
    ~PosixServer();
    PosixServer(const PosixServer&) = delete;
    PosixServer& operator=(const PosixServer&) = delete;

    /// Binds and starts the server thread. Fails (and listens nowhere) when the name is taken or invalid.
    bool Start(Options options, Handler handler, std::string& error);
    void Stop();
    [[nodiscard]] bool Active() const { return active.load(); }
    [[nodiscard]] int IdleTimeoutMs() const { return options.idle_timeout_ms; }
    /// Appends one line to the control log (adds time fields). Thread-safe.
    void Log(Json event);

    [[nodiscard]] static bool ValidName(const std::string& name);

private:
    struct Client;
    void Run();
    bool PeerAllowed(int fd) const;
    /// Returns false when the connection must be closed.
    bool ReadFrom(Client& client);
    bool Send(Client& client, const Json& response);

    Options options;
    Handler handler;
    int listener{-1};
    int wake[2]{-1, -1};
    std::thread thread;
    std::atomic<bool> active{false};
    std::mutex log_mutex;
    std::FILE* log{};
    long long started_ms{};
};

} // namespace Control
