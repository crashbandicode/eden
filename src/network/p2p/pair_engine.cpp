// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/pair_engine.h"

#ifndef EDEN_P2P_ROOM_M2

namespace Network::P2P {
bool PairsAvailable() {
    return false;
}
bool HandOverAvailable() {
    return false;
}
} // namespace Network::P2P

#else

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

#include "monocypher.h"
#include "network/p2p/os_random.h"
#include "network/p2p/room_v3_abi.h"

namespace Network::P2P {

bool PairsAvailable() {
    return true;
}

bool HandOverAvailable() {
#ifdef EDEN_P2P_ROOM_M3
    return true;
#else
    return false;
#endif
}

namespace {

using RoomAbi::FromAbi;
using RoomAbi::SteadyMs;
using RoomAbi::ToAbi;
using MemberId = std::array<std::uint8_t, 16>;

constexpr std::uint8_t ControlType = 0x1a;
constexpr std::uint8_t RelayType = 0x1b;
constexpr std::uint8_t IntroKind = 1;
constexpr std::uint8_t RosterKind = 2;
constexpr std::uint8_t AddressesKind = 4;

constexpr std::size_t PayloadMax = EDEN_ROOM_M2_PAIR_PAYLOAD_MAX;
constexpr std::size_t FrameMax = PayloadMax + EDEN_ROOM_M2_PAIR_OVERHEAD;
constexpr std::uint64_t ProbeEveryMs = 200;
constexpr std::uint64_t StallMs = 250;

// An IdProxyPacket room message: type, local (family, ip[4], port), remote (family, ip[4], port), protocol,
// broadcast, then the u32 length of the data and the data.
constexpr std::uint8_t ProxyType = 0x05;
constexpr std::size_t ProxyFixed = 1 + 2 * (1 + 4 + 2) + 1 + 1 + 4;
constexpr std::size_t ProxyLocalIp = 2;
constexpr std::size_t ProxyRemoteIp = 9;
constexpr std::size_t ProxyBroadcast = 16;

bool StartsWith(std::span<const std::uint8_t> data, const char (&magic)[6]) {
    return data.size() >= 5 && std::memcmp(data.data(), magic, 5) == 0;
}

/// Exactly one unicast room message.
bool IsUnicastMessage(std::span<const std::uint8_t> message) {
    return message.size() > ProxyFixed && message.size() <= PayloadMax && message[0] == ProxyType &&
           message[ProxyBroadcast] == 0;
}

class GuestPairs final : public CodeRoomPairs, public std::enable_shared_from_this<GuestPairs> {
public:
    GuestPairs(TakeGuestControl take_, std::function<void(const std::string&)> trace_)
        : take{std::move(take_)}, trace{std::move(trace_)} {}

    ~GuestPairs() override {
        for (auto& [id, pair] : pairs) {
            eden_room_m2_pair_stop(pair.handle);
        }
        pairs.clear();
#ifdef EDEN_P2P_ROOM_M3
        if (voter != nullptr) {
            eden_room_m3_voter_stop(voter);
        }
#endif
        if (control != nullptr) {
            eden_room_m2_control_stop(control);
        }
    }

    bool VoterKeySent() const override {
        std::lock_guard lock{mutex};
        return voter_key_sent;
    }

    void Bind(Sink sink_) override {
        std::lock_guard lock{mutex};
        sink = std::move(sink_);
    }

    void OnFrame(std::uint8_t type, std::span<const std::uint8_t> body) override {
        std::vector<std::vector<std::uint8_t>> deliveries;
        {
            std::lock_guard lock{mutex};
            if (type == ControlType) {
                OnControl(body);
            } else if (type == RelayType && body.size() > 16) {
                MemberId from{};
                std::copy_n(body.begin(), 16, from.begin());
                OnPairFrame(from, nullptr, body.subspan(16), deliveries);
            }
        }
        Deliver(deliveries);
    }

    bool Route(std::span<const std::uint8_t> message) override {
        if (!IsUnicastMessage(message)) {
            return false;
        }
        std::lock_guard lock{mutex};
        if (addresses.empty() || control == nullptr) {
            return false;
        }
        const std::array<std::uint8_t, 4> to{message[ProxyRemoteIp], message[ProxyRemoteIp + 1],
                                             message[ProxyRemoteIp + 2], message[ProxyRemoteIp + 3]};
        const auto member = MemberAt(to);
        if (!member) {
            return false; // the host, or nobody this guest has a pair with
        }
        const auto it = pairs.find(*member);
        if (it == pairs.end()) {
            return false;
        }
        Send(it->first, it->second, message);
        return true; // once a pair exists, its member's messages stay on it in order
    }

