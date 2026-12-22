// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <span>
#include <utility>

#include "network/p2p/direct_path.h"
#include "network/p2p/room_v3.h"

namespace Network::P2P {

DirectPathResponder::DirectPathResponder(const FrozenHandshake& frozen_, const Endpoint& peer_,
                                         std::uint64_t lifetime_ms, std::uint32_t max_replies_)
    : frozen{frozen_}, peer{peer_},
      expires{std::chrono::steady_clock::now() + std::chrono::milliseconds(lifetime_ms)},
      max_replies{max_replies_} {}

DirectPathResponder::DirectPathResponder(std::shared_ptr<RoomV3Replay> replay, const Endpoint& peer_,
                                         std::uint64_t lifetime_ms, std::uint32_t max_replies_)
    : v3{std::move(replay)}, peer{peer_},
      expires{std::chrono::steady_clock::now() + std::chrono::milliseconds(lifetime_ms)},
      max_replies{max_replies_} {}

DirectPathResponder::~DirectPathResponder() {
    frozen.Wipe();
}

namespace {
/// EDP2 (legacy) or EDP3 (secure room): never ENet traffic (an ENet header starting with "ED" names peer 0x544).
bool IsHandshakeDatagram(std::span<const std::uint8_t> data) {
    static constexpr std::uint8_t Edp3[4] = {'E', 'D', 'P', '3'};
    return IsP2PDatagram(data) || (data.size() >= 4 && std::equal(data.begin(), data.begin() + 4, Edp3));
}
} // namespace

DirectPathResponder::Stats DirectPathResponder::GetStats() const noexcept {
    return Stats{replies.load(), send_failures.load(), consumed.load(), ignored.load(), expired.load(),
                 peer_ack.load(), other_ack.load(), ignored_probe.load(), other_type.load(),
                 wrong_tuple.load(), inactive.load()};
}

Network::RawIntercept DirectPathResponder::MakeIntercept(std::shared_ptr<DirectPathResponder> self) {
    Network::RawIntercept hook;
    hook.on_datagram = &DirectPathResponder::OnDatagram;
    hook.on_sent = &DirectPathResponder::OnSent;
    hook.on_idle = &DirectPathResponder::OnIdle;
    hook.on_admitted = [](void* context) noexcept {
        static_cast<DirectPathResponder*>(context)->Retire();
        DirectPathResponder::OnIdle(context);
    };
    hook.context = std::move(self);
    return hook;
}

bool DirectPathResponder::CheckActive() noexcept {
    if (wiped) {
        return false;
    }
    const bool timed_out = std::chrono::steady_clock::now() >= expires;
    if (timed_out) {
        expired.store(true);
    }
    if (timed_out || retired.load() || replies.load() >= max_replies) {
        frozen.Wipe();
        if (v3) {
            v3->Stop();
        }
        wiped = true;
        return false;
    }
    return true;
}

bool DirectPathResponder::OnDatagram(void* context, std::uint32_t ip, std::uint16_t port,
                                     const std::uint8_t* data, std::size_t size, const std::uint8_t** reply,
                                     std::size_t* reply_size) noexcept {
    auto* self = static_cast<DirectPathResponder*>(context);
    const std::span<const std::uint8_t> datagram{data, size};
    if (data == nullptr || !(self->v3 ? IsHandshakeDatagram(datagram) : IsP2PDatagram(datagram))) {
        return false; // ordinary traffic: ENet's
    }
    self->consumed.fetch_add(1);
    const bool active = self->CheckActive();
    const bool same = ip == self->peer.ip && port == self->peer.port;
    if (self->v3) {
        // Secure room: the adapter decides; only the exact retransmitted confirmation gets its exact reply.
        if (active && same && self->v3->Reply(self->peer, datagram, self->v3_reply)) {
            self->replies.fetch_add(1);
            *reply = self->v3_reply.data();
            *reply_size = self->v3_reply.size();
            return true;
        }
        if (!same) {
            self->wrong_tuple.fetch_add(1);
        }
        if (!active) {
            self->inactive.fetch_add(1);
        }
        self->ignored.fetch_add(1);
        return true;
    }
    if (active && same && self->frozen.IsPeerProbe(datagram)) {
        self->replies.fetch_add(1);
        *reply = self->frozen.ack.data();
        *reply_size = self->frozen.ack.size();
        return true;
    }
    // Four disjoint packet classes plus two independent reason counters.
    if (static_cast<MessageType>(data[5]) == MessageType::Ack) {
        if (active && same && self->frozen.IsPeerAck(datagram)) {
            self->peer_ack.fetch_add(1);
        } else {
            self->other_ack.fetch_add(1);
        }
    } else if (static_cast<MessageType>(data[5]) == MessageType::Probe) {
        self->ignored_probe.fetch_add(1);
    } else {
        self->other_type.fetch_add(1);
    }
    if (!same) {
        self->wrong_tuple.fetch_add(1);
    }
    if (!active) {
        self->inactive.fetch_add(1);
    }
    self->ignored.fetch_add(1);
    return true;
}

void DirectPathResponder::OnSent(void* context, bool ok) noexcept {
    if (!ok) {
        static_cast<DirectPathResponder*>(context)->send_failures.fetch_add(1);
    }
    // The socket has finished using the reply, including on a failed last send.
    OnIdle(context);
}

void DirectPathResponder::OnIdle(void* context) noexcept {
    (void)static_cast<DirectPathResponder*>(context)->CheckActive();
}

} // namespace Network::P2P
