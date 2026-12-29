// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef _GNU_SOURCE
#define _GNU_SOURCE // struct ucred
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <exception>
#include <list>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "frontend_common/control/control_posix_server.h"

namespace Control {

namespace {
long long NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string UtcNow() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto seconds = system_clock::to_time_t(now);
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
    std::tm tm{};
    gmtime_r(&seconds, &tm);
    char text[40];
    std::snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, static_cast<int>(ms));
    return text;
}
} // namespace

struct PosixServer::Client {
    int fd{-1};
    std::string buffer;
    long long last_activity_ms{};
};

PosixServer::~PosixServer() {
    Stop();
}

bool PosixServer::ValidName(const std::string& name) {
    if (name.empty() || name.size() > 100) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
               c == '_' || c == '-';
    });
}

bool PosixServer::Start(Options options_, Handler handler_, std::string& error) {
    if (active.load()) {
        error = "already listening";
        return false;
    }
    if (!ValidName(options_.abstract_name)) {
        error = "invalid socket name";
        return false;
    }
    if (options_.allowed_uids.empty()) {
        error = "no allowed peer";
        return false;
    }
    options = std::move(options_);
    handler = std::move(handler_);

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error = "socket failed";
        return false;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    // Abstract namespace: a leading NUL, no file, gone with the process.
    std::memcpy(address.sun_path + 1, options.abstract_name.data(), options.abstract_name.size());
    const auto length =
        static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + options.abstract_name.size());
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&address), length) != 0) {
        // Taken: never share or steal the name.
        ::close(fd);
        error = "socket name in use";
        return false;
    }
    if (::listen(fd, 8) != 0 || ::pipe2(wake, O_CLOEXEC | O_NONBLOCK) != 0) {
        ::close(fd);
        error = "listen failed";
        return false;
    }
    listener = fd;
    if (!options.log_path.empty()) {
        const int log_fd = ::open(options.log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, static_cast<mode_t>(options.log_mode));
        if (log_fd >= 0) {
            ::fchmod(log_fd, static_cast<mode_t>(options.log_mode));
            log = ::fdopen(log_fd, "a");
            if (!log) {
                ::close(log_fd);
            }
        }
    }
    started_ms = NowMs();
    active = true;
    thread = std::thread([this] { Run(); });
    return true;
}

void PosixServer::Stop() {
    if (!active.exchange(false)) {
        return;
    }
    const char byte = 0;
    [[maybe_unused]] const auto written = ::write(wake[1], &byte, 1);
    if (thread.joinable()) {
        thread.join();
    }
    ::close(listener);
    ::close(wake[0]);
    ::close(wake[1]);
    listener = wake[0] = wake[1] = -1;
    std::scoped_lock lock{log_mutex};
    if (log) {
        std::fclose(log);
        log = nullptr;
    }
}

void PosixServer::Log(Json event) {
    std::scoped_lock lock{log_mutex};
    if (!log) {
        return;
    }
    struct stat info{};
    if (::fstat(::fileno(log), &info) == 0 && static_cast<std::size_t>(info.st_size) >= MaxLog) {
        std::fclose(log);
        log = nullptr;
        const auto& path = options.log_path;
        std::remove((path + ".3").c_str());
        for (int i = 2; i >= 1; --i) {
            std::rename((path + "." + std::to_string(i)).c_str(), (path + "." + std::to_string(i + 1)).c_str());
        }
        std::rename(path.c_str(), (path + ".1").c_str());
        const int log_fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, static_cast<mode_t>(options.log_mode));
        if (log_fd < 0 || !(log = ::fdopen(log_fd, "a"))) {
            if (log_fd >= 0) {
                ::close(log_fd);
            }
            return;
        }
    }
    event["time"] = UtcNow();
    event["elapsed_ms"] = NowMs() - started_ms;
    const auto line = event.dump(-1, ' ', false, Json::error_handler_t::replace);
    std::fprintf(log, "%s\n", line.c_str());
    std::fflush(log);
}

bool PosixServer::PeerAllowed(int fd) const {
    ucred credentials{};
    socklen_t size = sizeof(credentials);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &size) != 0 || size != sizeof(credentials)) {
        return false;
    }
    return std::find(options.allowed_uids.begin(), options.allowed_uids.end(), credentials.uid) !=
           options.allowed_uids.end();
}

