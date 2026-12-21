// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "network/p2p/auth.h"
#include "network/p2p/dht_node.h"
#include "network/p2p/os_random.h"
#include "network/p2p/session.h"

namespace Network::P2P {

namespace {

std::uint64_t NowMs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

AnnounceKind KindFor(NatClass nat) {
    return nat == NatClass::EndpointDependent || nat == NatClass::Inconsistent
               ? AnnounceKind::Symmetric
               : AnnounceKind::Punchable;
}

Role Other(Role role) {
    return role == Role::Host ? Role::Guest : Role::Host;
}

} // namespace

void SessionOptions::ApplyTestEnvironment() {
    if (const char* port = std::getenv("EDEN_P2P_LOCAL_PORT")) {
        const long value = std::strtol(port, nullptr, 10);
        // Exact decimal only (strtol would accept prefixes, signs and trailing junk).
        const std::string_view text{port};
        const bool digits = !text.empty() && text.size() <= 5 &&
                            std::all_of(text.begin(), text.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
        if (digits && value > 0 && value < 65536) {
            local_port = static_cast<std::uint16_t>(value);
        }
    }
    if (const char* no_lan = std::getenv("EDEN_P2P_NO_LAN"); no_lan && std::string_view{no_lan} == "1") {
        same_nat_path = false;
    }
}

const char* Describe(Failure failure) {
    switch (failure) {
    case Failure::None:
        return "No error.";
    case Failure::Busy:
        return "Another direct connection is already in progress.";
    case Failure::NoRandomness:
        return "The system random number generator is unavailable.";
    case Failure::InvalidCode:
        return "The room code must be eight digits.";
    case Failure::SocketError:
        return "Could not open a UDP socket.";
    case Failure::DhtUnreachable:
        return "Could not reach the peer-to-peer network (DHT). Check the internet connection.";
    case Failure::CodeNotFound:
        return "No room with this code was found. Check the code and that the other player is "
               "still waiting.";
    case Failure::CodeExpired:
        return "Nobody joined before the room code expired.";
    case Failure::BothSymmetric:
        return "Both networks use symmetric NAT, so a direct connection is not possible.";
    case Failure::PunchTimeout:
        return "The other player was found, but a direct connection could not be made through "
               "the networks' firewalls.";
    case Failure::Cancelled:
        return "Cancelled.";
    }
    return "Unknown error.";
}

const char* Describe(Phase phase) {
    switch (phase) {
    case Phase::DerivingKey:
        return "Preparing the room code";
    case Phase::JoiningDht:
        return "Joining the peer-to-peer network";
    case Phase::DetectingNat:
        return "Detecting the network type";
    case Phase::WaitingForPeer:
        return "Waiting for the other player";
    case Phase::Punching:
        return "Connecting directly";
    case Phase::Connected:
        return "Connected";
    case Phase::Failed:
        return "Failed";
    }
    return "";
}

std::unique_ptr<Session> Session::Host(SessionOptions options, ProgressFn on_progress,
                                       DoneFn on_done) {
    auto code = GenerateRoomCode();
    std::unique_ptr<Session> session{new Session(Role::Host, code.value_or(std::string{}),
                                                 std::move(options), std::move(on_progress),
                                                 std::move(on_done))};
    session->worker = std::thread([s = session.get()] { s->Run(); });
    return session;
}

std::unique_ptr<Session> Session::Join(std::string_view code, SessionOptions options,
                                       ProgressFn on_progress, DoneFn on_done) {
    auto normalized = NormalizeRoomCode(code);
    std::unique_ptr<Session> session{new Session(Role::Guest, normalized.value_or(std::string{}),
                                                 std::move(options), std::move(on_progress),
                                                 std::move(on_done))};
    session->worker = std::thread([s = session.get()] { s->Run(); });
    return session;
}

Session::Session(Role role_, std::string code_, SessionOptions options_, ProgressFn on_progress_,
                 DoneFn on_done_)
    : role{role_}, code{std::move(code_)}, options{std::move(options_)},
      on_progress{std::move(on_progress_)}, on_done{std::move(on_done_)} {
    if (options.bootstrap_nodes.empty()) {
        options.bootstrap_nodes = DefaultBootstrapNodes();
    }
}

Session::~Session() {
    cancelled = true;
    if (worker.joinable()) {
        worker.join();
    }
}

void Session::Run() {
    Failure failure = Failure::None;
    auto connection = RunInner(failure);
    if (on_done) {
        on_done(std::move(connection), failure);
    }
}

std::optional<Connection> Session::RunInner(Failure& failure) {
    Progress progress;
    std::uint64_t last_report = 0;
    const auto report = [&](bool force) {
        const auto now = NowMs();
        if (on_progress && (force || now >= last_report + 500)) {
            last_report = now;
            on_progress(progress);
        }
    };
    const auto set_phase = [&](Phase phase) {
        progress.phase = phase;
        report(true);
    };
    const auto fail = [&](Failure why) -> std::optional<Connection> {
        failure = why;
        progress.phase = Phase::Failed;
        report(true);
        return std::nullopt;
    };

    if (code.empty()) {
        return fail(role == Role::Host ? Failure::NoRandomness : Failure::InvalidCode);
    }

    set_phase(Phase::DerivingKey);
    const RoomKeys keys = DeriveRoomKeys(code, options.kdf);
    if (cancelled) {
        return fail(Failure::Cancelled);
    }

    Nonce16 nonce{};
    if (!OsRandomBytes(nonce.data(), nonce.size())) {
        return fail(Failure::NoRandomness);
    }

    set_phase(Phase::JoiningDht);
    DhtNode dht;
    std::string error;
    if (!dht.Open(options.local_port, options.allow_loopback, error)) {
        return fail(error.starts_with("another") ? Failure::Busy : Failure::SocketError);
    }
    const std::uint16_t local_port = dht.LocalPort();
    dht.SetMinReporters(options.min_value_reporters);
    if (dht.Bootstrap(options.bootstrap_nodes) == 0) {
        return fail(Failure::DhtUnreachable);
    }

    // Datagrams of ours that arrive before the punch machine exists are kept and replayed.
    std::vector<std::pair<Endpoint, std::vector<std::uint8_t>>> early;
    const auto keep_early = [&](const Endpoint& from, std::span<const std::uint8_t> data) {
        if (early.size() < 32) {
            early.emplace_back(from, std::vector<std::uint8_t>(data.begin(), data.end()));
        }
    };

    const std::uint64_t join_start = NowMs();
    while (dht.GoodNodes() < options.min_good_nodes) {
        if (cancelled) {
            return fail(Failure::Cancelled);
        }
        const auto elapsed = NowMs() - join_start;
        if (elapsed >= options.dht_join_timeout_ms) {
            break;
        }
        // Iterative searches work with a handful of nodes; don't wait for a full table.
        if (elapsed >= options.dht_settle_ms && dht.GoodNodes() >= options.min_good_nodes_settled) {
            break;
        }
        dht.Poll(100, keep_early);
        progress.dht_nodes = dht.GoodNodes();
        progress.nat_samples = static_cast<int>(dht.Nat().DistinctNodes());
        report(false);
    }
    if (dht.GoodNodes() == 0) {
        return fail(Failure::DhtUnreachable);
    }

    // BEP 42: nodes that answered us reported the address they saw. Searching our own announce ids also
    // contacts more nodes, which adds samples; give the classifier a short while to reach three.
    set_phase(Phase::DetectingNat);
    // Warm up on the peer's id (searched later anyway), not our own: a running pure search would hold back
    // our announce on the same id until it ends.
    const Id20 warm_id = keys.IdFor(Other(role), AnnounceKind::Punchable);
    dht.Search(warm_id, false);
    const std::uint64_t nat_start = NowMs();
    while (dht.Nat().Classify() == NatClass::Unknown &&
           NowMs() < nat_start + options.nat_wait_ms) {
        if (cancelled) {
            return fail(Failure::Cancelled);
        }
        dht.Poll(100, keep_early);
        progress.dht_nodes = dht.GoodNodes();
        progress.nat_samples = static_cast<int>(dht.Nat().DistinctNodes());
        report(false);
    }
    const NatClass local_nat = dht.Nat().Classify();
    progress.local_nat = local_nat;

    Handshake handshake{keys, role, local_nat, nonce};
    PunchConfig punch_config = options.punch;
    punch_config.accept_private = options.same_nat_path;
    punch_config.accept_loopback = options.allow_loopback;
    PunchMachine punch{handshake, punch_config};

    const auto send_all = [&](const std::vector<Outgoing>& out) {
        for (const auto& o : out) {
            dht.SendTo(o.to, o.data);
        }
    };
    const auto on_datagram = [&](const Endpoint& from, std::span<const std::uint8_t> data) {
        send_all(punch.OnDatagram(from, data, NowMs()));
    };
    for (const auto& [from, data] : early) {
        on_datagram(from, data);
    }
    early.clear();

    set_phase(Phase::WaitingForPeer);
    const Id20& own_id = keys.IdFor(role, KindFor(local_nat));
    const Role peer_role = Other(role);
    const Id20& peer_punchable = keys.IdFor(peer_role, AnnounceKind::Punchable);
    const Id20& peer_symmetric = keys.IdFor(peer_role, AnnounceKind::Symmetric);
    // Our LAN endpoint: the interface the OS routes to the internet through (a route lookup, nothing sent).
    const Endpoint own_lan{DhtNode::LocalAddressTowards(Endpoint{0xC6336401u /* TEST-NET-2 */, 9}),
                           local_port};
    const auto own_lan_words = options.same_nat_path && own_lan.IsValid() ? EncodeLanEndpoint(keys, role, own_lan)
                                                 : std::optional<std::array<std::uint16_t, 3>>{};
    std::array<std::uint16_t, 3> peer_lan_words{};
    const bool local_hopeless = KindFor(local_nat) == AnnounceKind::Symmetric;

    const std::uint64_t wait_start = NowMs();
    const std::uint64_t wait_limit =
        role == Role::Host ? options.host_lifetime_ms : options.guest_find_timeout_ms;
    // The guest keeps searching for its whole find window; punching a first, unworkable path must not cut it
    // short. (The host's window is the code lifetime; its punching stays bounded by the deadline and cap.)
    if (role == Role::Guest) {
        punch.SetDiscoveryOpenUntil(wait_start + wait_limit);
    }
    std::uint64_t next_announce = 0;
    std::uint64_t next_search = 0;
    bool found_symmetric_peer = false;
    std::uint64_t symmetric_found_ms = 0;

    while (true) {
        if (cancelled) {
            return fail(Failure::Cancelled);
        }
        const auto now = NowMs();
        const auto state = punch.GetState();
        if (state == PunchMachine::State::Connected) {
            break;
        }
        if (state == PunchMachine::State::TimedOut) {
            return fail(Failure::PunchTimeout);
        }
        if (state == PunchMachine::State::Waiting && now >= wait_start + wait_limit) {
            if (found_symmetric_peer) {
                return fail(Failure::BothSymmetric);
            }
            return fail(role == Role::Host ? Failure::CodeExpired : Failure::CodeNotFound);
        }
        // Keep announcing and searching while punching: another path (a same-LAN hint, the peer's other
        // entry) may arrive after the first candidate.
        if (state == PunchMachine::State::Waiting || state == PunchMachine::State::Punching) {
            if (now >= next_announce) {
                // Announcing (with implied_port) publishes the NAT mapping of this very socket. The LAN words
                // publish the masked LAN endpoint, for a peer behind the same NAT.
                dht.Search(own_id, true);
                if (own_lan_words) { // empty when the same-NAT path is off
                    for (int w = 0; w < RoomKeys::LanWords; ++w) {
                        dht.Search(keys.LanIdFor(role, w), true, false, (*own_lan_words)[w]);
                    }
                }
                next_announce = now + options.announce_interval_ms;
            }
            if (now >= next_search) {
                dht.Search(peer_punchable, false);
                dht.Search(peer_symmetric, false);
                for (int w = 0; w < RoomKeys::LanWords && options.same_nat_path; ++w) {
                    dht.Search(keys.LanIdFor(peer_role, w), false);
                }
                next_search = now + options.search_interval_ms;
            }
        }
        if (state != PunchMachine::State::Waiting && progress.phase == Phase::WaitingForPeer) {
            set_phase(Phase::Punching);
        }

        auto punchable = dht.TakePeers(peer_punchable);
        auto symmetric = dht.TakePeers(peer_symmetric);
        if (!symmetric.empty() && local_hopeless) {
            // Two symmetric NATs cannot be punched. Refuse soon, unless another path (a punchable entry or a
            // same-LAN hint) shows up within a few seconds.
            if (!found_symmetric_peer) {
                found_symmetric_peer = true;
                symmetric_found_ms = now;
            }
            symmetric.clear();
        }
        if (found_symmetric_peer && punch.GetState() == PunchMachine::State::Waiting &&
            now >= symmetric_found_ms + options.search_interval_ms * 2) {
            return fail(Failure::BothSymmetric);
        }
        // Same-NAT path: the peer's three LAN words, taken only from entries published from our own public
        // address (the peer shares our NAT, whose public endpoint we cannot reach without hairpinning). Both
        // sides then probe each other's LAN endpoint directly, which also opens host firewalls.
        for (int w = 0; w < RoomKeys::LanWords; ++w) {
            for (const auto& entry : dht.TakePeers(keys.LanIdFor(peer_role, w))) {
                if (dht.Nat().SawPublicIp(entry.ip)) {
                    peer_lan_words[w] = entry.port;
                }
            }
        }
        const auto report_candidates = [&](const char* source, std::span<const Endpoint> list) {
            if (options.on_candidate) {
                for (const auto& ep : list) {
                    if (std::find(punch.Candidates().begin(), punch.Candidates().end(), ep) ==
                        punch.Candidates().end()) {
                        options.on_candidate(source, ep);
                    }
                }
            }
            punch.AddCandidates(list, now);
        };
        if (options.same_nat_path &&
            std::all_of(peer_lan_words.begin(), peer_lan_words.end(),
                        [](std::uint16_t v) { return v != 0; })) {
            const Endpoint lan[] = {DecodeLanEndpoint(keys, peer_role, peer_lan_words)};
            // The same-NAT path only ever targets a private (RFC 1918 / RFC 6598) address.
            if (lan[0].IsValid() && ScopeOf(lan[0].ip) == AddressScope::Private) {
                report_candidates("lan-words", lan);
            }
        }
        // Public entries may only point at public unicast addresses (loopback only in the offline test).
        const auto keep_public = [&](std::vector<Endpoint>& list) {
            std::erase_if(list, [&](const Endpoint& ep) {
                const auto scope = ScopeOf(ep.ip);
                return !(scope == AddressScope::PublicUnicast ||
                         (scope == AddressScope::Loopback && options.allow_loopback));
            });
        };
        keep_public(punchable);
        keep_public(symmetric);
        report_candidates("public-punchable", punchable);
        report_candidates("public-symmetric", symmetric);
        progress.candidates = static_cast<int>(punch.Candidates().size());

        send_all(punch.Tick(now));
        dht.Poll(20, on_datagram);
        progress.dht_nodes = dht.GoodNodes();
        progress.nat_samples = static_cast<int>(dht.Nat().DistinctNodes());
        progress.peer_nat = handshake.PeerNat();
        const auto [values, reports] = dht.RawValueStats(peer_punchable);
        progress.peer_values = static_cast<int>(values);
        progress.peer_value_reports = static_cast<int>(reports);
        progress.searches = static_cast<int>(dht.RunningSearches());
        report(false);
    }

    const auto peer = punch.PeerEndpoint();
    if (!peer) {
        return fail(Failure::PunchTimeout);
    }

    Connection connection;
    connection.role = role;
    connection.local_port = local_port;
    connection.peer = *peer;
    connection.room_password = handshake.RoomPassword();
    connection.local_nat = local_nat;
    connection.peer_nat = handshake.PeerNat();
    connection.punch_ms = punch.TimeToConnectMs();

    // Free the port for Eden's room transport; the NAT mapping to the peer stays open for a while.
    dht.Close();
    progress.peer_nat = connection.peer_nat;
    set_phase(Phase::Connected);
    return connection;
}

} // namespace Network::P2P
