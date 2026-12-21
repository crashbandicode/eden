// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <span>
#include <utility>

#include "network/p2p/direct_path.h"

namespace Network::P2P {

DirectPathResponder::DirectPathResponder(const FrozenHandshake& frozen_, const Endpoint& peer_,
                                         std::uint64_t lifetime_ms, std::uint32_t max_replies_)
    : frozen{frozen_}, peer{peer_},
      expires{std::chrono::steady_clock::now() + std::chrono::milliseconds(lifetime_ms)},
      max_replies{max_replies_} {}

DirectPathResponder::~DirectPathResponder() {
    frozen.Wipe();
}

DirectPathResponder::Stats DirectPathResponder::GetStats() const noexcept {
    return Stats{replies.load(), send_failures.load(), consumed.load(), ignored.load(), expired.load()};
}

Network::RawIntercept DirectPathResponder::MakeIntercept(std::shared_ptr<DirectPathResponder> self) {
    Network::RawIntercept hook;
    hook.on_datagram = &DirectPathResponder::OnDatagram;
    hook.on_sent = &DirectPathResponder::OnSent;
    hook.on_idle = &DirectPathResponder::OnIdle;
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
    if (data == nullptr || !IsP2PDatagram(datagram)) {
        return false; // ordinary traffic: ENet's
    }
    self->consumed.fetch_add(1);
    if (!self->CheckActive() || ip != self->peer.ip || port != self->peer.port ||
        !self->frozen.IsPeerProbe(datagram)) {
        self->ignored.fetch_add(1);
        return true;
    }
    self->replies.fetch_add(1);
    *reply = self->frozen.ack.data();
    *reply_size = self->frozen.ack.size();
    return true;
}

void DirectPathResponder::OnSent(void* context, bool ok) noexcept {
    if (!ok) {
        static_cast<DirectPathResponder*>(context)->send_failures.fetch_add(1);
    }
}

void DirectPathResponder::OnIdle(void* context) noexcept {
    (void)static_cast<DirectPathResponder*>(context)->CheckActive();
}

} // namespace Network::P2P
