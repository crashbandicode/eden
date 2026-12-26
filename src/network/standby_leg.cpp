// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The ENet standby leg (standby_leg.h, standby_leg_enet.h).

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

#include <enet/enet.h>

#include "network/code_room_gate.h"
#include "network/enet_adopt.h"
#include "network/standby_leg_enet.h"

namespace Network {

namespace {

/// Bounded, allocated once: what the socket's reader took for this leg, each datagram with its sender's index in
/// the peer list. Push never blocks or allocates (the raw intercept's rule).
class StandbyInbox {
public:
    static constexpr std::size_t Capacity = 64;
    static constexpr std::size_t SlotBytes = 1500;

    StandbyInbox() : slots{std::make_unique<Slots>()} {}

    /// False when dropped (full, oversize or closed).
    bool Push(std::size_t from, const std::uint8_t* data, std::size_t size) noexcept {
        if (size == 0 || size > SlotBytes) {
            return false;
        }
        std::unique_lock lock{mutex, std::try_to_lock};
        if (!lock || closed || count == Capacity) {
            return false;
        }
        auto& slot = (*slots)[(head + count) % Capacity];
        std::memcpy(slot.bytes.data(), data, size);
        slot.size = static_cast<std::uint16_t>(size);
        slot.from = static_cast<std::uint8_t>(from);
        ++count;
        return true;
    }

    template <typename Fn>
    void Drain(Fn&& fn) {
        std::array<std::uint8_t, SlotBytes> copy;
        // The reader may refill concurrently. Yield at the room's existing pass bound.
        for (std::size_t i = 0; i < CodeRoomReceiveBudget; ++i) {
            std::size_t size = 0;
            std::size_t from = 0;
            {
                std::lock_guard lock{mutex};
                if (count == 0) {
                    return;
                }
                const auto& slot = (*slots)[head];
                size = slot.size;
                from = slot.from;
                std::memcpy(copy.data(), slot.bytes.data(), size);
                head = (head + 1) % Capacity;
                --count;
            }
            fn(from, copy.data(), size);
        }
    }

    /// Returns what was still queued (dropped with the close).
    std::size_t Close() noexcept {
        std::lock_guard lock{mutex};
        closed = true;
        return std::exchange(count, 0);
    }

private:
    struct Slot {
        std::uint16_t size = 0;
        std::uint8_t from = 0;
        std::array<std::uint8_t, SlotBytes> bytes{};
    };
    using Slots = std::array<Slot, Capacity>;

    std::mutex mutex;
    std::unique_ptr<Slots> slots;
    std::size_t head = 0;
    std::size_t count = 0;
    bool closed = false;
};

ENetAddress ToEnet(const StandbyEndpoint& endpoint) {
    ENetAddress address{};
    address.host = ENET_HOST_TO_NET_32(endpoint.ip);
    address.port = endpoint.port;
    return address;
}

StandbyEndpoint FromEnet(const ENetAddress& address) {
    return {ENET_NET_TO_HOST_32(address.host), address.port};
}

class EnetStandbyLeg final : public StandbyLeg {
public:
    EnetStandbyLeg(ENetHost* host_, bool candidate_, std::vector<StandbyPeer> peers_, std::uint32_t timeout_ms)
        : host{host_}, candidate{candidate_}, peers{std::move(peers_)},
          deadline{std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms)} {
        legs.resize(peers.size());
        // Reject oversized fragment totals before ENet allocates reassembly
        // storage. The largest legal packet is a tagged shadow on a leg.
        // Restore room limits before promoting this standby host in part 5.
        static_assert(sizeof(StandbyMember) + StandbyDrainFrame <= StandbyCarried);
        host->maximumPacketSize = 1 + StandbyCarried;
        host->noReceive = 1; // the member's room socket has one reader: it offers this leg's datagrams
        if (!candidate) {
            const ENetAddress to = ToEnet(peers[0].route);
            ENetPeer* peer = enet_host_connect(host, &to, StandbyChannel + 1, 0);
            if (peer == nullptr) {
                legs[0].state = LegState::Failed;
            } else {
                enet_peer_timeout(peer, 0, timeout_ms, timeout_ms);
                legs[0].peer = peer;
            }
        }
    }

    ~EnetStandbyLeg() override {
        (void)inbox.Close();
        host->socket = ENET_SOCKET_NULL; // the socket stays with its owner
        enet_host_destroy(host);
    }

    bool Candidate() const override {
        return candidate;
    }

    bool Offer(const StandbyEndpoint& from, const std::uint8_t* data, std::size_t size) noexcept override {
        for (std::size_t i = 0; i < peers.size(); ++i) {
            if (peers[i].route == from) {
                if (inbox.Push(i, data, size)) {
                    offered.fetch_add(1, std::memory_order_relaxed);
                } else {
                    dropped.fetch_add(1, std::memory_order_relaxed);
                }
                return true;
            }
        }
        return false;
    }