    Network::RawIntercept MakeIntercept(const Endpoint& room_) override {
        {
            std::lock_guard lock{mutex};
            room = room_;
        }
        Network::RawIntercept hook;
        hook.on_datagram = &GuestPairs::OnDatagram;
        hook.on_idle = &GuestPairs::OnIdle;
        hook.context = shared_from_this();
        return hook;
    }

    Counters Count() const override {
        std::lock_guard lock{mutex};
        auto counted = counters;
        counted.pairs = static_cast<std::uint32_t>(pairs.size());
        return counted;
    }

private:
    struct Pair {
        eden_room_m2_pair* handle = nullptr;
        std::array<eden_dht_endpoint, 4> candidates{};
        std::optional<Endpoint> route; ///< The proved direct tuple.
        // A reliable OFFER may arrive before the last raw EDMP flight. Hold only one
        // opaque switch envelope and authenticate it through the adapter after proof.
        std::optional<std::array<std::uint8_t, EDEN_ROOM_M2_PAIR_OVERHEAD + 16>> early_offer;
        bool direct = false;           ///< Our outgoing direct path is active.
        bool ended = false;            ///< Fell back to the hub for good.
        bool ack_due = false;
        /// Our proof ended by answering with the final EDMP flight (Confirmed), which may still be on its way.
        /// We offer only once the peer's offer arrives, so our offer never reaches an end that has not proved
        /// the route (the rule SSC follows; an SSC end refuses an offer before its proof and keeps no copy).
        bool offer_deferred = false;
        bool stall_seen = false;    ///< The stall deadline passed on the last pass; decide on the next one.
        bool relay_blocked = false; ///< A fallback frame could not be queued; the drain resumes from it.
        /// The socket refused a direct frame (set on the network thread, after the datagram left this engine).
        std::shared_ptr<std::atomic<bool>> send_failed = std::make_shared<std::atomic<bool>>(false);
        std::uint64_t watermark = 0;  ///< The peer's highest cumulative delivery acknowledgement.
        std::uint64_t next_probe_ms = 0;
        std::uint64_t progress_ms = 0; ///< Last strict delivery progress (or when frames started waiting).
    };

    void Trace(const std::string& line) const {
        if (trace) {
            trace("pairs " + line);
        }
    }

    std::optional<MemberId> MemberAt(const std::array<std::uint8_t, 4>& address) const {
        for (const auto& [id, mapped] : addresses) {
            if (mapped == address) {
                return id;
            }
        }
        return std::nullopt;
    }
    std::optional<std::array<std::uint8_t, 4>> AddressOf(const MemberId& member) const {
        const auto it = addresses.find(member);
        return it == addresses.end() ? std::nullopt : std::optional{it->second};
    }
    bool Listed(const MemberId& member) const {
        return std::any_of(roster.members, roster.members + roster_count,
                           [&](const auto& m) { return std::equal(member.begin(), member.end(), m); });
    }

    bool Relay(const MemberId& to, const std::uint8_t* frame, std::size_t size) {
        return sink.relay && size != 0 &&
               sink.relay(std::span<const std::uint8_t, 16>{to}, std::span<const std::uint8_t>{frame, size});
    }
    void Datagram(const Endpoint& to, const std::uint8_t* bytes, std::size_t size, Pair* direct = nullptr) {
        if (!sink.datagram || size == 0 || to.port == 0) {
            return;
        }
        std::function<void()> on_failure;
        if (direct != nullptr) {
            on_failure = [flag = direct->send_failed] { flag->store(true); }; // read on the next pass
        }
        sink.datagram(to, std::vector<std::uint8_t>(bytes, bytes + size), std::move(on_failure));
    }

    // --- control channel -----------------------------------------------------------------------------------------

