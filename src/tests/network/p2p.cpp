// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "network/p2p/auth.h"
#include "network/p2p/nat_probe.h"
#include "network/p2p/punch.h"
#include "network/p2p/room_code.h"

using namespace Network::P2P;

namespace {

Nonce16 MakeNonce(std::uint8_t seed) {
    Nonce16 n{};
    for (std::size_t i = 0; i < n.size(); ++i) {
        n[i] = static_cast<std::uint8_t>(seed * 31 + i);
    }
    return n;
}

constexpr std::uint32_t Ip(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
    return (std::uint32_t{a} << 24) | (std::uint32_t{b} << 16) | (std::uint32_t{c} << 8) | d;
}

std::vector<std::uint8_t> Bytes(std::string_view s) {
    return {s.begin(), s.end()};
}

std::vector<std::uint8_t> Bep42Reply(std::uint32_t ip, std::uint16_t port) {
    std::string msg = "d2:ip6:";
    msg += static_cast<char>(ip >> 24);
    msg += static_cast<char>(ip >> 16);
    msg += static_cast<char>(ip >> 8);
    msg += static_cast<char>(ip);
    msg += static_cast<char>(port >> 8);
    msg += static_cast<char>(port);
    msg += "1:rd2:id20:abcdefghij0123456789e1:t2:aa1:y1:re";
    return Bytes(msg);
}

} // namespace

TEST_CASE("P2P room codes are eight random digits", "[network][p2p]") {
    std::set<std::string> seen;
    for (int i = 0; i < 200; ++i) {
        const auto code = GenerateRoomCode();
        REQUIRE(code.has_value());
        REQUIRE(code->size() == RoomCodeDigits);
        REQUIRE(std::all_of(code->begin(), code->end(), [](char c) { return c >= '0' && c <= '9'; }));
        seen.insert(*code);
    }
    REQUIRE(seen.size() >= 199);
}

TEST_CASE("P2P room code normalization", "[network][p2p]") {
    REQUIRE(NormalizeRoomCode("12345678") == "12345678");
    REQUIRE(NormalizeRoomCode(" 1234-5678 ") == "12345678");
    REQUIRE(NormalizeRoomCode("1234 5678") == "12345678");
    REQUIRE_FALSE(NormalizeRoomCode("1234567").has_value());
    REQUIRE_FALSE(NormalizeRoomCode("123456789").has_value());
    REQUIRE_FALSE(NormalizeRoomCode("1234567a").has_value());
    REQUIRE_FALSE(NormalizeRoomCode("").has_value());
}

TEST_CASE("P2P code to key derivation", "[network][p2p]") {
    const auto a1 = DeriveRoomKeys("12345678", TestKdfParams);
    const auto a2 = DeriveRoomKeys("12345678", TestKdfParams);
    const auto b = DeriveRoomKeys("12345679", TestKdfParams);

    SECTION("deterministic") {
        REQUIRE(a1.secret == a2.secret);
        for (int k = 0; k < 2; ++k) {
            REQUIRE(a1.host_ids[k] == a2.host_ids[k]);
            REQUIRE(a1.guest_ids[k] == a2.guest_ids[k]);
        }
    }
    SECTION("codes are separated") {
        REQUIRE(a1.secret != b.secret);
        REQUIRE(a1.host_ids[0] != b.host_ids[0]);
    }
    SECTION("the four DHT ids are distinct and do not reveal the secret") {
        std::set<Id20> ids{a1.host_ids[0], a1.host_ids[1], a1.guest_ids[0], a1.guest_ids[1]};
        for (int r = 0; r < 2; ++r) {
            for (int w = 0; w < RoomKeys::LanWords; ++w) {
                ids.insert(a1.lan_ids[r][w]);
            }
        }
        REQUIRE(ids.size() == 10);
        REQUIRE(a1.LanIdFor(Role::Guest, 2) == a1.lan_ids[1][2]);
        for (const auto& id : ids) {
            REQUIRE(std::memcmp(id.data(), a1.secret.data(), id.size()) != 0);
        }
        REQUIRE(a1.IdFor(Role::Host, AnnounceKind::Symmetric) == a1.host_ids[1]);
        REQUIRE(a1.IdFor(Role::Guest, AnnounceKind::Punchable) == a1.guest_ids[0]);
    }
    SECTION("parameters change the key") {
        const auto heavier = DeriveRoomKeys("12345678", KdfParams{128, 1});
        REQUIRE(heavier.secret != a1.secret);
    }
}