    void Service(const std::function<void(const StandbyMember&, std::span<const std::uint8_t>)>& heard) override {
        if (closed) {
            return;
        }
        inbox.Drain([this](std::size_t from, const std::uint8_t* data, std::size_t size) {
            const ENetAddress address = ToEnet(peers[from].route);
            if (enet_host_inject(host, &address, data, size) < 0) {
                ++counts.injected_bad;
            }
        });
        ENetEvent event{};
        for (std::size_t i = 0; i < CodeRoomReceiveBudget && enet_host_service(host, &event, 0) > 0; ++i) {
            switch (event.type) {
            case ENET_EVENT_TYPE_CONNECT:
                OnConnect(event.peer);
                break;
            case ENET_EVENT_TYPE_DISCONNECT:
                OnDisconnect(event.peer);
                break;
            case ENET_EVENT_TYPE_RECEIVE:
                OnReceive(event.peer, event.channelID, {event.packet->data, event.packet->dataLength}, heard);
                enet_packet_destroy(event.packet);
                break;
            case ENET_EVENT_TYPE_NONE:
                break;
            }
        }
        const auto now = std::chrono::steady_clock::now();
        for (auto& leg : legs) {
            if (leg.state == LegState::Connecting && now >= deadline) {
                ++counts.timed_out;
                leg.state = LegState::Failed; // no reconnect: the plan fails closed or cancels
                if (leg.peer != nullptr) {
                    enet_peer_reset(leg.peer);
                    leg.peer = nullptr;
                }
            }
        }
        // The first hop already took the sender's frame: keep the exact bytes, in order, until the second leg
        // connects.
        while (!forward.empty()) {
            auto& [to, framed] = forward.front();
            if (!Queue(to, framed)) {
                break;
            }
            forward.pop_front();
        }
        enet_host_flush(host);
    }

    bool SendLeg(const StandbyMember& to, std::span<const std::uint8_t> frame) override {
        if (closed || frame.empty() || frame.size() > StandbyCarried) {
            return false;
        }
        const auto index = Find(to);
        if (!index) {
            return false;
        }
        std::vector<std::uint8_t> framed;
        framed.reserve(1 + frame.size());
        framed.push_back(StandbyLegKind);
        framed.insert(framed.end(), frame.begin(), frame.end());
        return Queue(*index, framed);
    }

    bool SendRelay(const StandbyMember& to, std::span<const std::uint8_t> drain) override {
        if (closed || candidate || !IsDrain(drain) || to == peers[0].id) {
            return false;
        }
        std::vector<std::uint8_t> framed;
        framed.reserve(1 + to.size() + drain.size());
        framed.push_back(StandbyRelayKind);
        framed.insert(framed.end(), to.begin(), to.end());
        framed.insert(framed.end(), drain.begin(), drain.end());
        return Queue(0, framed);
    }

    LegState State(const StandbyMember& peer) const override {
        const auto index = Find(peer);
        return index ? legs[*index].state : LegState::Failed;
    }

    bool AllConnected() const override {
        return std::all_of(legs.begin(), legs.end(), [](const Leg& leg) { return leg.state == LegState::Connected; });
    }

    Counts Count() const override {
        Counts out = counts;
        out.offered = offered.load(std::memory_order_relaxed);
        out.dropped = dropped.load(std::memory_order_relaxed);
        return out;
    }

    void Close() noexcept override {
        dropped.fetch_add(inbox.Close(), std::memory_order_relaxed);
        closed = true;
    }

private:
    struct Leg {
        ENetPeer* peer = nullptr;
        LegState state = LegState::Connecting;
    };

    static bool IsDrain(std::span<const std::uint8_t> frame) {
        return frame.size() == StandbyDrainFrame && frame[0] == StandbyDrainTag;
    }

    std::optional<std::size_t> Find(const StandbyMember& id) const {
        for (std::size_t i = 0; i < peers.size(); ++i) {
            if (peers[i].id == id) {
                return i;
            }
        }
        return std::nullopt;
    }

    std::optional<std::size_t> IndexOf(const ENetPeer* peer) const {
        for (std::size_t i = 0; i < legs.size(); ++i) {
            if (legs[i].peer == peer && peer != nullptr) {
                return i;
            }
        }
        return std::nullopt;
    }

    bool Queue(std::size_t index, std::span<const std::uint8_t> framed) {
        auto& leg = legs[index];
        if (leg.state != LegState::Connected || leg.peer == nullptr) {
            return false;
        }
        ENetPacket* packet = enet_packet_create(framed.data(), framed.size(), ENET_PACKET_FLAG_RELIABLE);
        if (packet == nullptr) {
            return false;
        }
        if (enet_peer_send(leg.peer, StandbyChannel, packet) != 0) {
            enet_packet_destroy(packet); // ENet never took it
            return false;
        }
        ++counts.sent;
        return true;
    }

