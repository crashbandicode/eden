// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Event-driven hand-off (R576): a side hands its punched port to ENet as soon as its handshake is complete. If our
// final ACK was lost, the peer keeps sending PROBEs to that port, which ENet now owns; this responder, installed as
// the ENet host's raw intercept, answers them with the same ACK so the peer completes too. It replaces the fixed
// quiet linger.
//
// Scope: only MAC-valid PROBEs from the exact verified peer tuple carrying the verified peer's nonce get a reply.
// Every datagram with the EDP2 magic is consumed (ENet never parses one; an ENet header starting with "ED" would
// name peer 0x544, which no direct room has). Everything else goes to ENet unchanged. Bounded: max_replies and a
// monotonic lifetime independent of traffic; Retire() (admission, leave, cancel) ends it early. The secret is
// wiped on expiry or retirement (on the service thread) and on destruction.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "network/p2p/auth.h"
#include "network/p2p/types.h"
#include "network/raw_intercept.h"

namespace Network::P2P {

class RoomV3Replay;

class DirectPathResponder {
public:
    static constexpr std::uint64_t DefaultLifetimeMs = 10'000;
    static constexpr std::uint32_t DefaultMaxReplies = 20;

    DirectPathResponder(const FrozenHandshake& frozen, const Endpoint& peer,
                        std::uint64_t lifetime_ms = DefaultLifetimeMs,
                        std::uint32_t max_replies = DefaultMaxReplies);
    /// R635 secure room (host): every EDP2/EDP3 datagram is consumed; a 136-byte datagram from the verified peer
    /// goes to the adapter's replay, which answers only the exact retransmitted confirmation. Retirement or expiry
    /// stops the adapter handle on the service thread.
    DirectPathResponder(std::shared_ptr<RoomV3Replay> replay, const Endpoint& peer,
                        std::uint64_t lifetime_ms = DefaultLifetimeMs,
                        std::uint32_t max_replies = DefaultMaxReplies);
    ~DirectPathResponder();
    DirectPathResponder(const DirectPathResponder&) = delete;
    DirectPathResponder& operator=(const DirectPathResponder&) = delete;

    /// Ends answering (any thread). The secret is wiped on the next service pass or on destruction.
    void Retire() noexcept {
        retired.store(true);
    }

    struct Stats {
        std::uint32_t replies = 0;       ///< ACKs handed to the socket
        std::uint32_t send_failures = 0; ///< of those, sends that failed
        std::uint32_t consumed = 0;      ///< EDP2 datagrams taken from ENet (answered or not)
        std::uint32_t ignored = 0;       ///< EDP2 datagrams not answered (other tuple, nonce, type, or inactive)
        bool expired = false;
        std::uint32_t peer_ack = 0;
        std::uint32_t other_ack = 0;
        std::uint32_t ignored_probe = 0;
        std::uint32_t other_type = 0;
        std::uint32_t wrong_tuple = 0;
        std::uint32_t inactive = 0;
    };
    Stats GetStats() const noexcept;

    /// The hook for Room/RoomMember::SetRawIntercept; keeps `self` alive while installed.
    static Network::RawIntercept MakeIntercept(std::shared_ptr<DirectPathResponder> self);

    /// The callbacks (public for tests): run on the ENet service thread.
    static bool OnDatagram(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                           std::size_t size, const std::uint8_t** reply, std::size_t* reply_size) noexcept;
    static void OnSent(void* context, bool ok) noexcept;
    static void OnIdle(void* context) noexcept;

private:
    /// Service thread only: wipes once the responder is retired or expired. True while still answering.
    bool CheckActive() noexcept;

    FrozenHandshake frozen; ///< Read and wiped on the service thread only (or in the destructor).
    std::shared_ptr<RoomV3Replay> v3;              ///< Secure room only; stopped like `frozen` is wiped.
    std::array<std::uint8_t, 136> v3_reply{};      ///< The reply handed to the socket (service thread).
    Endpoint peer;
    std::chrono::steady_clock::time_point expires;
    std::uint32_t max_replies;
    bool wiped = false;
    std::atomic<bool> retired{false};
    std::atomic<bool> expired{false};
    std::atomic<std::uint32_t> replies{0};
    std::atomic<std::uint32_t> send_failures{0};
    std::atomic<std::uint32_t> consumed{0};
    std::atomic<std::uint32_t> ignored{0};
    std::atomic<std::uint32_t> peer_ack{0};
    std::atomic<std::uint32_t> other_ack{0};
    std::atomic<std::uint32_t> ignored_probe{0};
    std::atomic<std::uint32_t> other_type{0};
    std::atomic<std::uint32_t> wrong_tuple{0};
    std::atomic<std::uint32_t> inactive{0};
};

} // namespace Network::P2P
