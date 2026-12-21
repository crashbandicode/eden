// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <mutex>
#include <system_error>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "network/p2p/bootstrap_dns.h"

namespace Network::P2P {

namespace {

std::uint64_t SteadyMs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

} // namespace

struct BootstrapResolver::Shared {
    std::mutex mutex;
    std::vector<Answer> finished; ///< Answers not yet taken.
};

BootstrapResolver::~BootstrapResolver() = default; // helpers keep `shared` alive on their own

std::size_t BootstrapResolver::Start(const std::vector<std::string>& names, std::uint64_t timeout_ms) {
    shared = std::make_shared<Shared>();
    total = names.size();
    reported.assign(total, false);
    reported_count = 0;
    start_ms = SteadyMs();
    deadline_ms = start_ms + timeout_ms;
    std::size_t started = 0;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto& entry = names[i];
        const auto colon = entry.rfind(':');
        if (colon == std::string::npos || colon == 0 || colon + 1 == entry.size()) {
            std::lock_guard lock{shared->mutex};
            shared->finished.push_back(Answer{i, false, 0, {}});
            continue;
        }
        std::string host = entry.substr(0, colon);
        std::string service = entry.substr(colon + 1);
        try {
            std::thread([state = shared, i, host = std::move(host), service = std::move(service),
                         begin = start_ms] {
#ifdef _WIN32
                // Reference-counted: keeps Winsock up for this helper even if the session has already ended.
                WSADATA wsa{};
                const bool wsa_ok = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#endif
                addrinfo hints{};
                hints.ai_family = AF_INET;
                hints.ai_socktype = SOCK_DGRAM;
                addrinfo* result = nullptr;
                Answer answer;
                answer.index = i;
                answer.ok = getaddrinfo(host.c_str(), service.c_str(), &hints, &result) == 0;
                if (answer.ok) {
                    for (addrinfo* ai = result; ai && answer.addresses.size() < MaxPerName; ai = ai->ai_next) {
                        if (ai->ai_family == AF_INET && ai->ai_addrlen >= sizeof(sockaddr_in)) {
                            const auto* sin = reinterpret_cast<const sockaddr_in*>(ai->ai_addr);
                            answer.addresses.push_back(
                                Endpoint{ntohl(sin->sin_addr.s_addr), ntohs(sin->sin_port)});
                        }
                    }
                    freeaddrinfo(result);
                }
#ifdef _WIN32
                if (wsa_ok) {
                    WSACleanup();
                }
#endif
                answer.ms = SteadyMs() - begin;
                std::lock_guard lock{state->mutex};
                state->finished.push_back(std::move(answer));
            }).detach();
            ++started;
        } catch (const std::system_error&) {
            std::lock_guard lock{shared->mutex};
            shared->finished.push_back(Answer{i, false, 0, {}}); // no thread available: a failed lookup
        }
    }
    return started;
}

std::vector<BootstrapResolver::Answer> BootstrapResolver::Take() {
    std::vector<Answer> out;
    if (!shared) {
        return out;
    }
    {
        std::lock_guard lock{shared->mutex};
        out.swap(shared->finished);
    }
    // Keep the first answer per name only, and only answers inside the deadline.
    std::erase_if(out, [&](const Answer& a) {
        if (a.index >= total || reported[a.index] || a.ms > deadline_ms - start_ms) {
            return true;
        }
        reported[a.index] = true;
        ++reported_count;
        return false;
    });
    const auto now = SteadyMs();
    if (now >= deadline_ms) {
        for (std::size_t i = 0; i < total; ++i) {
            if (!reported[i]) {
                reported[i] = true;
                ++reported_count;
                out.push_back(Answer{i, false, now - start_ms, {}});
            }
        }
    }
    return out;
}

bool BootstrapResolver::Done() const {
    return reported_count == total;
}

} // namespace Network::P2P