    void OnConnect(ENetPeer* peer) {
        if (!candidate) {
            if (peer == legs[0].peer && legs[0].state == LegState::Connecting) {
                enet_peer_timeout(peer, 0, StandbyLiveTimeoutMinMs, StandbyLiveTimeoutMaxMs);
                legs[0].state = LegState::Connected;
            }
            return;
        }
        // Only a leg's own tuple reaches this host (Offer), so the address names the follower.
        const StandbyEndpoint from = FromEnet(peer->address);
        for (std::size_t i = 0; i < peers.size(); ++i) {
            if (peers[i].route == from) {
                if (legs[i].state != LegState::Connecting) {
                    // A second connection, or after the deadline: never a reconnect. Told at once.
                    enet_peer_disconnect_now(peer, 0);
                    return;
                }
                enet_peer_timeout(peer, 0, StandbyLiveTimeoutMinMs, StandbyLiveTimeoutMaxMs);
                legs[i].peer = peer;
                legs[i].state = LegState::Connected;
                return;
            }
        }
        enet_peer_disconnect_now(peer, 0);
    }

    void OnDisconnect(ENetPeer* peer) {
        if (const auto index = IndexOf(peer)) {
            ++counts.lost;
            legs[*index].peer = nullptr;
            legs[*index].state = LegState::Failed; // no reconnect
        }
    }

    void OnReceive(ENetPeer* peer, std::uint8_t channel, std::span<const std::uint8_t> data,
                   const std::function<void(const StandbyMember&, std::span<const std::uint8_t>)>& heard) {
        const auto index = IndexOf(peer);
        if (!index || legs[*index].state != LegState::Connected || channel != StandbyChannel || data.empty()) {
            ++counts.refused;
            return;
        }
        const StandbyMember& sender = peers[*index].id;
        const std::uint8_t kind = data[0];
        const auto rest = data.subspan(1);
        if (kind == StandbyLegKind) {
            if (rest.empty() || rest.size() > StandbyCarried) {
                ++counts.refused;
                return;
            }
            ++counts.heard;
            heard(sender, rest);
            return;
        }
        if (kind != StandbyRelayKind || rest.size() != std::tuple_size_v<StandbyMember> + StandbyDrainFrame) {
            ++counts.refused;
            return;
        }
        StandbyMember named{};
        std::memcpy(named.data(), rest.data(), named.size());
        const auto drain = rest.subspan(named.size());
        if (!IsDrain(drain)) {
            ++counts.refused;
            return;
        }
        if (!candidate) {
            // On the way out: the member it came from, never the candidate itself.
            if (named == sender) {
                ++counts.refused;
                return;
            }
            ++counts.heard;
            heard(named, drain);
            return;
        }
        // On the way in: forward to a different follower of this hand-over, with the sender's id in front.
        const auto to = Find(named);
        if (!to || *to == *index) {
            ++counts.refused;
            return;
        }
        auto& sent = forwards[*index][*to];
        if (sent >= StandbyForwardCap) {
            ++counts.forward_capped;
            return;
        }
        ++sent;
        std::vector<std::uint8_t> framed;
        framed.reserve(1 + sender.size() + drain.size());
        framed.push_back(StandbyRelayKind);
        framed.insert(framed.end(), sender.begin(), sender.end());
        framed.insert(framed.end(), drain.begin(), drain.end());
        forward.emplace_back(*to, std::move(framed));
        ++counts.forwarded;
    }

    ENetHost* host;
    const bool candidate;
    const std::vector<StandbyPeer> peers;
    const std::chrono::steady_clock::time_point deadline;
    std::vector<Leg> legs;
    StandbyInbox inbox;
    std::atomic<std::uint64_t> offered{0};
    std::atomic<std::uint64_t> dropped{0};
    Counts counts{};
    std::deque<std::pair<std::size_t, std::vector<std::uint8_t>>> forward;
    std::array<std::array<std::size_t, StandbyMaxPeers>, StandbyMaxPeers> forwards{};
    std::atomic<bool> closed{false};
};

} // namespace

std::unique_ptr<StandbyLeg> MakeEnetStandbyLeg(AdoptedSocket::Native socket, bool candidate,
                                               std::vector<StandbyPeer> peers, std::uint32_t connect_timeout_ms) {
    if (!ValidStandbyPeers(candidate, peers) || connect_timeout_ms == 0) {
        return nullptr;
    }
    // Two channels: 0 unused, 1 the reliable standby channel. A candidate takes one connection per follower.
    ENetHost* host = PrepareEnetHost(socket, 0, candidate ? peers.size() : 1, StandbyChannel + 1, 0, 0);
    if (host == nullptr) {
        return nullptr;
    }
    return std::make_unique<EnetStandbyLeg>(host, candidate, std::move(peers), connect_timeout_ms);
}

} // namespace Network