TEST_CASE("P2P address scope", "[network][p2p]") {
    REQUIRE(ScopeOf(Ip(81, 2, 69, 1)) == AddressScope::PublicUnicast);
    REQUIRE(ScopeOf(Ip(8, 8, 8, 8)) == AddressScope::PublicUnicast);
    REQUIRE(ScopeOf(Ip(10, 1, 2, 3)) == AddressScope::Private);
    REQUIRE(ScopeOf(Ip(172, 16, 0, 1)) == AddressScope::Private);
    REQUIRE(ScopeOf(Ip(172, 32, 0, 1)) == AddressScope::PublicUnicast);
    REQUIRE(ScopeOf(Ip(192, 168, 0, 42)) == AddressScope::Private);
    REQUIRE(ScopeOf(Ip(100, 64, 0, 1)) == AddressScope::Private);
    REQUIRE(ScopeOf(Ip(100, 128, 0, 1)) == AddressScope::PublicUnicast);
    REQUIRE(ScopeOf(Ip(127, 0, 0, 1)) == AddressScope::Loopback);
    for (const auto ip : {Ip(0, 1, 2, 3), Ip(169, 254, 1, 1), Ip(192, 0, 2, 1), Ip(198, 18, 0, 1),
                          Ip(198, 51, 100, 1), Ip(203, 0, 113, 1), Ip(224, 0, 0, 1),
                          Ip(239, 255, 255, 250), Ip(240, 0, 0, 1), Ip(255, 255, 255, 255)}) {
        REQUIRE(ScopeOf(ip) == AddressScope::Special);
    }
}

TEST_CASE("P2P punch machine refuses out-of-scope endpoints", "[network][p2p]") {
    const auto keys = DeriveRoomKeys("55667788", TestKdfParams);
    Handshake host{keys, Role::Host, NatClass::Unknown, MakeNonce(11)};
    Handshake guest{keys, Role::Guest, NatClass::Unknown, MakeNonce(12)};
    PunchConfig cfg;
    cfg.accept_private = false;
    PunchMachine m{host, cfg};
    const Endpoint bad[] = {{Ip(192, 168, 0, 5), 4000}, {Ip(255, 255, 255, 255), 4000},
                            {Ip(127, 0, 0, 1), 4000}, {Ip(198, 51, 100, 7), 4000}};
    m.AddCandidates(bad, 0);
    REQUIRE(m.Candidates().empty());
    REQUIRE(m.GetState() == PunchMachine::State::Waiting);
    // An authentic probe from a private source is not answered while the LAN path is off.
    REQUIRE(m.OnDatagram({Ip(192, 168, 0, 5), 4000}, guest.MakeProbe(), 0).empty());
    REQUIRE(m.Candidates().empty());
    // A public one is.
    REQUIRE_FALSE(m.OnDatagram({Ip(81, 2, 69, 9), 4000}, guest.MakeProbe(), 0).empty());
    REQUIRE(m.Candidates().size() == 1);
}

TEST_CASE("P2P LAN endpoint words", "[network][p2p]") {
    const auto keys = DeriveRoomKeys("13572468", TestKdfParams);
    const auto other = DeriveRoomKeys("13572469", TestKdfParams);
    const Endpoint lan{Ip(192, 168, 0, 42), 51234};
    int encoded = 0;
    for (const Role role : {Role::Host, Role::Guest}) {
        const auto words = EncodeLanEndpoint(keys, role, lan);
        if (!words) {
            continue; // a word masked to 0 (probability ~3/65536)
        }
        ++encoded;
        REQUIRE(DecodeLanEndpoint(keys, role, *words) == lan);
        // Masked: the announced ports are not the plain address words.
        REQUIRE((*words)[2] != lan.port);
        // Another code (or the other role) does not decode it.
        REQUIRE_FALSE(DecodeLanEndpoint(other, role, *words) == lan);
        const Role flipped = role == Role::Host ? Role::Guest : Role::Host;
        REQUIRE_FALSE(DecodeLanEndpoint(keys, flipped, *words) == lan);
    }
    REQUIRE(encoded >= 1);
}

