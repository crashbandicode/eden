// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <unistd.h>
#endif

#include "network/adopted_socket.h"

namespace Network {

namespace {
std::atomic<std::uint64_t> g_closed{0};
} // namespace

void AdoptedSocket::Close() noexcept {
    const Native socket = Release();
    if (socket == Invalid) {
        return;
    }
#ifdef _WIN32
    closesocket(static_cast<SOCKET>(socket));
#else
    // Never retried: Linux and Android release the descriptor even when close reports EINTR, and a retry could
    // close a descriptor another thread has opened since.
    ::close(static_cast<int>(socket));
#endif
    g_closed.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t AdoptedSocket::ClosedCount() noexcept {
    return g_closed.load(std::memory_order_relaxed);
}

} // namespace Network