    void OnControl(std::span<const std::uint8_t> frame) {
        if (frame.size() < 16 || !StartsWith(frame, "EDMI\x01") || failed) {
            return;
        }
        if (control == nullptr) {
            // The first control frame follows our JoinSuccess on the same channel: take the channel now.
            control = take(&grant);
            if (control == nullptr) {
                failed = true;
                Trace("control not taken; this guest stays on the hub");
                return;
            }
            std::copy(std::begin(grant.member), std::end(grant.member), self_id.begin());
            OpenVoter();
        }
        switch (frame[5]) {
        case RosterKind:
            OnRoster(frame);
            break;
        case AddressesKind: {
            eden_room_m2_roster_addresses opened{};
            if (eden_room_m2_open_addresses(control, frame.data(), frame.size(), &opened) == EDEN_DHT_OK) {
                // The adapter checked it against the current roster: same order, distinct usable addresses.
                addresses.clear();
                for (std::size_t i = 0; i < roster_count; ++i) {
                    MemberId id{};
                    std::copy(std::begin(roster.members[i]), std::end(roster.members[i]), id.begin());
                    addresses[id] = {opened.addrs[i][0], opened.addrs[i][1], opened.addrs[i][2], opened.addrs[i][3]};
                }
            } else {
                Trace("address map refused");
            }
            break;
        }
        case IntroKind:
            OnIntroduction(frame);
            break;
        default:
            break;
        }
    }

    // --- voting key (planned hand-over) ----------------------------------------------------------------------------

    /// Enrolment in an unarmed room: one ephemeral voting key per visit, sealed once on this member's control and
    /// offered to the hub until its queue takes it. Nothing waits on it and a refusal never ends the visit.
    void OpenVoter() {
#ifdef EDEN_P2P_ROOM_M3
        eden_room_m3_voter_info info{};
        if (eden_room_m3_voter_open(grant.room, grant.member, &RoomAbi::OsEntropy, nullptr, &voter, &info) !=
                EDEN_DHT_OK ||
            voter == nullptr) {
            voter = nullptr;
            Trace("voter not opened; this member cannot take part in a hand-over");
            return;
        }
        crypto_wipe(&info, sizeof(info));
        std::array<std::uint8_t, EDEN_ROOM_M3_VOTER_KEY_LEN> frame{};
        if (eden_room_m3_seal_voter_key(control, voter, frame.data()) != EDEN_DHT_OK) {
            Trace("voting key not sealed");
            return;
        }
        voter_key = frame;
        OfferVoterKey();
#endif
    }

    void OfferVoterKey() {
        if (!voter_key || !sink.control) {
            return;
        }
        if (sink.control(std::span<const std::uint8_t>{voter_key->data(), voter_key->size()})) {
            voter_key.reset();
            voter_key_sent = true;
        }
    }

    void OnRoster(std::span<const std::uint8_t> frame) {
        eden_room_m2_roster_info opened{};
        if (eden_room_m2_open_roster(control, frame.data(), frame.size(), &opened) != EDEN_DHT_OK) {
            Trace("roster refused");
            return;
        }
        roster = opened;
        roster_count = 0;
        while (roster_count < 8 && !std::all_of(std::begin(roster.members[roster_count]),
                                                std::end(roster.members[roster_count]),
                                                [](std::uint8_t b) { return b == 0; })) {
            ++roster_count;
        }
        // A member that left takes its address and its pair with it; the others keep theirs until the new map.
        std::erase_if(addresses, [this](const auto& entry) { return !Listed(entry.first); });
        for (auto it = pairs.begin(); it != pairs.end();) {
            if (Listed(it->first)) {
                ++it;
                continue;
            }
            eden_room_m2_pair_stop(it->second.handle);
            it = pairs.erase(it);
        }
    }

    void OnIntroduction(std::span<const std::uint8_t> frame) {
        std::uint8_t challenge[16]{};
        if (!OsRandomBytes(challenge, sizeof(challenge))) {
            Trace("introduction: no randomness");
            return;
        }
        eden_room_m2_intro_info info{};
        eden_room_m2_pair* handle = nullptr;
        const auto rc = eden_room_m2_open_intro(control, frame.data(), frame.size(), SteadyMs(), challenge, &info,
                                                &handle);
        crypto_wipe(challenge, sizeof(challenge));
        if (rc != EDEN_DHT_OK || handle == nullptr) {
            Trace("introduction refused rc=" + std::to_string(rc));
            return;
        }
        MemberId other{};
        const bool first = std::equal(self_id.begin(), self_id.end(), info.members[0]);
        std::copy(std::begin(info.members[first ? 1 : 0]), std::end(info.members[first ? 1 : 0]), other.begin());
        if (const auto old = pairs.find(other); old != pairs.end()) {
            eden_room_m2_pair_stop(old->second.handle);
            pairs.erase(old);
        }
        Pair pair;
        pair.handle = handle;
        std::copy(std::begin(info.candidates), std::end(info.candidates), pair.candidates.begin());
        crypto_wipe(&info, sizeof(info));
        pairs.emplace(other, pair);
    }