TEST_CASE("P2P BEP 42 ip field", "[network][p2p]") {
    const auto ep = ParseBep42Ip(Bep42Reply(Ip(203, 0, 113, 7), 40000));
    REQUIRE(ep.has_value());
    REQUIRE(ep->ip == Ip(203, 0, 113, 7));
    REQUIRE(ep->port == 40000);

    REQUIRE_FALSE(ParseBep42Ip(Bytes("d1:rd2:id20:abcdefghij0123456789e1:t2:aa1:y1:re")));
    // Only the top-level key counts.
    REQUIRE_FALSE(ParseBep42Ip(Bytes("d1:rd2:ip6:abcdefe1:t2:aa1:y1:re")));
    // Wrong length (IPv6 form is ignored).
    REQUIRE_FALSE(ParseBep42Ip(Bytes("d2:ip4:abcd1:y1:re")));
    // Truncated input.
    REQUIRE_FALSE(ParseBep42Ip(Bytes("d2:ip6:abc")));
    REQUIRE_FALSE(ParseBep42Ip(Bytes("")));
}

TEST_CASE("P2P NAT classification", "[network][p2p]") {
    const Endpoint n1{Ip(1, 1, 1, 1), 6881}, n2{Ip(2, 2, 2, 2), 6881}, n3{Ip(3, 3, 3, 3), 6881},
        n4{Ip(4, 4, 4, 4), 6881};
    const Endpoint pub{Ip(198, 51, 100, 9), 50000};

    SECTION("fewer than three responding nodes: could not determine, not endpoint-independent") {
        NatObserver o;
        REQUIRE(o.Classify() == NatClass::Unknown);
        o.AddSample(n1, pub);
        o.AddSample(n2, pub);
        // Two agreeing nodes are not enough evidence.
        REQUIRE(o.Classify() == NatClass::Unknown);
        REQUIRE(o.Classify() != NatClass::EndpointIndependent);
        REQUIRE_FALSE(o.PublicEndpoint().has_value());
        REQUIRE(std::string{ToString(NatClass::Unknown)} == "could not determine");
        // The unknown class never makes a pair hopeless.
        REQUIRE_FALSE(IsHopeless(NatClass::Unknown, NatClass::Unknown));
    }
    SECTION("endpoint independent") {
        NatObserver o;
        o.AddSample(n1, pub);
        o.AddSample(n2, pub);
        o.AddSample(n3, pub);
        REQUIRE(o.Classify() == NatClass::EndpointIndependent);
        REQUIRE(o.PublicEndpoint() == pub);
    }
    SECTION("repeated node counts once") {
        NatObserver o;
        o.AddSample(n1, pub);
        o.AddSample(n1, Endpoint{pub.ip, 1});
        o.AddSample(n1, pub);
        REQUIRE(o.DistinctNodes() == 1);
    }
    SECTION("one outlier does not break a majority") {
        NatObserver o;
        o.AddSample(n1, pub);
        o.AddSample(n2, pub);
        o.AddSample(n3, pub);
        o.AddSample(n4, Endpoint{pub.ip, 50001});
        REQUIRE(o.Classify() == NatClass::EndpointIndependent);
    }
    SECTION("symmetric") {
        NatObserver o;
        o.AddSample(n1, Endpoint{pub.ip, 50000});
        o.AddSample(n2, Endpoint{pub.ip, 50001});
        o.AddSample(n3, Endpoint{pub.ip, 50002});
        REQUIRE(o.Classify() == NatClass::EndpointDependent);
    }
    SECTION("inconsistent addresses") {
        NatObserver o;
        o.AddSample(n1, Endpoint{Ip(198, 51, 100, 9), 50000});
        o.AddSample(n2, Endpoint{Ip(198, 51, 100, 10), 50000});
        o.AddSample(n3, Endpoint{Ip(198, 51, 100, 11), 50000});
        REQUIRE(o.Classify() == NatClass::Inconsistent);
    }
    REQUIRE(IsHopeless(NatClass::EndpointDependent, NatClass::Inconsistent));
    REQUIRE_FALSE(IsHopeless(NatClass::EndpointDependent, NatClass::EndpointIndependent));
    REQUIRE_FALSE(IsHopeless(NatClass::Unknown, NatClass::EndpointDependent));
}

