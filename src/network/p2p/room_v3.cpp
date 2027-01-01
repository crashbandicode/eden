// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The secure room on the session worker (adapter with eden_room_v3.h). One adapter handle per
// attempt, ticked only from this worker; the host's handle moves to the room's ENet thread after the hand-off for
// the bounded final-reply repair. Logs and marks never carry a code, address, port, key or id.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "network/p2p/room_v3.h"
#include "network/p2p/session.h"

namespace Network::P2P {

std::string_view RoomV3MarkName(std::uint32_t step) {
    // The adapter's step numbers (EDEN_ROOM_V3_MARK_*), frozen with the caller API.
    switch (step) {
    case 0:
        return "overflow";
    case 1:
        return "derive";
    case 2:
        return "published";
    case 3:
        return "code_ready";
    case 4:
        return "peer_seen";
    case 5:
        return "punch_sent";
    case 6:
        return "punch_received";
    case 7:
        return "confirmed";
    case 8:
        return "next_prepared";
    case 9:
        return "next_ack";
    case 10:
        return "next_ready";
    case 11:
        return "refreshing";
    // Connect-timing trace fields: first publication steps and which path admitted the Hello.
    case 12:
        return "main_token";
    case 13:
        return "main_announce";
    case 14:
        return "main_ack";
    case 15:
        return "ready_sent";
    case 16:
        return "ready_received";
    case 17:
        return "hello_sent";
    case 18:
        return "hello_direct";
    case 19:
        return "hello_after_ready";
    case 20:
        return "challenge_sent";
    case 21:
        return "challenge_received";
    case 22:
        return "hello_retry_advanced";
    // Later marks (23-28 unassigned): what became of a promoted Hello retry. Names only; an adapter without
    // these marks never emits them.
    case 29:
        return "hello_retry_sent";
    case 30:
        return "hello_retry_deferred";
    case 31:
        return "hello_retry_refused";
    case 32:
        return "lan_solicit_sent";
    case 33:
        return "lan_solicit_refused";
    case 34:
        return "lan_solicit_challenge";
    // Telemetry only (adapter 4e04c17): a join that repeats an already admitted member's group.
    case 35:
        return "duplicate_join_group";
    }
    return "unknown";
}

} // namespace Network::P2P

#ifndef EDEN_P2P_ROOM_V3

// Built without the secure room (an adapter without eden_room_v3.h, EDEN_P2P_ALLOW_LEGACY_ROOM=ON, or no adapter):
// sessions use the legacy path; nothing here is reachable.
namespace Network::P2P {

bool RoomV3Available() {
    return false;
}

RoomV3Replay::RoomV3Replay(void* handle_, Clock clock_) : handle{handle_}, clock{std::move(clock_)} {}

RoomV3Replay::~RoomV3Replay() = default;

bool RoomV3Replay::Reply(const Endpoint&, std::span<const std::uint8_t>,
                         std::array<std::uint8_t, RoomV3PacketLen>&) noexcept {
    return false;
}

void RoomV3Replay::Stop() noexcept {}

std::optional<Connection> Session::RunSecure(Failure& failure) {
    failure = Failure::BackendUnavailable;
    return std::nullopt;
}

} // namespace Network::P2P

#else

#include "common/logging.h"
#include "eden_room_v3.h"
#include "monocypher.h"
#include "network/p2p/bootstrap_dns.h"
#include "network/p2p/dht_node.h"
#include "network/p2p/direct_path.h"
#include "network/p2p/lan.h"
#include "network/p2p/os_random.h"
#include "network/p2p/pair_engine.h"
#ifdef EDEN_P2P_MEMBER_ADMISSION
#include "network/p2p/admission_guest.h"
#endif
#include "network/p2p/room_code.h"
#include "network/p2p/room_v3_abi.h"

static_assert(EDEN_ROOM_V3_PACKET_LEN == Network::P2P::RoomV3PacketLen);
// RoomV3MarkName's table (compiled in every build) follows these step numbers.
static_assert(EDEN_ROOM_V3_MARK_OVERFLOW == 0 && EDEN_ROOM_V3_MARK_DERIVE == 1 &&
              EDEN_ROOM_V3_MARK_PUBLISHED == 2 && EDEN_ROOM_V3_MARK_READY == 3 &&
              EDEN_ROOM_V3_MARK_PEER_SEEN == 4 && EDEN_ROOM_V3_MARK_PUNCH_SENT == 5 &&
              EDEN_ROOM_V3_MARK_PUNCH_RECEIVED == 6 && EDEN_ROOM_V3_MARK_CONFIRMED == 7 &&
              EDEN_ROOM_V3_MARK_NEXT_PREPARED == 8 && EDEN_ROOM_V3_MARK_NEXT_ACK == 9 &&
              EDEN_ROOM_V3_MARK_NEXT_READY == 10 && EDEN_ROOM_V3_MARK_REFRESHING == 11);