    // --- pair traffic --------------------------------------------------------------------------------------------

    void Send(const MemberId& other, Pair& pair, std::span<const std::uint8_t> message) {
        std::array<std::uint8_t, FrameMax> frame{};
        eden_room_m2_result result{};
        if (pair.relay_blocked) {
            DrainRelay(other, pair);
        }
        // Sampled before the seal: a first frame after idle starts the stall clock.
        const bool was_waiting = eden_room_m2_awaiting_delivery(pair.handle) != 0;
        auto rc = eden_room_m2_seal_data(pair.handle, message.data(), message.size(), frame.data(),
                                         message.size() + EDEN_ROOM_M2_PAIR_OVERHEAD, &result);
        if (rc == EDEN_ROOM_M2_RELAY_REQUIRED) {
            Fallback(other, pair, "window");
            if (pair.relay_blocked) {
                ++counters.refused; // queue failure ends the visit, never bypass the unsent head
                return;
            }
            rc = eden_room_m2_seal_data(pair.handle, message.data(), message.size(), frame.data(),
                                        message.size() + EDEN_ROOM_M2_PAIR_OVERHEAD, &result);
        }
        if (rc != EDEN_DHT_OK) {
            ++counters.refused;
            Trace("seal refused rc=" + std::to_string(rc));
            return;
        }
        if (result.kind == 1) {
            if (!was_waiting) {
                pair.progress_ms = SteadyMs();
                pair.stall_seen = false;
            }
            Datagram(FromAbi(result.endpoint), frame.data(), result.bytes, &pair);
            ++counters.sent_direct;
        } else if (Relay(other, frame.data(), result.bytes)) {
            ++counters.sent_hub;
        } else {
            ++counters.refused;
            Trace("hub frame not queued");
        }
    }

    void Offer(const MemberId& other, Pair& pair) {
        std::uint8_t offer[512];
        const auto n = eden_room_m2_switch(pair.handle, 0, 0, 0, offer, sizeof(offer));
        if (n != 0 && !Relay(other, offer, n)) {
            Trace("offer not queued");
        }
    }

    /// Ends the direct path: tells the peer, then queues every unacknowledged frame on the hub in order.
    void Fallback(const MemberId& other, Pair& pair, const char* why) {
        std::uint8_t control_frame[512];
        const auto n = eden_room_m2_switch(pair.handle, 2, 0, 0, control_frame, sizeof(control_frame));
        if (n != 0 && !Relay(other, control_frame, n)) {
            Trace("fallback control not queued");
        }
        DrainRelay(other, pair);
        if (!pair.ended) {
            pair.ended = true;
            ++counters.fallbacks;
            Trace(std::string{"fallback "} + why);
        }
    }

    void DrainRelay(const MemberId& other, Pair& pair) {
        std::array<std::uint8_t, FrameMax> frame{};
        eden_room_m2_result result{};
        while (eden_room_m2_relay_peek(pair.handle, frame.data(), frame.size(), &result) == EDEN_DHT_OK) {
            if (!Relay(other, frame.data(), result.bytes)) {
                pair.relay_blocked = true; // reported queued only once it is; retried from this frame
                return;
            }
            if (eden_room_m2_relay_queued(pair.handle, result.first_sequence) != EDEN_DHT_OK) {
                break;
            }
            ++counters.sent_hub;
        }
        pair.relay_blocked = false;
    }