TEST_CASE("P2P peer authentication", "[network][p2p]") {
    const auto keys = DeriveRoomKeys("24681357", TestKdfParams);
    Handshake host{keys, Role::Host, NatClass::EndpointIndependent, MakeNonce(1)};
    Handshake guest{keys, Role::Guest, NatClass::EndpointDependent, MakeNonce(2)};

    SECTION("mutual verification and equal room passwords") {
        const auto probe = guest.MakeProbe();
        REQUIRE(IsP2PDatagram(probe));
        auto r1 = host.OnDatagram(probe);
        REQUIRE(r1.authentic);
        REQUIRE(r1.reply.has_value());
        // The host has seen the guest's nonce but not yet an echo of its own.
        REQUIRE_FALSE(host.Complete());

        auto r2 = guest.OnDatagram(*r1.reply);
        REQUIRE(r2.authentic);
        REQUIRE(guest.PeerVerified());
        REQUIRE(r2.reply.has_value());

        // The guest's ACK echoes the host's nonce: the host verifies the guest and answers once.
        auto r3 = host.OnDatagram(*r2.reply);
        REQUIRE(r3.authentic);
        REQUIRE(host.Complete());
        REQUIRE(guest.Complete());
        REQUIRE(r3.reply.has_value());
        // No ping-pong: a verified side does not answer further ACKs.
        auto r4 = guest.OnDatagram(*r3.reply);
        REQUIRE(r4.authentic);
        REQUIRE_FALSE(r4.reply.has_value());
        REQUIRE_FALSE(host.OnDatagram(*r2.reply).reply.has_value());

        REQUIRE(host.PeerNat() == NatClass::EndpointDependent);
        REQUIRE(guest.PeerNat() == NatClass::EndpointIndependent);
        REQUIRE(host.RoomPassword() == guest.RoomPassword());
        REQUIRE(host.RoomPassword().size() == 32);
    }
    SECTION("a wrong code is rejected") {
        const auto other = DeriveRoomKeys("24681358", TestKdfParams);
        Handshake intruder{other, Role::Guest, NatClass::Unknown, MakeNonce(3)};
        REQUIRE_FALSE(host.OnDatagram(intruder.MakeProbe()).authentic);
        REQUIRE_FALSE(host.PeerVerified());
    }
    SECTION("tampering is rejected") {
        for (std::size_t i = 0; i < guest.MakeProbe().size(); ++i) {
            auto probe = guest.MakeProbe();
            probe[i] ^= 0x01;
            REQUIRE_FALSE(host.OnDatagram(probe).authentic);
        }
        auto truncated = guest.MakeProbe();
        truncated.pop_back();
        REQUIRE_FALSE(host.OnDatagram(truncated).authentic);
    }
    SECTION("a reflected probe from our own role is rejected") {
        REQUIRE_FALSE(host.OnDatagram(host.MakeProbe()).authentic);
    }
    SECTION("an ACK that does not echo our nonce is rejected") {
        Handshake host2{keys, Role::Host, NatClass::Unknown, MakeNonce(9)};
        const auto ack_for_other_host = host2.OnDatagram(guest.MakeProbe()).reply;
        REQUIRE(ack_for_other_host.has_value());
        // The guest accepts that ACK (it echoes the guest's nonce) ...
        REQUIRE(guest.OnDatagram(*ack_for_other_host).authentic);
        // ... but the original host never accepts an ACK aimed at host2's nonce.
        Handshake guest2{keys, Role::Guest, NatClass::Unknown, MakeNonce(4)};
        const auto ack_from_guest2 = guest2.OnDatagram(host2.MakeProbe()).reply;
        REQUIRE(ack_from_guest2.has_value());
        REQUIRE_FALSE(host.OnDatagram(*ack_from_guest2).authentic);
    }
    SECTION("a probe alone does not verify; a second peer is refused once verified") {
        const auto ack = host.OnDatagram(guest.MakeProbe()).reply;
        REQUIRE(ack.has_value());
        REQUIRE_FALSE(host.PeerVerified());
        const auto guest_ack = guest.OnDatagram(*ack).reply;
        REQUIRE(guest_ack.has_value());
        REQUIRE(host.OnDatagram(*guest_ack).authentic);
        REQUIRE(host.PeerVerified());
        Handshake guest2{keys, Role::Guest, NatClass::Unknown, MakeNonce(5)};
        REQUIRE_FALSE(host.OnDatagram(guest2.MakeProbe()).authentic);
    }
    SECTION("foreign datagrams are not ours") {
        REQUIRE_FALSE(IsP2PDatagram(Bytes("d1:ad2:id20:abcdefghij0123456789e1:q4:ping1:t2:aa1:y1:qe")));
    }
}

