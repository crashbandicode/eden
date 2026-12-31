// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A raw-datagram hook on a room's ENet socket (direct connections only). ENet calls ENetHost::intercept on its
// service thread for every received datagram before parsing it; this lets the punched port keep answering the
// peer's late handshake PROBEs after the hand-off to ENet. Ordinary rooms never set one.
//
// Plain header (not part of the network module) so the p2p library can supply a responder without importing the
// module. The registry part needs enet.h and is only for room.cpp / room_member.cpp (EDEN_RAW_INTERCEPT_ENET).

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace Network {

struct RawIntercept {
    /// Called on the ENet service thread before ENet parses the datagram (ip/port in host order). Returns true to
    /// consume it. May point *reply / *reply_size at bytes owned by `context` to send back to the sender on the same
    /// socket. Must not throw, block or allocate.
    using DatagramFn = bool (*)(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                                std::size_t size, const std::uint8_t** reply, std::size_t* reply_size) noexcept;
    /// Result of sending the reply (true when the whole datagram was sent).
    using SentFn = void (*)(void* context, bool ok) noexcept;
    /// Called on each service-loop pass, also without traffic, so an expiry does not depend on datagrams.
    using IdleFn = void (*)(void* context) noexcept;

    DatagramFn on_datagram = nullptr;
    SentFn on_sent = nullptr;
    IdleFn on_idle = nullptr;
    IdleFn on_admitted = nullptr;
    std::shared_ptr<void> context; ///< Keeps the responder alive while installed.

    /// One already charged, best-effort datagram after the service thread flushes gameplay.
    struct Spare {
        std::uint32_t ip{};
        std::uint16_t port{};
        std::array<std::uint8_t, 256> bytes;
        std::size_t size{};
    };
    void (*on_spare)(void*, Spare&) noexcept = nullptr;

    /// 0.3.2 admission tunnel (admission_tunnel.h): tried before on_datagram. Returns -1 when the datagram is not the
    /// tunnel's, 0 when it was the tunnel's and is dropped (forged, repeated or foreign: never the end of the
    /// connection), or 1 when it opened: *written bytes of the room's own ENet datagram in out, which ENet then
    /// handles as if it came from (*from_ip, *from_port) (host order). out is never ENet's own receive buffer.
    using TunnelFn = int (*)(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                             std::size_t size, std::uint8_t* out, std::size_t capacity, std::size_t* written,
                             std::uint32_t* from_ip, std::uint16_t* from_port) noexcept;
    TunnelFn on_tunnel = nullptr;

    explicit operator bool() const {
        return on_datagram != nullptr && context != nullptr;
    }
};

} // namespace Network

#ifdef EDEN_RAW_INTERCEPT_ENET
#include <mutex>
#include <utility>

#include <enet/enet.h>

#include "network/datagram_inbox.h"