    /// A pair frame from the hub (direct == nullptr) or from the proved direct tuple.
    void OnPairFrame(const MemberId& from, const Endpoint* direct, std::span<const std::uint8_t> frame,
                     std::vector<std::vector<std::uint8_t>>& deliveries) {
        const auto it = pairs.find(from);
        if (it == pairs.end() || frame.size() > FrameMax || !StartsWith(frame, "EDMT\x01")) {
            return;
        }
        auto& pair = it->second;
        if (!direct && !pair.route && !pair.ended && frame.size() == EDEN_ROOM_M2_PAIR_OVERHEAD + 16 &&
            frame[5] == 2) {
            auto& pending = pair.early_offer.emplace();
            std::copy(frame.begin(), frame.end(), pending.begin());
            return;
        }
        pair.ack_due = true; // also after a duplicate or a gap, which the adapter acknowledges without data
        std::array<std::uint8_t, PayloadMax> plain{};
        eden_room_m2_result result{};
        eden_dht_endpoint source{};
        if (direct != nullptr) {
            source = ToAbi(*direct);
        }
        if (eden_room_m2_open_packet(pair.handle, direct != nullptr ? &source : nullptr, frame.data(), frame.size(),
                                     plain.data(), plain.size(), &result) != EDEN_DHT_OK) {
            return;
        }
        const auto now = SteadyMs();
        switch (result.kind) {
        case 1: { // data: one room message from this member
            const std::span<const std::uint8_t> message{plain.data(), result.bytes};
            const auto address = AddressOf(from);
            const auto mine = AddressOf(self_id);
            // From the pair's member as mapped, to this member, unicast.
            if (!IsUnicastMessage(message) || !address || !mine ||
                !std::equal(address->begin(), address->end(), message.begin() + ProxyLocalIp) ||
                !std::equal(mine->begin(), mine->end(), message.begin() + ProxyRemoteIp)) {
                ++counters.refused;
                break;
            }
            deliveries.emplace_back(message.begin(), message.end());
            ++counters.delivered;
            break;
        }
        case 2: { // the peer offers its direct path: accept on the hub
            std::uint8_t reply[512];
            const auto n = eden_room_m2_switch(pair.handle, 1, result.incarnation, result.first_sequence, reply,
                                               sizeof(reply));
            Relay(from, reply, n);
            if (pair.offer_deferred) {
                pair.offer_deferred = false; // the peer has proved the route: our offer can no longer arrive early
                Offer(from, pair);
            }
            break;
        }
        case 3: // our offer was accepted: our next frames go direct
            pair.direct = true;
            pair.progress_ms = now;
            pair.stall_seen = false;
            ++counters.direct;
            break;
        case 4: // the peer fell back: so do we, and our unacknowledged frames follow on the hub
            pair.direct = false;
            DrainRelay(from, pair);
            if (!pair.ended) {
                pair.ended = true;
                ++counters.fallbacks;
            }
            break;
        case 5: // only a strictly higher watermark is progress; an equal one is valid but changes nothing
            if (result.first_sequence > pair.watermark) {
                pair.watermark = result.first_sequence;
                pair.progress_ms = now;
                pair.stall_seen = false;
            }
            break;
        default:
            break;
        }
        crypto_wipe(plain.data(), plain.size());
    }

    void Deliver(std::vector<std::vector<std::uint8_t>>& deliveries) {
        // Outside the engine's lock: a receiver may send at once, which routes through this engine again.
        decltype(Sink::deliver) deliver;
        {
            std::lock_guard lock{mutex};
            deliver = sink.deliver;
        }
        for (const auto& message : deliveries) {
            if (deliver) {
                (void)deliver(message);
            }
        }
    }

    // --- the member's socket -------------------------------------------------------------------------------------

    static bool OnDatagram(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                           std::size_t size, const std::uint8_t**, std::size_t*) noexcept {
        auto* self = static_cast<GuestPairs*>(context);
        const Endpoint from{ip, port};
        const std::span<const std::uint8_t> bytes{data, size};
        std::vector<std::vector<std::uint8_t>> deliveries;
        bool consumed = true;
        {
            std::lock_guard lock{self->mutex};
            if (from == self->room) {
                // The guest demux: late rendezvous (EDP3, EDMC) and KRPC never reach ENet.
                consumed = (size >= 4 && (std::memcmp(data, "EDP3", 4) == 0 || std::memcmp(data, "EDMC", 4) == 0)) ||
                           (size > 0 && data[0] == 'd');
            } else if (size == EDEN_ROOM_M2_PROBE_BYTES && StartsWith(bytes, "EDMP\x01")) {
                self->OnProbe(from, data, deliveries);
            } else if (StartsWith(bytes, "EDMT\x01")) {
                for (auto& [id, pair] : self->pairs) {
                    if (pair.route && *pair.route == from) {
                        const MemberId other = id;
                        self->OnPairFrame(other, &from, bytes, deliveries);
                        break;
                    }
                }
            }
        }
        self->Deliver(deliveries);
        return consumed;
    }