namespace {

// A tiny NAT model for the punch machine. Each side has one public endpoint per destination (the same one
// unless it is symmetric) and a filter: a datagram from outside is accepted only when the side has sent to
// that source before (port-restricted) or to that source's address (address-restricted).
struct Side {
    Endpoint announced;
    bool symmetric = false;
    bool address_restricted = false;
    std::set<std::pair<std::uint32_t, std::uint16_t>> opened;
    std::uint16_t next_port = 0;
    std::map<std::pair<std::uint32_t, std::uint16_t>, std::uint16_t> mappings;

    Endpoint MappedFor(const Endpoint& to) {
        if (!symmetric) {
            return announced;
        }
        const auto key = std::make_pair(to.ip, to.port);
        auto it = mappings.find(key);
        if (it == mappings.end()) {
            it = mappings.emplace(key, static_cast<std::uint16_t>(announced.port + 1000 + next_port++))
                     .first;
        }
        return {announced.ip, it->second};
    }
    bool Accepts(const Endpoint& from, const Endpoint& at) const {
        // A symmetric NAT's announced port is the mapping towards the DHT nodes; only per-destination
        // mappings let the peer in.
        if (symmetric &&
            std::none_of(mappings.begin(), mappings.end(),
                         [&](const auto& m) { return m.second == at.port; })) {
            return false;
        }
        if (address_restricted) {
            return std::any_of(opened.begin(), opened.end(),
                               [&](const auto& o) { return o.first == from.ip; });
        }
        return opened.contains({from.ip, from.port});
    }
};

struct Net {
    std::uint32_t lcg = 12345;
    int loss_percent = 0;
    bool Drop() {
        lcg = lcg * 1103515245u + 12345u;
        return static_cast<int>((lcg >> 16) % 100) < loss_percent;
    }
};

struct Run {
    bool connected_a = false;
    bool connected_b = false;
    std::uint64_t ms = 0;
    std::optional<Endpoint> peer_a, peer_b;
    std::size_t datagrams = 0;
};

Run Simulate(Side a, Side b, int loss, std::uint64_t b_delay_ms, PunchConfig cfg = {}) {
    const auto keys = DeriveRoomKeys("11223344", TestKdfParams);
    Handshake ha{keys, Role::Host, NatClass::Unknown, MakeNonce(7)};
    Handshake hb{keys, Role::Guest, NatClass::Unknown, MakeNonce(8)};
    PunchMachine ma{ha, cfg};
    PunchMachine mb{hb, cfg};
    Net net{.loss_percent = loss};
    Run run;

    struct Flight {
        std::uint64_t at;
        bool to_b;
        Endpoint from, dest;
        std::vector<std::uint8_t> data;
    };
    std::vector<Flight> flights;
    const auto send = [&](Side& side, bool to_b, const std::vector<Outgoing>& out, std::uint64_t now) {
        for (const auto& o : out) {
            ++run.datagrams;
            side.opened.insert({o.to.ip, o.to.port});
            const auto from = side.MappedFor(o.to);
            if (!net.Drop()) {
                flights.push_back({now + 20, to_b, from, o.to, o.data});
            }
        }
    };

    const std::uint64_t end = cfg.deadline_ms + cfg.linger_ms + 2000;
    for (std::uint64_t now = 0; now <= end; now += 5) {
        if (now == 0) {
            const Endpoint cand[] = {b.announced};
            ma.AddCandidates(cand, now);
        }
        if (now == b_delay_ms) {
            const Endpoint cand[] = {a.announced};
            mb.AddCandidates(cand, now);
        }
        std::vector<Flight> due;
        std::erase_if(flights, [&](Flight& f) {
            if (f.at <= now) {
                due.push_back(std::move(f));
                return true;
            }
            return false;
        });
        for (auto& f : due) {
            Side& dst = f.to_b ? b : a;
            if (!dst.Accepts(f.from, f.dest)) {
                continue;
            }
            if (f.to_b) {
                send(b, false, mb.OnDatagram(f.from, f.data, now), now);
            } else {
                send(a, true, ma.OnDatagram(f.from, f.data, now), now);
            }
        }
        send(a, true, ma.Tick(now), now);
        send(b, false, mb.Tick(now), now);
        if (ma.GetState() == PunchMachine::State::Connected &&
            mb.GetState() == PunchMachine::State::Connected) {
            break;
        }
        run.ms = now;
    }
    run.connected_a = ma.GetState() == PunchMachine::State::Connected;
    run.connected_b = mb.GetState() == PunchMachine::State::Connected;
    run.peer_a = ma.PeerEndpoint();
    run.peer_b = mb.PeerEndpoint();
    REQUIRE((!run.connected_a || ha.RoomPassword() == hb.RoomPassword()));
    return run;
}

} // namespace