namespace Network::RawInterceptRegistry {

// At most a room server and a member client per process use this (plus tests): a small fixed table.
struct Entry {
    ENetHost* host = nullptr;
    RawIntercept intercept;
    /// E2: datagrams from the inbox's sender go there for an older ENet host on the same socket (before the hook).
    std::shared_ptr<DatagramInbox> divert;
};
inline std::mutex g_mutex;
inline std::array<Entry, 8> g_entries;

/// Copies the hook for `host` (no network I/O under the lock).
inline RawIntercept Find(ENetHost* host) {
    std::lock_guard lock{g_mutex};
    for (const auto& e : g_entries) {
        if (e.host == host) {
            return e.intercept;
        }
    }
    return {};
}

inline std::shared_ptr<DatagramInbox> FindDivert(ENetHost* host) {
    std::lock_guard lock{g_mutex};
    for (const auto& e : g_entries) {
        if (e.host == host) {
            return e.divert;
        }
    }
    return {};
}

inline int ENET_CALLBACK Trampoline(ENetHost* host, ENetEvent* event) noexcept try {
    const auto divert = FindDivert(host);
    if (divert && !divert->TunnelOnly() && ENET_NET_TO_HOST_32(host->receivedAddress.host) == divert->FromIp() &&
        host->receivedAddress.port == divert->FromPort()) {
        (void)divert->Push(host->receivedData, host->receivedDataLength); // a drop is counted there
        if (event != nullptr) {
            event->type = ENET_EVENT_TYPE_NONE;
        }
        return 1;
    }
    const RawIntercept hook = Find(host);
    if (!hook) {
        return 0;
    }
    if (hook.on_tunnel) {
        // 0.3.2: the room's ENet datagram inside a member's tunnel is opened and handled in this same pass (no added
        // wait), as if the room had sent it; anything else of the tunnel's is dropped here.
        static thread_local std::array<std::uint8_t, ENET_PROTOCOL_MAXIMUM_MTU> opened;
        std::size_t written = 0;
        std::uint32_t from_ip = 0;
        std::uint16_t from_port = 0;
        const int tunneled = hook.on_tunnel(hook.context.get(), ENET_NET_TO_HOST_32(host->receivedAddress.host),
                                            host->receivedAddress.port, host->receivedData,
                                            host->receivedDataLength, opened.data(), opened.size(), &written,
                                            &from_ip, &from_port);
        if (tunneled >= 0) {
            if (tunneled > 0 && divert && from_ip == divert->FromIp() && from_port == divert->FromPort()) {
                (void)divert->Push(opened.data(), written); // the old room's, never the new connection's
            } else if (tunneled > 0 && written != 0 && written <= opened.size()) {
                ENetAddress from{};
                from.host = ENET_HOST_TO_NET_32(from_ip);
                from.port = from_port;
                (void)enet_host_inject(host, &from, opened.data(), written); // events queue for this service
            }
            if (event != nullptr) {
                event->type = ENET_EVENT_TYPE_NONE;
            }
            return 1;
        }
    }
    const std::uint8_t* reply = nullptr;
    std::size_t reply_size = 0;
    const bool consume =
        hook.on_datagram(hook.context.get(), ENET_NET_TO_HOST_32(host->receivedAddress.host),
                         host->receivedAddress.port, host->receivedData, host->receivedDataLength, &reply,
                         &reply_size);
    if (reply != nullptr && reply_size != 0) {
        ENetBuffer buffer;
        buffer.data = const_cast<std::uint8_t*>(reply);
        buffer.dataLength = reply_size;
        const int sent = enet_socket_send(host->socket, &host->receivedAddress, &buffer, 1);
        if (hook.on_sent) {
            hook.on_sent(hook.context.get(), sent == static_cast<int>(reply_size));
        }
    }
    if (consume && event != nullptr) {
        event->type = ENET_EVENT_TYPE_NONE;
    }
    return consume ? 1 : 0;
} catch (...) {
    return -1; // No exception crosses the ENet C callback boundary.
}

/// Installs the hook on `host` before its first service. Returns false when the table is full (then nothing is
/// installed and the room behaves as an ordinary one).
inline bool Install(ENetHost* host, RawIntercept intercept) {
    if (host == nullptr || !intercept) {
        return false;
    }
    std::unique_lock lock{g_mutex};
    Entry* slot = nullptr;
    for (auto& e : g_entries) {
        if (e.host == host) {
            slot = &e;
            break;
        }
        if (slot == nullptr && e.host == nullptr) {
            slot = &e;
        }
    }
    if (slot == nullptr) {
        return false;
    }
    RawIntercept old = std::exchange(slot->intercept, std::move(intercept));
    slot->host = host;
    host->intercept = &Trampoline;
    lock.unlock(); // the replaced responder is released outside the lock
    return true;
}

/// Removes the hook for `host` (safe from any thread; a running callback keeps its own copy alive).
inline void Remove(ENetHost* host) {
    if (host == nullptr) {
        return;
    }
    RawIntercept old;
    std::shared_ptr<DatagramInbox> old_divert;
    {
        std::lock_guard lock{g_mutex};
        for (auto& e : g_entries) {
            if (e.host == host) {
                old = std::exchange(e.intercept, {});
                old_divert = std::exchange(e.divert, {});
                e.host = nullptr;
            }
        }
    }
}

/// E2: sends `host`'s datagrams from the inbox's sender to the inbox (before any hook), until RemoveDivert or
/// Remove. False when the table is full. `host` must not have been serviced with another intercept.
inline bool InstallDivert(ENetHost* host, std::shared_ptr<DatagramInbox> inbox) {
    if (host == nullptr || !inbox) {
        return false;
    }
    std::unique_lock lock{g_mutex};
    Entry* slot = nullptr;
    for (auto& e : g_entries) {
        if (e.host == host) {
            slot = &e;
            break;
        }
        if (slot == nullptr && e.host == nullptr) {
            slot = &e;
        }
    }
    if (slot == nullptr) {
        return false;
    }
    auto old = std::exchange(slot->divert, std::move(inbox));
    slot->host = host;
    host->intercept = &Trampoline;
    lock.unlock();
    return true;
}

inline void RemoveDivert(ENetHost* host) {
    if (host == nullptr) {
        return;
    }
    std::shared_ptr<DatagramInbox> old;
    std::lock_guard lock{g_mutex};
    for (auto& e : g_entries) {
        if (e.host == host) {
            old = std::exchange(e.divert, {});
            if (!e.intercept) {
                e.host = nullptr; // nothing else installed: the slot is free again
                host->intercept = nullptr;
            }
        }
    }
}

/// Service-loop pass: lets an installed responder expire without traffic.
// Only the service thread may wipe a live responder's reply buffer.
inline void Admitted(ENetHost* host) {
    const RawIntercept hook = Find(host);
    if (hook && hook.on_admitted) {
        hook.on_admitted(hook.context.get());
    }
}

inline void Spare(ENetHost* host) {
    if (host == nullptr || host->intercept != &Trampoline) {
        return;
    }
    const RawIntercept hook = Find(host);
    if (hook && hook.on_spare) {
        RawIntercept::Spare out;
        hook.on_spare(hook.context.get(), out);
        if (out.size && out.size <= out.bytes.size()) {
            ENetAddress to{};
            to.host = ENET_HOST_TO_NET_32(out.ip);
            to.port = out.port;
            ENetBuffer buffer{};
            buffer.data = out.bytes.data();
            buffer.dataLength = out.size;
            (void)enet_socket_send(host->socket, &to, &buffer, 1);
        }
    }
}

inline void Idle(ENetHost* host) {
    if (host == nullptr || host->intercept != &Trampoline) {
        return;
    }
    const RawIntercept hook = Find(host);
    if (hook && hook.on_idle) {
        hook.on_idle(hook.context.get());
    }
}

} // namespace Network::RawInterceptRegistry
#endif