bool PosixServer::Send(Client& client, const Json& response) {
    const auto bytes = Serialize(response);
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const auto n = ::send(client.fd, bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            Log(Json{{"event", "connection_backpressure"}});
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

bool PosixServer::ReadFrom(Client& client) {
    if (client.buffer.size() <= MaxRequest && client.buffer.find('\n') == std::string::npos) {
        char chunk[65536];
        const auto room = std::min(sizeof(chunk), MaxRequest + 1 - client.buffer.size());
        const auto n = ::recv(client.fd, chunk, room, MSG_DONTWAIT);
        if (n == 0) {
            return false;
        }
        if (n < 0) {
            return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
        }
        client.buffer.append(chunk, static_cast<std::size_t>(n));
        client.last_activity_ms = NowMs();
    }
    for (int count = 0; count < RequestsPerRead; ++count) {
        const auto newline = client.buffer.find('\n');
        if (newline == std::string::npos) {
            if (client.buffer.size() > MaxRequest) {
                Send(client, Error("request_too_large", "Request exceeds 1 MiB"));
                return false;
            }
            return true;
        }
        const std::string line = client.buffer.substr(0, newline);
        client.buffer.erase(0, newline + 1);
        auto parsed = ParseRequest(line);
        if (auto* failure = std::get_if<Json>(&parsed)) {
            if (!Send(client, *failure)) {
                return false;
            }
            continue;
        }
        const auto& request = std::get<Request>(parsed);
        Log(RequestLogLine(request));
        Json response;
        try {
            response = handler(request.method, request.params);
        } catch (const std::exception& exception) {
            response = ExceptionReply(request.method, exception.what());
        } catch (...) {
            response = ExceptionReply(request.method, nullptr);
        }
        SetId(response, request.id);
        Log(ReplyLogLine(request, response));
        if (!Send(client, response)) {
            return false;
        }
    }
    return true;
}

void PosixServer::Run() {
    std::list<Client> clients;
    const auto close_client = [&](std::list<Client>::iterator it) {
        ::close(it->fd);
        return clients.erase(it);
    };
    while (active.load()) {
        std::vector<pollfd> fds;
        fds.push_back({wake[0], POLLIN, 0});
        fds.push_back({listener, POLLIN, 0});
        bool pending = false;
        for (const auto& client : clients) {
            fds.push_back({client.fd, POLLIN, 0});
            pending = pending || client.buffer.find('\n') != std::string::npos;
        }
        const int ready = ::poll(fds.data(), fds.size(), pending ? 0 : 100);
        if (ready < 0 && errno != EINTR) {
            break;
        }
        if (fds[0].revents) {
            break;
        }
        if (fds[1].revents & POLLIN) {
            const int fd = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd >= 0) {
                if (!PeerAllowed(fd)) {
                    // Closed unread; the line names no uid.
                    Log(Json{{"event", "peer_refused"}});
                    ::close(fd);
                } else if (static_cast<int>(clients.size()) >= MaxConnections) {
                    Log(Json{{"event", "connection_refused"}, {"open", clients.size()}});
                    ::close(fd);
                } else {
                    timeval timeout{5, 0};
                    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
                    clients.push_back(Client{fd, {}, NowMs()});
                }
            }
        }
        std::size_t index = 2;
        for (auto it = clients.begin(); it != clients.end();) {
            const short revents = index < fds.size() && fds[index].fd == it->fd ? fds[index].revents : 0;
            ++index;
            const bool readable = (revents & (POLLIN | POLLHUP | POLLERR)) != 0;
            const bool has_line = it->buffer.find('\n') != std::string::npos;
            if ((readable || has_line) && !ReadFrom(*it)) {
                it = close_client(it);
                continue;
            }
            if (NowMs() - it->last_activity_ms > options.idle_timeout_ms) {
                Log(Json{{"event", "connection_idle"}});
                it = close_client(it);
                continue;
            }
            ++it;
        }
    }
    for (auto it = clients.begin(); it != clients.end();) {
        it = close_client(it);
    }
}

} // namespace Control