TEST_CASE("P2P punching state machine", "[network][p2p]") {
    // Ordinary public-range values (simulation only; documentation ranges are refused as Special).
    const Side a{.announced = {Ip(81, 2, 69, 1), 40000}};
    const Side b{.announced = {Ip(89, 160, 20, 2), 50000}};

    SECTION("port-restricted cone on both sides, simultaneous") {
        const auto r = Simulate(a, b, 0, 0);
        REQUIRE(r.connected_a);
        REQUIRE(r.connected_b);
        REQUIRE(r.peer_a == b.announced);
        REQUIRE(r.peer_b == a.announced);
        REQUIRE(r.ms < 1500);
    }
    SECTION("the second peer starts late") {
        const auto r = Simulate(a, b, 0, 3000);
        REQUIRE(r.connected_a);
        REQUIRE(r.connected_b);
    }
    SECTION("30 percent loss") {
        const auto r = Simulate(a, b, 30, 200);
        REQUIRE(r.connected_a);
        REQUIRE(r.connected_b);
    }
    SECTION("symmetric against address-restricted learns the new port") {
        Side sa = a;
        sa.symmetric = true;
        Side sb = b;
        sb.address_restricted = true;
        const auto r = Simulate(sa, sb, 0, 0);
        REQUIRE(r.connected_a);
        REQUIRE(r.connected_b);
        REQUIRE(r.peer_b.has_value());
        REQUIRE(r.peer_b->port != a.announced.port);
    }
    SECTION("symmetric on both sides times out") {
        Side sa = a;
        sa.symmetric = true;
        Side sb = b;
        sb.symmetric = true;
        PunchConfig cfg;
        cfg.deadline_ms = 2000;
        const auto r = Simulate(sa, sb, 0, 0, cfg);
        REQUIRE_FALSE(r.connected_a);
        REQUIRE_FALSE(r.connected_b);
    }
    SECTION("no path at all times out") {
        PunchConfig cfg;
        cfg.deadline_ms = 1000;
        const auto r = Simulate(a, b, 100, 0, cfg);
        REQUIRE_FALSE(r.connected_a);
        REQUIRE_FALSE(r.connected_b);
    }
}
