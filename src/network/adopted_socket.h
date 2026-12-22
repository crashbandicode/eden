// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// R644: the bound UDP socket the P2P adapter used for the DHT, the punch and the secure handshake, handed over to the
// room's ENet host as it is. The port is never closed and bound again, so no datagram that reaches it in between is
// lost or answered with ICMP port unreachable.
//
// A move-only owner of that socket. It closes the socket exactly once (closesocket on Windows, close elsewhere)
// unless the socket was released into ENet, which then closes it in enet_host_destroy. Plain header (not part of the
// network module), so the p2p library and the frontends can carry one without importing the module.

#pragma once

#include <cstdint>
#include <utility>

namespace Network {

class AdoptedSocket {
public:
    /// A native socket as the adapter ABI carries it: a POSIX file descriptor or a Winsock SOCKET, as uintptr_t.
    using Native = std::uintptr_t;
    /// No socket. Matches the adapter's untouched output and Winsock's INVALID_SOCKET; 0 is a valid socket.
    static constexpr Native Invalid = UINTPTR_MAX;

    AdoptedSocket() noexcept = default;
    /// Takes ownership of `native` (Invalid: an empty owner).
    explicit AdoptedSocket(Native native_) noexcept : native{native_} {}
    ~AdoptedSocket() {
        Close();
    }

    AdoptedSocket(const AdoptedSocket&) = delete;
    AdoptedSocket& operator=(const AdoptedSocket&) = delete;
    AdoptedSocket(AdoptedSocket&& other) noexcept : native{other.Release()} {}
    AdoptedSocket& operator=(AdoptedSocket&& other) noexcept {
        if (this != &other) {
            Close();
            native = other.Release();
        }
        return *this;
    }

    bool Valid() const noexcept {
        return native != Invalid;
    }
    explicit operator bool() const noexcept {
        return Valid();
    }
    Native Get() const noexcept {
        return native;
    }
    /// Gives up ownership without closing (the new owner, e.g. ENet, closes it). The owner is empty afterwards.
    [[nodiscard]] Native Release() noexcept {
        return std::exchange(native, Invalid);
    }
    /// Closes an owned socket once; nothing for an empty owner. The owner is empty afterwards.
    void Close() noexcept;

    /// Tests: how many sockets owners in this process have closed (ENet's own closes are not counted).
    static std::uint64_t ClosedCount() noexcept;

private:
    Native native = Invalid;
};

} // namespace Network