static_assert(EDEN_ROOM_V3_MARK_MAIN_TOKEN == 12 && EDEN_ROOM_V3_MARK_MAIN_ANNOUNCE == 13 &&
              EDEN_ROOM_V3_MARK_MAIN_ACK == 14 && EDEN_ROOM_V3_MARK_READY_SENT == 15 &&
              EDEN_ROOM_V3_MARK_READY_RECEIVED == 16 && EDEN_ROOM_V3_MARK_HELLO_SENT == 17 &&
              EDEN_ROOM_V3_MARK_HELLO_DIRECT == 18 && EDEN_ROOM_V3_MARK_HELLO_AFTER_READY == 19 &&
              EDEN_ROOM_V3_MARK_CHALLENGE_SENT == 20 && EDEN_ROOM_V3_MARK_CHALLENGE_RECEIVED == 21 &&
              EDEN_ROOM_V3_MARK_HELLO_RETRY_ADVANCED == 22);

namespace Network::P2P {

void RoomAbi::LogRoomFull(std::span<const eden_room_v3_room_full> records) {
    for (const auto& record : records) {
        if (record.dropped != 0) {
            LOG_INFO(Network, "Code room full: {} records dropped", record.dropped);
            continue;
        }
        LOG_INFO(Network, "Code room full: capacity={} members={} attaching={} reserved={} same_group={}",
                 record.capacity, record.members, record.attaching, record.reserved, record.same_group);
    }
}

namespace {

/// Worker tick period. The adapter's own timers (punch, retransmit, rotation) run off the clock passed to tick.
constexpr auto TickPeriod = std::chrono::milliseconds(10);
constexpr std::uint64_t ContactsEveryMs = 500;

using RoomAbi::FromAbi;
using RoomAbi::OsEntropy;
using RoomAbi::SteadyMs;
using RoomAbi::ToAbi;
using RoomAbi::UtcSeconds;

/// The Eden room password (the adapter's exporter, the derivation SSC shares): 32 lowercase hex characters from the
/// confirmed session key. Eden passes it to Room::Create and RoomMember::Join itself; it is never shown or logged.
bool RoomPassword(const eden_room_v3_handoff& handoff, std::string& out) {
    std::uint8_t hex[32]{};
    const auto rc = eden_room_v3_room_password(&handoff, hex);
    if (rc == EDEN_DHT_OK) {
        out.assign(reinterpret_cast<const char*>(hex), sizeof(hex));
    }
    crypto_wipe(hex, sizeof(hex));
    return rc == EDEN_DHT_OK;
}

/// Why a guest's join window ended without a hand-off, from what the adapter reports.
Failure GuestEnd(const eden_room_v3_poll& polled, std::uint32_t contacts, bool offline) {
    if (polled.incompatible_frames > 0) {
        return Failure::IncompatibleVersion;
    }
    if ((polled.progress_flags & EDEN_ROOM_V3_PEER_RECORD_SEEN) != 0) {
        return Failure::NoSecureAnswer;
    }
    if ((polled.progress_flags & EDEN_ROOM_V3_SYMMETRIC_PEER_SEEN) != 0) {
        return Failure::NoDirectRoute;
    }
    if (contacts == 0 && !offline) {
        return Failure::DhtUnreachable;
    }
    return Failure::CodeInvalidOrExpired;
}

/// The one adapter call that moves the socket: the output starts at the sentinel, and the owner is armed
/// only on success, so a failed take changes neither. A success without a socket is treated as a failure.
std::uint32_t TakeSocket(eden_room_v3_handle* handle, eden_room_v3_handoff& handoff, Network::AdoptedSocket& owner) {
    std::uintptr_t native = Network::AdoptedSocket::Invalid;
    const auto rc = eden_room_v3_take_socket(handle, &handoff, &native);
    if (rc != EDEN_DHT_OK) {
        return rc;
    }
    if (native == Network::AdoptedSocket::Invalid) {
        return EDEN_DHT_INVALID;
    }
    owner = Network::AdoptedSocket{native};
    return EDEN_DHT_OK;
}

struct HandleGuard {
    eden_room_v3_handle* handle = nullptr;
    ~HandleGuard() {
        if (handle != nullptr) {
            eden_room_v3_stop(&handle);
        }
    }
    eden_room_v3_handle* Release() {
        return std::exchange(handle, nullptr);
    }
};

#ifdef EDEN_P2P_ROOM_M1
/// A multi-member guest's answer to the room's challenge: the adapter handle that verified the Grant computes the
/// attach proof over the challenge and the Join's fields. The last copy of the prover (the member drops it when the
/// Join ends) stops the handle. Calls are serialised; the member's service thread makes them.
struct GuestHandle {
    std::mutex mutex;
    eden_room_v3_handle* handle = nullptr;
    ~GuestHandle() {
        if (handle != nullptr) {
            eden_room_v3_stop(&handle);
        }
    }
};

Network::CodeRoomProver MakeGuestProver(std::shared_ptr<GuestHandle> holder) {
    return [holder](const Network::CodeRoomChallenge& challenge,
                    std::span<const std::uint8_t> fields) -> std::optional<Network::CodeRoomProof> {
        std::lock_guard lock{holder->mutex};
        if (holder->handle == nullptr) {
            return std::nullopt;
        }
        using Challenge = const std::uint8_t[16];
        using Proof = std::uint8_t[32];
        Network::CodeRoomProof proof{};
        const auto rc = eden_room_m1_attach_proof(holder->handle, reinterpret_cast<Challenge*>(challenge.data()),
                                                  fields.data(), fields.size(),
                                                  reinterpret_cast<Proof*>(proof.data()));
        if (rc != EDEN_DHT_OK) {
            return std::nullopt;
        }
        return proof;
    };
}
#endif
} // namespace

bool RoomV3Available() {
    return true;
}

RoomV3Replay::RoomV3Replay(void* handle_, Clock clock_)
    : handle{handle_}, clock{clock_ ? std::move(clock_) : Clock{SteadyMs}} {}

RoomV3Replay::~RoomV3Replay() {
    Stop();
}

bool RoomV3Replay::Reply(const Endpoint& from, std::span<const std::uint8_t> datagram,
                         std::array<std::uint8_t, RoomV3PacketLen>& reply) noexcept {
    if (handle == nullptr || datagram.size() != RoomV3PacketLen) {
        return false;
    }
    using Packet = const std::uint8_t[EDEN_ROOM_V3_PACKET_LEN];
    using Out = std::uint8_t[EDEN_ROOM_V3_PACKET_LEN];
    const auto rc = eden_room_v3_replay(static_cast<eden_room_v3_handle*>(handle), ToAbi(from),
                                        reinterpret_cast<Packet*>(datagram.data()), clock(),
                                        reinterpret_cast<Out*>(reply.data()));
    return rc == EDEN_DHT_OK;
}

void RoomV3Replay::Stop() noexcept {
    if (handle != nullptr) {
        auto* h = static_cast<eden_room_v3_handle*>(handle);
        eden_room_v3_stop(&h);
        handle = nullptr;
    }
}

std::optional<Connection> Session::RunSecure(Failure& failure) {
#ifdef EDEN_P2P_ROOM_M1
    if (role == Role::Host) {
        return RunHub(failure); // a multi-member room: the hub owns the socket from the start
    }
#endif
    const std::function<std::uint64_t()> now_ms =
        options.clock_ms ? options.clock_ms : std::function<std::uint64_t()>{SteadyMs};
    const bool host = role == Role::Host;
    Progress progress;
    std::uint64_t last_report = 0;
    const auto report = [&](bool force) {
        const auto now = SteadyMs();
        if (on_progress && (force || now >= last_report + 500)) {
            last_report = now;
            on_progress(progress);
        }
    };
    const auto set_phase = [&](Phase phase) {
        if (progress.phase != phase) {
            progress.phase = phase;
            report(true);
        }
    };
    const auto strace = [&](const std::string& line) {
        if (options.trace) {
            options.trace("secure " + line);
        }
    };
    // Persistent routing state. Declared before the handle's guard, so its commit (the one file write)
    // runs after the handle is stopped. Default off; the cold switch always wins (routing_cache.h).
    RoutingAttempt routing{options.routing_store, options.routing_adapter, options.routing_cold,
                           [&](const std::string& note) { strace(note); }};
    const auto fail = [&](Failure why) -> std::optional<Connection> {
        routing.Export(UtcSeconds()); // before the adapter lets go of the room (once; a no-op after take)
        failure = why;
        progress.phase = Phase::Failed;
        report(true);
        return std::nullopt;
    };

    std::array<std::uint8_t, 8> digits{};
    if (!host) {
        if (code.size() != digits.size()) {
            return fail(Failure::InvalidCode);
        }
        std::copy(code.begin(), code.end(), digits.begin());
    }

    // Bootstrap DNS runs alongside the key derivation; contacts are seeded as the answers arrive.
    BootstrapResolver resolver;
    resolver.Start(options.bootstrap_nodes, options.bootstrap_dns_timeout_ms);
    progress.phase = Phase::DerivingKey;
    report(true);

    eden_room_v3_config config{};
    config.version = EDEN_ROOM_V3;
    config.size = sizeof(config);
    config.host = host ? 1 : 0;
    config.entropy = &OsEntropy;
    config.entropy_context = nullptr;
    const std::uint16_t port = RoomAbi::ConfigureLan(config, options, host);
    progress.lan_broadcast = config.use_lan == 1 && !options.allow_loopback;

    // Adapter marks count from the now_ms given to open; the product's acceptance came earlier. The offset
    // between the two is carried once, as the "open" mark, and added to every adapter mark.
    std::uint64_t open_offset = 0;
    eden_room_v3_handle* raw = nullptr;
    const auto open_room = [&](std::uint16_t bind_port) {
        config.bind = ToAbi(Endpoint{options.allow_loopback ? 0x7F000001u : 0u, bind_port});
        open_offset = timeline->Elapsed();
        const std::uint64_t now = timeline->Now();
        const std::uint8_t(*code_in)[8] =
            host ? nullptr : reinterpret_cast<const std::uint8_t(*)[8]>(digits.data());
        return eden_room_v3_open(&config, nullptr, 0, code_in, nullptr, UtcSeconds(), now, &raw);
    };
    // Which port the room socket got, for the open trace line (the same classes SSC logs): "set" = an explicitly
    // configured port, "os" = an OS-chosen port.
    const char* const port_class = port == 0 ? "os" : "set";
    std::uint32_t rc = open_room(port);
    crypto_wipe(digits.data(), digits.size());
    if (rc != EDEN_DHT_OK || raw == nullptr) {
        strace("open rc=" + std::to_string(rc));
        if (rc == EDEN_DHT_INVALID) {
            return fail(host ? Failure::SocketError : Failure::InvalidCode);
        }
        return fail(Failure::SocketError);
    }
    HandleGuard guard{raw};
    // 0.3.2: member admission only when this handle took the flag (a refused enable: the join runs exactly as
    // without it, take_guest included).
    [[maybe_unused]] bool member_admission = false;
#ifdef EDEN_P2P_ROOM_ROUTING
    // 0.3.2 (R1224): offer in-room routing before the first tick (the same helper as the hub's).
    if (const auto not_offered = RoomAbi::OfferRoomRouting(raw, options); !not_offered.empty()) {
        strace(not_offered);
    } else {
        member_admission = options.member_admission;
#ifdef EDEN_P2P_VOLUNTEER
        // 0.3.2: the outside attempt (a volunteer, about 6 s into a silent Join; direct and member paths win). Using a
        // volunteer needs no setting. Refused (counted): this Join runs member admission alone, exactly as before.
        if (const auto not_outside = RoomAbi::OfferOutsideAdmission(raw, options); !not_outside.empty()) {
            strace(not_outside);
        }
#endif
    }
#endif
#ifdef EDEN_P2P_MEMBER_ADMISSION
    if (!host) {
        // 0.3.4: Eden can host a room of eight; the creator reads this when it hands the room over (HandOverPasses).
        bool eight = true;
#ifdef EDEN_P2P_PLANNED_FIXTURES
        eight = !options.test_without_hosts_eight; // test builds only
#endif
        if (const auto enabled = eden_room_m3c_hosts_eight_enable(raw, eight ? 1 : 0); enabled != EDEN_DHT_OK) {
            strace("hosts eight not offered rc=" + std::to_string(enabled));
        }
        // 0.3.4: this player follows or takes a room as often as its host changes (FollowHandOvers). A host that took
        // its room over hands it on only when everybody who stays said so.
        bool again = true;
#ifdef EDEN_P2P_PLANNED_FIXTURES
        again = !options.test_without_moves_again; // test builds only
#endif
        if (const auto enabled = eden_room_m3c_moves_again_enable(raw, again ? 1 : 0); enabled != EDEN_DHT_OK) {
            strace("moves again not offered rc=" + std::to_string(enabled));
        }
    }
#endif
    eden_room_v3_handle* const handle = raw;
    if (!host && !options.allow_loopback) {
        // 0.3.4: before the first tick. Refused (no hop limit on this socket): the Join speaks first, as before.
        const bool first = eden_room_v3_host_first(handle, RoomAbi::HostFirstMs, RoomAbi::OpeningHops) == EDEN_DHT_OK;
        strace(std::string{"order host_first="} + (first ? "1" : "0"));
        timeline->MarkAt(first ? "order_host_first" : "order_joiner_first", open_offset, "caller");
    }
    auto lan_follow = RoomAbi::FollowLan(config, options);
#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
    std::optional<InterfaceInfo> local_pair_interface;
    Endpoint local_pair_endpoint{};
    if (RoomAbi::LocalPairReportsEnabled && !host && options.same_nat_path && !options.allow_loopback &&
        config.use_lan != 0) {
        const auto interfaces = ListInterfaces(true);
        const auto source = RoomAbi::LocalPairRouteSource(interfaces);
        // The interfaces are listed again here: a VPN that went up or down since ConfigureLan may give another
        // LAN. Only the LAN the room was opened with may be reported.
        const std::uint32_t opened = RoomAbi::GetIpv4(config.lan_ipv4);
        eden_dht_endpoint bound{};
        if (const auto selected = source == opened ? RoomAbi::LocalPairInterface(interfaces, source) : std::nullopt;
            selected && eden_room_v3_bound(handle, &bound) == EDEN_DHT_OK && FromAbi(bound).port >= 1024 &&
            eden_room_enable_local_reports(handle) == EDEN_DHT_OK) {
            local_pair_interface = selected;
            local_pair_endpoint = {source, FromAbi(bound).port};
        }
    }
#endif
    timeline->MarkAt("open", open_offset, "caller");
    // The port class as a product mark too (port_lan / port_set / port_os), because the open trace line
    // below reaches only callers with a trace sink (the game-less tool), not the Qt or Android product log.
    timeline->MarkAt(std::string{"port_"} + port_class, open_offset, "caller");

    // Step marks: the adapter's exact transition times (ms from open's now_ms), drained after open, after
    // every tick including the terminal one, and after take. An overflow mark means marks were dropped, so the
    // timing row is invalid; it is traced and passed on as the "overflow" step.
    RoomV3DhtEvidence evidence;
    bool overflowed = false;
    const auto drain = [&] {
        eden_room_v3_mark mark{};
        while (eden_room_v3_next_mark(handle, &mark) == EDEN_DHT_OK) {
            evidence.Observe(mark.step == EDEN_ROOM_V3_MARK_MAIN_TOKEN ||
                                 mark.step == EDEN_ROOM_V3_MARK_MAIN_ACK ||
                                 mark.step == EDEN_ROOM_V3_MARK_PUBLISHED ||
                                 mark.step == EDEN_ROOM_V3_MARK_NEXT_ACK,
                             false, mark.step == EDEN_ROOM_V3_MARK_PEER_SEEN, 0);
            if (mark.step == EDEN_ROOM_V3_MARK_OVERFLOW && !overflowed) {
                overflowed = true;
                strace("marks overflowed: this attempt's timing row is invalid");
            }
            timeline->MarkAt(RoomV3MarkName(mark.step), open_offset + mark.elapsed_ms, "adapter");
        }
        // The worker holds no lock here: copy the FULL records out, then log them.
        std::vector<eden_room_v3_room_full> full;
        RoomAbi::DrainRoomFull(handle, full);
        RoomAbi::LogRoomFull(full);
    };
    drain();
    routing.Begin(handle, UtcSeconds()); // once, on this worker, before the first tick
    strace(std::string{"open role="} + (host ? "host" : "guest") + " lan=" + std::to_string(config.use_lan) +
           " port=" + port_class);
    set_phase(Phase::JoiningDht);

    int seeded = 0;
    std::uint32_t contacts = 0;
    std::uint64_t next_contacts = 0;
    bool marked_peer = false;
    eden_room_v3_poll polled{}; // last tick's result

    while (true) {
        if (cancelled) {
            eden_room_v3_local_state(handle, 2, now_ms());
            drain();
            return fail(Failure::Cancelled);
        }
        // A worker can finish between Take and the terminal check. Only rely on Done observed before Take.
        const bool dns_done = resolver.Done();
        if (!dns_done || seeded == 0) {
            for (const auto& answer : resolver.Take()) {
                if (!answer.ok || answer.addresses.empty()) {
                    continue;
                }
                std::vector<eden_dht_endpoint> seeds;
                for (const auto& address : answer.addresses) {
                    if (seeds.size() < EDEN_DHT_MAX_CONTACTS) {
                        seeds.push_back(ToAbi(address));
                    }
                }
                if (eden_room_v3_seed(handle, seeds.data(), static_cast<std::uint32_t>(seeds.size())) ==
                    EDEN_DHT_OK) {
                    seeded += static_cast<int>(seeds.size());
                }
            }
        }

        if (RoomAbi::LookAtLan(handle, lan_follow, true)) {
            strace("lan address changed"); // never the address
        }
        rc = eden_room_v3_tick(handle, UtcSeconds(), now_ms(), &polled);
        drain();
        if (rc != EDEN_DHT_OK) {
            strace("tick rc=" + std::to_string(rc));
            return fail(Failure::SocketError);
        }
        if (host) {
            eden_room_v3_display_state shown{};
            if (eden_room_v3_display(handle, &shown) == EDEN_DHT_OK) {
                auto snapshot = CodeDisplayFromWorker(shown.state, shown.remaining_seconds,
                                                      std::span<const std::uint8_t, 8>{shown.code});
                crypto_wipe(shown.code, sizeof(shown.code));
                if (snapshot.HasCode()) {
                    evidence.Observe(false, true, false, 0);
                    set_phase(progress.phase == Phase::Punching ? Phase::Punching : Phase::WaitingForPeer);
                }
                PublishCodeDisplay(std::move(snapshot));
            }
        }
        const std::uint32_t flags = routing.ObserveProgressFlags(polled.progress_flags);
        if ((flags & (EDEN_ROOM_V3_PEER_RECORD_SEEN | EDEN_ROOM_V3_SYMMETRIC_PEER_SEEN)) != 0 && !marked_peer) {
            marked_peer = true;
            evidence.Observe(false, false, true, 0);
            set_phase(Phase::Punching);
        }
        // 0.3.2 (Ruling 1407): the core's own volunteer search runs (direct and members failed, room found). The
        // window is the core's (30 s); this loop has no deadline of its own and Cancel still ends it on the next pass.
        if (!host && (flags & EDEN_ROOM_V3_VOLUNTEER_SEARCH) != 0 && progress.phase != Phase::LookingForVolunteer) {
            set_phase(Phase::LookingForVolunteer);
        }
#ifdef EDEN_P2P_ROOM_M1
        if (!host && (flags & EDEN_ROOM_M1_GUEST_FULL) != 0) {
            strace("room full");
            return fail(Failure::RoomFull); // authenticated by the host's Full
        }
#endif
        if ((flags & EDEN_ROOM_V3_HANDOFF_READY) != 0) {
            break;
        }

        const auto now_real = SteadyMs();
        if (now_real >= next_contacts) {
            next_contacts = now_real + ContactsEveryMs;
            std::uint32_t count = 0;
            (void)eden_room_v3_contacts(handle, nullptr, 0, &count); // capacity 0: the count only
            contacts = count;
            evidence.Observe(false, false, false, count);
            progress.dht_nodes = static_cast<int>(count);
            if (count > 0 && progress.phase == Phase::JoiningDht && !host) {
                set_phase(Phase::WaitingForPeer);
            }
        }

        if (polled.availability != 0) {
            strace("ended availability=" + std::to_string(polled.availability) +
                   " incompatible=" + std::to_string(polled.incompatible_frames) + " flags=" + std::to_string(flags));
            if (!host) {
                return fail(GuestEnd(polled, contacts, options.allow_loopback));
            }
            if (polled.incompatible_frames > 0) {
                return fail(Failure::IncompatibleVersion);
            }
            return fail(polled.availability == 2 ? Failure::CodeExpired : Failure::SocketError);
        }
        // During cache bootstrap sample even between periodic UI updates. A live contact can disappear
        // before DNS finishes. Stop sampling once we have evidence or DNS supplied a usable seed.
        // Without the DHT nothing finds a player at home either: only the loopback tests still have a broadcast.
        if (!evidence.answered && seeded == 0 && config.use_lan != 1) {
            std::uint32_t live = 0;
            (void)eden_room_v3_contacts(handle, nullptr, 0, &live);
            evidence.Observe(false, false, false, live);
            if (RoomV3EmptyDnsIsTerminal(dns_done, seeded, false, flags, live, evidence.answered)) {
                return fail(Failure::DhtUnreachable);
            }
        }
        report(false);
        std::this_thread::sleep_for(TickPeriod);
    }

    // Hand-off: take_socket stops DHT reads and gives us the adapter's bound socket itself; the room adopts
    // it into ENet, so the port is never closed and bound again. Until then `connection.socket` owns it and closes
    // it once on any failure. The handle keeps its marks and the replay state; stop never closes the socket.
    eden_room_v3_handoff handoff{};
    Connection connection;
    routing.Export(UtcSeconds()); // the single snapshot, while the room still owns its table
#ifdef EDEN_P2P_ROOM_M1
    if (!host) {
        // After the host's Grant verified, the socket moves to the caller and the adapter neither reads nor ticks
        // again. The handle stays with the prover: it answers the room's challenge for this Join only.
        eden_room_m1_guest guest{};
        std::uintptr_t native = Network::AdoptedSocket::Invalid;
#ifdef EDEN_P2P_MEMBER_ADMISSION
        // 0.3.2: with member admission offered the guest takes its socket with the admission call; the guest whose
        // handshake went through a member gets that tunnel's endpoint too. R1267 rule 2: outputs only on OK.
        eden_room_m3b_admission_endpoint* tunnel_endpoint = nullptr;
        // FFI-CHANGES-paths R6: a carried guest's creator pair gets the creator's room endpoints (from the record of
        // the room it joined) as its direct candidates, never `peer` (that is its carrier's tuple).
        std::vector<Endpoint> creator_room;
        if (member_admission) {
            eden_room_m3b_guest_v2 taken{};
            std::uintptr_t taken_native = Network::AdoptedSocket::Invalid;
            rc = eden_room_m3b_take_guest_with_admission_v2(handle, &taken, &taken_native);
            if (rc == EDEN_DHT_OK) {
                guest.binding = taken.binding;
                guest.peer = taken.peer;
                guest.capacity = taken.capacity;
                for (const auto& endpoint : taken.creator_room) {
                    if (const auto candidate = FromAbi(endpoint); candidate.ip != 0 && candidate.port != 0) {
                        creator_room.push_back(candidate);
                    }
                }
                native = taken_native;
                if (eden_room_m3b_guest_admission_take(handle, &tunnel_endpoint) != EDEN_DHT_OK) {
                    tunnel_endpoint = nullptr; // a direct guest: no tunnel
                }
            }
        } else {
            rc = eden_room_m1_take_guest(handle, &guest, &native);
        }
#else
        rc = eden_room_m1_take_guest(handle, &guest, &native);
#endif
        drain();
        if (rc != EDEN_DHT_OK || native == Network::AdoptedSocket::Invalid) {
            strace("take guest rc=" + std::to_string(rc));
#ifdef EDEN_P2P_MEMBER_ADMISSION
            eden_room_m3b_admission_endpoint_stop(tunnel_endpoint);
#endif
            return fail(Failure::SocketError);
        }
        connection.socket = Network::AdoptedSocket{native};
        connection.role = role;
        connection.local_port = FromAbi(guest.binding).port;
        connection.peer = FromAbi(guest.peer);
        connection.capacity = guest.capacity;
        connection.punch_ms = timeline->Elapsed() - open_offset;
        connection.timeline = timeline;
        [[maybe_unused]] std::optional<InterfaceInfo> local_pair_lan;
#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
        if (local_pair_interface) {
            Network::CodeRoomLocalReport local_report{};
            rc = eden_room_local_report_seal(handle, ToAbi(local_pair_endpoint), local_report.data());
            if (rc == EDEN_DHT_OK) {
                connection.local_report = local_report;
                local_pair_lan = local_pair_interface;
            } else if (rc != EDEN_ROOM_V3_NO_RESULT) {
                return fail(Failure::SocketError);
            }
        }
#endif
        auto holder = std::make_shared<GuestHandle>();
        holder->handle = guard.Release();
        connection.prover = MakeGuestProver(holder);
#ifdef EDEN_P2P_ROOM_M2
        // The same handle gives this guest its control channel once the room has admitted it.
        connection.pairs = MakeGuestPairs(
            [holder](void* info) -> eden_room_m2_control* {
                std::lock_guard lock{holder->mutex};
                eden_room_m2_control* control = nullptr;
                if (holder->handle == nullptr ||
                    eden_room_m2_take_control(holder->handle, 0, SteadyMs(), &control,
                                              static_cast<eden_room_m2_member_info*>(info)) != EDEN_DHT_OK) {
                    return nullptr;
                }
                return control;
            },
            options.trace, local_pair_lan,
#ifdef EDEN_P2P_MEMBER_ADMISSION
            // 0.3.2: the guest's own room handle stays its DHT worker for a later nomination as a carrier (R1270:
            // used only with bit 4 agreed, and ticked only while a nomination is live).
            member_admission
                ? WithGuestWorker{[holder](const std::function<void(eden_room_v3_handle*)>& use) {
                      std::lock_guard lock{holder->mutex};
                      if (holder->handle != nullptr) {
                          use(holder->handle);
                      }
                  }}
                : WithGuestWorker{}
#else
            WithGuestWorker{}
#endif
        );
#endif
#ifdef EDEN_P2P_MEMBER_ADMISSION
        // F3 (§12 any path to any path): a direct by-code guest gets the same path object, plain until its seat moves,
        // so its seat's session resumes it as a carried one's does. Rooms without member admission are unchanged.
        if (tunnel_endpoint != nullptr || member_admission) {
            connection.admission = std::make_shared<AdmissionGuest>(tunnel_endpoint, connection.peer, options.trace);
            connection.admission->SetCreatorRoom(std::move(creator_room)); // R6
            tunnel_endpoint = nullptr; // owned by the tunnel from here
#ifdef EDEN_P2P_ROOM_M2
            connection.pairs->SetAdmission(connection.admission);
            // FFI-CHANGES-paths R3: the seat's session, once: the tunnel resumes the seat through the room's lanes.
            eden_room_m3c_seat* seat_session = nullptr;
            bool seat_taken = false;
            {
                std::lock_guard lock{holder->mutex};
                seat_taken = holder->handle != nullptr &&
                             eden_room_m3c_seat_take(holder->handle, &seat_session) == EDEN_DHT_OK;
            }
            if (seat_taken) {
                connection.pairs->InstallSeat(seat_session);
            } else {
                strace("no seat session (the core kept no seat key)");
            }
#endif
            strace(connection.admission->Carried() ? "handoff guest through a member's tunnel"
                                                   : "handoff guest direct, its path plain until it moves");
        }
#endif
        strace("handoff guest capacity=" + std::to_string(guest.capacity) +
               " ms=" + std::to_string(connection.punch_ms));
        set_phase(Phase::Connected);
        return connection;
    }
#endif
    rc = TakeSocket(handle, handoff, connection.socket);
    drain();
    if (rc != EDEN_DHT_OK) {
        crypto_wipe(handoff.key, sizeof(handoff.key));
        strace("take rc=" + std::to_string(rc));
        return fail(Failure::SocketError);
    }
    connection.role = role;
    connection.local_port = FromAbi(handoff.binding).port;
    connection.peer = FromAbi(handoff.peer);
    const bool password_ok = RoomPassword(handoff, connection.room_password);
    crypto_wipe(handoff.key, sizeof(handoff.key));
    if (!password_ok) {
        strace("room password unavailable");
        return fail(Failure::SocketError);
    }
    connection.punch_ms = timeline->Elapsed() - open_offset; // open to confirmed hand-off
    connection.timeline = timeline;
    if (host && handoff.can_replay != 0) {
        // The guest may still be waiting for our final reply: the room's socket answers its retransmitted
        // confirmation with the exact reply until admission or the adapter's bounded repair ends.
        try {
            auto replay = std::make_shared<RoomV3Replay>(guard.handle, now_ms);
            guard.Release();
            connection.responder = std::make_shared<DirectPathResponder>(std::move(replay), connection.peer);
        } catch (const std::bad_alloc&) {
            return fail(Failure::NoMemory);
        }
    }
    strace(std::string{"handoff replay="} + (connection.responder ? "1" : "0") +
           " ms=" + std::to_string(connection.punch_ms));
    set_phase(Phase::Connected);
    return connection;
}

} // namespace Network::P2P

#endif // EDEN_P2P_ROOM_V3