    void OnProbe(const Endpoint& from, const std::uint8_t* data,
                 std::vector<std::vector<std::uint8_t>>& deliveries) {
        // Match introduction scope, but permit a different authenticated NAT mapping.
        const auto first = from.ip >> 24;
        if (from.port == 0 || first == 0 || first == 127 || first >= 224 || (from.ip >> 16) == 0xA9FEu) {
            return;
        }
        const auto now = SteadyMs();
        std::uint8_t reply[EDEN_ROOM_M2_PROBE_BYTES];
        for (auto& [id, pair] : pairs) {
            eden_room_m2_result result{};
            if (eden_room_m2_receive_probe(pair.handle, ToAbi(from), data, now, reply, &result) != EDEN_DHT_OK) {
                continue;
            }
            if (result.bytes != 0) {
                Datagram(from, reply, sizeof(reply));
            }
            if (result.kind == 1 && !pair.route) {
                pair.route = FromAbi(result.endpoint);
                ++counters.proved;
                if (result.bytes != 0) {
                    pair.offer_deferred = true; // our Confirmed is the peer's last proof flight
                } else {
                    Offer(id, pair);
                }
                if (pair.early_offer) {
                    const auto pending = *pair.early_offer;
                    pair.early_offer.reset();
                    OnPairFrame(id, nullptr, pending, deliveries);
                }
            }
            return; // a probe authenticates for one pair only
        }
    }

    static void OnIdle(void* context) noexcept {
        auto* self = static_cast<GuestPairs*>(context);
        std::lock_guard lock{self->mutex};
        self->Tick(SteadyMs());
    }

    void Tick(std::uint64_t now) {
        OfferVoterKey();
        for (auto& [id, pair] : pairs) {
            if (!pair.route && !pair.ended && now >= pair.next_probe_ms) {
                pair.next_probe_ms = now + ProbeEveryMs;
                std::uint8_t probe[EDEN_ROOM_M2_PROBE_BYTES];
                if (eden_room_m2_probe(pair.handle, now, probe) == EDEN_DHT_OK) {
                    for (const auto& candidate : pair.candidates) {
                        Datagram(FromAbi(candidate), probe, sizeof(probe));
                    }
                }
            }
            if (pair.relay_blocked) {
                DrainRelay(id, pair);
            }
            if (pair.send_failed->exchange(false) && pair.direct && !pair.ended) {
                pair.direct = false;
                Fallback(id, pair, "send");
            }
            // 250 ms or more without a higher watermark while frames wait. The idle hook runs before the socket is
            // read: decide on the pass after the deadline, so an advancing ACK already queued wins.
            const bool stalled = pair.direct && !pair.ended && eden_room_m2_awaiting_delivery(pair.handle) != 0 &&
                                 now >= pair.progress_ms && now - pair.progress_ms >= StallMs;
            if (!stalled) {
                pair.stall_seen = false;
            } else if (!pair.stall_seen) {
                pair.stall_seen = true;
            } else {
                pair.direct = false;
                Fallback(id, pair, "stall");
            }
            if (pair.ack_due) {
                pair.ack_due = false;
                std::uint8_t ack[EDEN_ROOM_M2_DELIVERY_ACK_LEN];
                eden_room_m2_result result{};
                if (eden_room_m2_delivery_ack(pair.handle, ack, &result) == EDEN_DHT_OK) {
                    if (result.kind == 1) {
                        Datagram(FromAbi(result.endpoint), ack, result.bytes, &pair);
                    } else {
                        Relay(id, ack, result.bytes);
                    }
                }
            }
        }
    }

    TakeGuestControl take;
    std::function<void(const std::string&)> trace;

    mutable std::mutex mutex;
    Sink sink;
    Endpoint room{};
    eden_room_m2_control* control = nullptr;
    eden_room_m2_member_info grant{};
    bool failed = false;
#ifdef EDEN_P2P_ROOM_M3
    eden_room_m3_voter* voter = nullptr;
#endif
    std::optional<std::array<std::uint8_t, 64>> voter_key; ///< Sealed EDMI kind 5, not yet taken by the queue.
    bool voter_key_sent = false;
    MemberId self_id{};
    eden_room_m2_roster_info roster{};
    std::size_t roster_count = 0;
    std::map<MemberId, std::array<std::uint8_t, 4>> addresses; ///< From the latest map, members on the roster.
    std::map<MemberId, Pair> pairs;
    Counters counters;
};

} // namespace

std::shared_ptr<CodeRoomPairs> MakeGuestPairs(TakeGuestControl take, std::function<void(const std::string&)> trace) {
    return std::make_shared<GuestPairs>(std::move(take), std::move(trace));
}

} // namespace Network::P2P

#endif // EDEN_P2P_ROOM_M2
