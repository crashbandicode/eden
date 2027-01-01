// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/hub.h"

namespace Network::P2P {

namespace {
std::mutex g_active_mutex;
std::weak_ptr<CodeRoomHub> g_active_hub;
} // namespace

std::shared_ptr<CodeRoomHub> ActiveHub() {
    std::lock_guard lock{g_active_mutex};
    return g_active_hub.lock();
}

void SetActiveHub(const std::shared_ptr<CodeRoomHub>& hub) {
    std::lock_guard lock{g_active_mutex};
    g_active_hub = hub;
}

namespace {

struct GuestDemux {
    Endpoint room;

    static bool OnDatagram(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                           std::size_t size, const std::uint8_t**, std::size_t*) noexcept {
        const auto* self = static_cast<const GuestDemux*>(context);
        if (!(Endpoint{ip, port} == self->room)) {
            return true;
        }
        const auto starts = [&](const char* magic) {
            return size >= 4 && data[0] == magic[0] && data[1] == magic[1] && data[2] == magic[2] &&
                   data[3] == magic[3];
        };
        // EDP3 and EDMC frames, and bencoded KRPC (a dictionary: 'd').
        return starts("EDP3") || starts("EDMC") || (size > 0 && data[0] == 'd');
    }
};

} // namespace

Network::RawIntercept MakeGuestDemux(const Endpoint& room) {
    Network::RawIntercept hook;
    hook.on_datagram = &GuestDemux::OnDatagram;
    hook.context = std::make_shared<GuestDemux>(GuestDemux{room});
    return hook;
}

} // namespace Network::P2P

#ifndef EDEN_P2P_ROOM_M1

// Built with an adapter without the multi-member calls: hosts use the two-player secure room.
namespace Network::P2P {

bool HubAvailable() {
    return false;
}

std::optional<Connection> Session::RunHub(Failure& failure) {
    failure = Failure::BackendUnavailable;
    return std::nullopt;
}

struct CodeRoomHub::Impl {};

CodeRoomHub::CodeRoomHub(std::unique_ptr<Impl> impl_) : impl{std::move(impl_)} {}
CodeRoomHub::~CodeRoomHub() = default;

std::optional<CodeRoomHub::Opened> CodeRoomHub::Open(const SessionOptions&, std::shared_ptr<StepTimeline>,
                                                     Failure& failure) {
    failure = Failure::BackendUnavailable;
    return std::nullopt;
}

Network::RawIntercept CodeRoomHub::MakeIntercept() {
    return {};
}
CodeDisplay CodeRoomHub::Display() const {
    return {};
}
bool CodeRoomHub::CanRequestCode() const {
    return false;
}
HubSeats CodeRoomHub::Seats() const {
    return {};
}
bool CodeRoomHub::RouteAllowed(const Network::CodeRoomTuple&) {
    return false;
}
std::optional<std::uint64_t> CodeRoomHub::VerifyJoin(const Network::CodeRoomTuple&,
                                                     const Network::CodeRoomChallenge&,
                                                     std::span<const std::uint8_t>,
                                                     const Network::CodeRoomProof&) {
    return std::nullopt;
}
std::optional<std::uint64_t> CodeRoomHub::VerifyJoinWithReport(const Network::CodeRoomTuple&,
                                                               const Network::CodeRoomChallenge&,
                                                               std::span<const std::uint8_t>,
                                                               const Network::CodeRoomProof&, std::size_t) {
    return std::nullopt;
}
bool CodeRoomHub::Commit(std::uint64_t) {
    return false;
}
void CodeRoomHub::Release(std::uint64_t) {}
void CodeRoomHub::Linked(Network::CodeRoomLink*) {}
void CodeRoomHub::Joined(std::uint64_t) {}
std::optional<std::uint64_t> CodeRoomHub::RelayTarget(std::uint64_t, std::span<const std::uint8_t, 16>,
                                                      std::array<std::uint8_t, 16>&) {
    return std::nullopt;
}
void CodeRoomHub::RelayFailed(std::uint64_t) {}
void CodeRoomHub::RelayCarried(std::uint64_t, std::uint64_t, std::span<const std::uint8_t>) {}
bool CodeRoomHub::RelayAdmit(std::uint64_t, std::uint64_t, const std::array<std::uint8_t, 16>&,
                             std::span<const std::uint8_t>) {
    return true;
}
void CodeRoomHub::ControlFrom(std::uint64_t, std::span<const std::uint8_t>) {}
bool CodeRoomHub::BeginHandOver(bool) {
    return false;
}
std::shared_ptr<CodeRoomHub> CodeRoomHub::Restore(const SessionOptions&, std::shared_ptr<StepTimeline>, SuccessorSeed&,
                                                  Failure& failure) {
    failure = Failure::BackendUnavailable;
    return nullptr;
}
std::vector<std::vector<std::uint8_t>> CodeRoomHub::Greeting(const Network::CodeRoomTuple&) {
    return {};
}
std::optional<std::array<std::uint8_t, 4>> CodeRoomHub::RestoredCreatorAddress() const {
    return std::nullopt;
}
void CodeRoomHub::ControlBefore(const Network::CodeRoomTuple&, const Network::CodeRoomChallenge&, std::span<const std::uint8_t>) {}
bool CodeRoomHub::AddressReserved(const std::array<std::uint8_t, 4>&, const Network::CodeRoomTuple&) {
    return false;
}
bool CodeRoomHub::OnDatagram(void*, std::uint32_t, std::uint16_t, const std::uint8_t*, std::size_t,
                             const std::uint8_t**, std::size_t*) noexcept {
    return false;
}
void CodeRoomHub::OnIdle(void*) noexcept {}
bool CodeRoomHub::CarriedSeats() {
    return false;
}
int CodeRoomHub::CarriedSend(std::uintptr_t, std::uint32_t, std::uint16_t, const std::uint8_t*, std::size_t) {
    return -2;
}
bool CodeRoomHub::AdmitGameCopy(const Network::CodeRoomTuple&, std::size_t) {
    return true;
}
CodeRoomHub::MemberAdmissionCounts CodeRoomHub::MemberAdmission() const {
    return {};
}
int CodeRoomHub::OnTunnel(void*, std::uint32_t, std::uint16_t, const std::uint8_t*, std::size_t, std::uint8_t*,
                          std::size_t, std::size_t*, std::uint32_t*, std::uint16_t*) noexcept {
    return -1;
}

} // namespace Network::P2P

#else

#include <algorithm>
#include <bit>
#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "monocypher.h"
#include "network/p2p/bootstrap_dns.h"
#include "network/p2p/creator_pairs.h"
#include "network/p2p/relay_peaks.h"
#include "network/p2p/volunteer.h"
#include "network/p2p/room_v3.h"
#include "network/p2p/room_v3_abi.h"
#include "network/p2p/routing_cache.h"
#include "network/tunnel_budget.h"

static_assert(EDEN_ROOM_M1_NOT_MINE == 0 && EDEN_ROOM_M1_QUEUED == 1 && EDEN_ROOM_M1_CONSUMED == 2);
#ifdef EDEN_P2P_ROOM_M2
static_assert(EDEN_ROOM_M2_ROSTER_ADDRESSES_LEN == 72 && EDEN_ROOM_M2_PAIR_PAYLOAD_MAX == 1024);
#endif

namespace Network::P2P {

namespace {

using RoomAbi::FromAbi;
using RoomAbi::SteadyMs;
using RoomAbi::ToAbi;
using RoomAbi::UtcSeconds;

constexpr std::uint32_t LoopbackIpv4 = 0x7F000001u;

/// A creator tuple as one nonzero word (CodeRoomHub::creator_tuple).
constexpr std::uint64_t CreatorKey(std::uint32_t ip, std::uint16_t port) {
    return (std::uint64_t{1} << 48) | (std::uint64_t{ip} << 16) | port;
}

/// eden_room_m1_seat actions.
constexpr std::uint32_t SeatCheck = 0;
constexpr std::uint32_t SeatCommit = 1;
constexpr std::uint32_t SeatRelease = 2;

#ifdef _WIN32
using Native = SOCKET;
constexpr Native InvalidNative = INVALID_SOCKET;
void CloseNative(Native s) {
    closesocket(s);
}
bool WouldBlock() {
    return WSAGetLastError() == WSAEWOULDBLOCK;
}
#else
using Native = int;
constexpr Native InvalidNative = -1;
void CloseNative(Native s) {
    close(s);
}
bool WouldBlock() {
    return errno == EAGAIN || errno == EWOULDBLOCK;
}
#endif

/// A nonblocking UDP socket bound to ip:port (port 0: the OS picks) with broadcast allowed, as the adapter's
/// LAN Ready needs. Returns the socket and its bound port, or InvalidNative.
Native BindUdp(std::uint32_t ip, std::uint16_t port, std::uint16_t& bound) {
    const Native s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == InvalidNative) {
        return InvalidNative;
    }
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(ip);
    sin.sin_port = htons(port);
    if (bind(s, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0) {
        CloseNative(s);
        return InvalidNative;
    }
    const int on = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof(on));
#ifdef _WIN32
    u_long nonblocking = 1;
    const bool ok = ioctlsocket(s, FIONBIO, &nonblocking) == 0;
    int length = sizeof(sin);
#else
    const int flags = fcntl(s, F_GETFL, 0);
    const bool ok = flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
    socklen_t length = sizeof(sin);
#endif
    if (!ok || getsockname(s, reinterpret_cast<sockaddr*>(&sin), &length) != 0) {
        CloseNative(s);
        return InvalidNative;
    }
    bound = ntohs(sin.sin_port);
    return s;
}

#ifdef EDEN_P2P_ROOM_M3
/// The bound IPv4 endpoint of an existing socket (a successor's member socket), or nothing.
std::optional<Endpoint> BoundEndpoint(Native s) {
    sockaddr_in sin{};
#ifdef _WIN32
    int length = sizeof(sin);
#else
    socklen_t length = sizeof(sin);
#endif
    if (getsockname(s, reinterpret_cast<sockaddr*>(&sin), &length) != 0 || sin.sin_family != AF_INET ||
        sin.sin_port == 0) {
        return std::nullopt;
    }
    return Endpoint{ntohl(sin.sin_addr.s_addr), ntohs(sin.sin_port)};
}
#endif

/// The in-process creator password: 32 lowercase hex characters from OS entropy.
std::optional<std::string> MakeCreatorPassword() {
    std::uint8_t raw[16]{};
    if (!OsRandomBytes(raw, sizeof(raw))) {
        return std::nullopt;
    }
    static constexpr char Hex[] = "0123456789abcdef";
    std::string text(sizeof(raw) * 2, '0');
    for (std::size_t i = 0; i < sizeof(raw); ++i) {
        text[2 * i] = Hex[raw[i] >> 4];
        text[2 * i + 1] = Hex[raw[i] & 0xF];
    }
    crypto_wipe(raw, sizeof(raw));
    return text;
}

} // namespace

bool HubAvailable() {
    return true;
}

struct CodeRoomHub::Impl {
    /// A granted seat: its route and whether its member is in the room (service thread only).
    struct Seat {
        Endpoint peer;
        bool member = false;
#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
        eden_dht_endpoint local_report{};
#endif
    };
#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
    bool local_reports_enabled = false;
#endif

    Impl(const SessionOptions& options_, std::shared_ptr<StepTimeline> timeline_)
        : options{options_}, timeline{std::move(timeline_)},
          clock{options.clock_ms ? options.clock_ms : std::function<std::uint64_t()>{SteadyMs}},
          routing{options.routing_store, options.routing_adapter, options.routing_cold,
                  [this](const std::string& note) { Trace(note); }} {}

    ~Impl() {
        // The room has stopped servicing (it held the last references), and Room::Destroy has closed the socket:
        // nothing may be sent from here on.
        socket_closed = true;
#ifdef EDEN_P2P_MEMBER_ADMISSION
        WipePendingNominations(); // R1284 5: nothing of a code is kept past the room
        crypto_wipe(nominated_code.data(), nominated_code.size());
#endif
#ifdef EDEN_P2P_CREATOR_LINKS
        {
            // Its pair sessions end before the controls they were introduced on. Taken out under the lock: the
            // creator member's sending thread reads the pointer under it (CodeRoomHub::CreatorEngine); the engine
            // ends outside it, as its sink takes the same lock.
            std::shared_ptr<CreatorPairs> ending;
            {
                std::lock_guard lock{creator_mutex};
                ending.swap(creator_pairs);
            }
        }
#endif
#ifdef EDEN_P2P_ROOM_RELAY
        StopRelay();
#endif
#ifdef EDEN_P2P_ROOM_M3
        StopHandOver();
        StopReturning();
        StopCertification();
#endif
#ifdef EDEN_P2P_ROOM_M2
        for (auto& [seat, member] : controls) {
            eden_room_m2_control_stop(member.control);
        }
        controls.clear();
        crypto_wipe(creator_id.data(), creator_id.size());
#endif
        if (helper.joinable()) {
            helper.join();
        }
        if (completed != nullptr) {
            eden_room_m1_drop_host_work(completed, 1);
            completed = nullptr;
        }
        if (handle != nullptr) {
            // Counts only: what the adapter refused at ingress over the room's life.
            eden_room_m1_drops drops{};
            if (eden_room_m1_ingress_drops(handle, &drops) == EDEN_DHT_OK) {
                Trace("ingress drops control_full=" + std::to_string(drops.control_full) +
                      " dht_full=" + std::to_string(drops.dht_full) + " malformed=" + std::to_string(drops.malformed) +
                      " allocation=" + std::to_string(drops.allocation));
            }
            routing.Export(UtcSeconds());
            eden_room_v3_stop(&handle);
        }
    }

    void Trace(const std::string& line) const {
        if (options.trace) {
            options.trace("hub " + line);
        }
    }

    /// The adapter's send callback: the room's socket, from the service thread (or the open, before the room
    /// exists). 0 sent, 1 would block, 2 hard error.
    static std::uint32_t Send(void* context, eden_dht_endpoint to, const std::uint8_t* data,
                              std::size_t size) {
        auto* self = static_cast<Impl*>(context);
        if (self->socket_closed || self->native == InvalidNative) {
            return 2;
        }
        const Endpoint destination = FromAbi(to);
#ifdef EDEN_P2P_MEMBER_ADMISSION
        // FFI-CHANGES-paths.md row 2 (batch 2, not final): seal_seat / open_seat keyed by seat replace this synthetic-
        // range hook (198.18/15) and the receive intercept's open_carried.
        if (self->options.member_admission && SyntheticCarried(destination)) {
            ++self->admission_counts.synthetic_swallowed; // R1284 2: never on the wire
            return 0;
        }
#endif
#ifdef EDEN_P2P_PLANNED_FIXTURES
        if (self->options.allow_loopback && self->options.test_drop_peer && self->options.test_drop_peer(destination)) {
            self->Trace("test drop: the room's core sent " + std::to_string(size) + " B " + Head(data, size));
            return 0; // test builds: this peer reaches the room only through a member
        }
#endif
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = htonl(destination.ip);
        sin.sin_port = htons(destination.port);
#ifdef _WIN32
        const int sent = sendto(self->native, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
                                reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
#else
        const auto sent = sendto(self->native, data, size, 0, reinterpret_cast<const sockaddr*>(&sin),
                                 sizeof(sin));
#endif
        if (sent >= 0 && static_cast<std::size_t>(sent) == size) {
            return 0;
        }
        if (sent < 0 && WouldBlock()) {
            return 1;
        }
        ++self->send_failures;
        return 2;
    }

    void DrainMarks() {
        eden_room_v3_mark mark{};
        while (eden_room_v3_next_mark(handle, &mark) == EDEN_DHT_OK) {
            if (mark.step == EDEN_ROOM_V3_MARK_OVERFLOW && !marks_overflowed) {
                marks_overflowed = true;
                Trace("marks overflowed: the timing rows of this room are invalid");
            }
            timeline->MarkAt(RoomV3MarkName(mark.step), open_offset + mark.elapsed_ms, "adapter");
        }
    }

    void SeedFromResolver() {
        if (resolver.Done() && seeded > 0) {
            return;
        }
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

    /// Rotation with members inside, or an explicit reopen: request the work on the service thread, derive on
    /// the helper, and commit back here. One piece of work at a time.
    void ServiceHostWork(bool reopen, std::uint64_t utc, std::uint64_t now) {
        if (work_running) {
            if (!work_done.load()) {
                return;
            }
            helper.join();
            work_running = false;
            eden_room_m1_completed_work* result = std::exchange(completed, nullptr);
            if (result != nullptr) {
                const auto rc = eden_room_m1_finish_host_work(handle, result, utc, now);
                Trace("host work finished rc=" + std::to_string(rc));
            }
            return;
        }
        eden_room_m1_pending_work* pending = nullptr;
        if (eden_room_m1_host_work(handle, reopen ? 1 : 0, utc, now, &pending) != EDEN_DHT_OK ||
            pending == nullptr) {
            return;
        }
        work_done = false;
        work_running = true;
        try {
            helper = std::thread([this, pending] {
                eden_room_m1_completed_work* result = nullptr;
                if (eden_room_m1_run_host_work(pending, &result) == EDEN_DHT_OK) {
                    completed = result;
                } else if (result != nullptr) {
                    eden_room_m1_drop_host_work(result, 1);
                }
                work_done = true;
            });
        } catch (const std::system_error&) {
            eden_room_m1_drop_host_work(pending, 0);
            work_running = false;
            Trace("host work: no helper thread");
        }
    }

    const Seat* FindRoute(const Endpoint& peer) const {
        for (const auto& [seat, entry] : seats) {
            if (entry.peer == peer) {
                return &entry;
            }
        }
        return nullptr;
    }

    SessionOptions options;
    std::shared_ptr<StepTimeline> timeline;
    std::function<std::uint64_t()> clock;
    RoutingAttempt routing;
    BootstrapResolver resolver;
    int seeded = 0;

    eden_room_v3_handle* handle = nullptr;
    Native native = InvalidNative; ///< Owned by the room's ENet host once adopted; only sent on.
    std::atomic<bool> socket_closed{false};
    std::uint32_t send_failures = 0;
    std::uint64_t open_offset = 0;
    bool marks_overflowed = false;
    bool admission_open = true;
    std::optional<LanFollow> lan_follow; ///< This machine's address at home, for the room's records.

    std::map<std::uint64_t, Seat> seats;

    /// The room's link while it runs (Linked); service thread only.
    Network::CodeRoomLink* link = nullptr;
    std::uint64_t relay_failures = 0;

#ifdef EDEN_P2P_ROOM_M2
    /// A committed seat's control channel (taken before JoinSuccess) and what the adapter granted it.
    struct MemberControl {
        eden_room_m2_control* control = nullptr;
        eden_room_m2_member_info info{};
        bool mapped = false;
#ifdef EDEN_P2P_ROOM_M3
        /// The member's voting key as it registered it on this control (first one only; kept for a hand-over).
        std::optional<eden_room_m3_voter_info> voter;
#endif
    };
    std::map<std::uint64_t, MemberControl> controls;
#ifdef EDEN_P2P_MEMBER_ADMISSION
    // --- 0.3.2: admission through a room member, the creator's side (CONTRACT-admission-through-member) ----------
    //
    // Every seat whose control agreed bit 4 is nominated (EDMI 22) at room open and again at each code renewal; the
    // core keeps the expiry and refuses an ineligible seat. A member's kind 23 (a carried handshake flight) goes to
    // admission_control and each pass ticks admission_service for every such seat; their replies go back on that
    // member's control through a submit callback that drops a refused frame and never sends the member away. A
    // committed carried seat joins like any other: its ENet runs in the member's tunnel, which the room reaches through
    // a synthetic ENet address per carried seat (never an address on the wire): the room's ENet outgoing hook seals
    // that seat's datagrams (seal_carried) and the receive intercept opens the tunnel's (open_carried).
    struct AdmissionCounts {
        std::atomic<std::uint64_t> nominations{0}, nominations_refused{0}, flights{0}, flights_refused{0},
            submitted{0}, submit_refused{0}, carried_attachments{0}, carried_committed{0}, carried_refused{0},
            sealed{0}, seal_refused{0}, sent_bytes{0}, opened{0}, open_unmatched{0}, received_bytes{0},
            synthetic_swallowed{0}, open_consumed{0}, nomination_resent{0}, nomination_held_over{0},
            service_refused{0};
        // 0.3.2 volunteering: the room's outside seats (a newcomer carried by an outside volunteer).
        std::atomic<std::uint64_t> outside_attachments{0}, outside_committed{0}, outside_refused{0}, outside_sealed{0},
            outside_seal_refused{0}, outside_opened{0}, outside_open_refused{0}, outside_renewals_sent{0},
            outside_renewal_refused{0}, outside_renewal_acks{0}, outside_service_refused{0};
        // R25 (Ruling 1333): game copies to carried and outside seats against each seat's mirrored down window.
        std::atomic<std::uint64_t> game_admitted{0}, game_dropped{0}, game_dropped_bytes{0};
    };
    AdmissionCounts admission_counts;
    std::set<std::uint64_t> nominated;                  ///< Seats nominated for the current code.
    /// Seats nominated before a transfer started (host-change gate): asked once after it, never on every pass.
    std::set<std::uint64_t> held_over;
    std::array<std::uint8_t, 8> nominated_code{};       ///< The code they were nominated under (renewal: again).
    /// R1284 4: a nomination frame the carrier's control queue has not taken yet, offered again each pass.
    std::map<std::uint64_t, std::array<std::uint8_t, EDEN_ROOM_M3B_ADMISSION_NOMINATION_BYTES>> pending_nominations;

    void WipePendingNominations() {
        for (auto& [seat, frame] : pending_nominations) {
            crypto_wipe(frame.data(), frame.size());
        }
        pending_nominations.clear();
    }

    /// A seat that is gone: its nomination mark and a frame still waiting for its control go with it.
    void ForgetNomination(std::uint64_t seat) {
        nominated.erase(seat);
        held_over.erase(seat);
        if (const auto it = pending_nominations.find(seat); it != pending_nominations.end()) {
            crypto_wipe(it->second.data(), it->second.size());
            pending_nominations.erase(it);
        }
    }
    std::map<std::uint64_t, Endpoint> carried;          ///< Carried seat -> its synthetic ENet address.
    std::map<std::uint64_t, std::uint64_t> carried_at;  ///< Synthetic address key -> carried seat.
    /// Carried seat -> where its carrier saw it (the core's filtered, untrusted hint; zero when absent). The only
    /// address of a carried seat an introduction may name: the synthetic one is never on the wire.
    std::map<std::uint64_t, Endpoint> carried_hint;
    std::uint32_t carried_serial = 0;
    /// 0.3.2 volunteering: the carried seats whose carrier is an outside volunteer (seal_outside / open_outside and
    /// the outside lease), not a member of this room. Also in `carried` (their synthetic ENet address, their hint).
    std::set<std::uint64_t> outside;

#ifdef EDEN_P2P_PLANNED_FIXTURES
    /// Test builds: a datagram's first bytes for a trace line (printable ASCII as is, others as hex).
    static std::string Head(const std::uint8_t* data, std::size_t size) {
        static constexpr char digits[] = "0123456789abcdef";
        std::string text;
        for (std::size_t i = 0; i < size && i < 6; ++i) {
            const auto c = data[i];
            if (c >= 0x20 && c < 0x7f) {
                text += static_cast<char>(c);
            } else {
                text += "\\x";
                text += digits[c >> 4];
                text += digits[c & 15];
            }
        }
        return text;
    }
#endif

    /// 198.18.0.0/15: where carried seats' synthetic ENet addresses live. Nothing addressed there leaves the socket.
    static bool SyntheticCarried(const Endpoint& to) {
        return (to.ip & 0xFFFE0000u) == 0xC6120000u;
    }

    /// The synthetic ENet address of a carried seat: 198.18.0.0/15 (benchmarking, never routed), one per seat.
    Endpoint CarriedAddress(std::uint64_t seat) {
        if (const auto it = carried.find(seat); it != carried.end()) {
            return it->second;
        }
        // The serial wraps inside the /15: an address a live carried seat still holds is passed over (a room holds
        // far fewer seats than the range has addresses).
        Endpoint address{};
        do {
            address = Endpoint{0xC6120000u + (++carried_serial & 0x1FFFFu), 1};
        } while (carried_at.contains((std::uint64_t{address.ip} << 16) | address.port));
        carried[seat] = address;
        carried_at[(std::uint64_t{address.ip} << 16) | address.port] = seat;
        return address;
    }

    std::optional<std::uint64_t> CarriedSeatAt(std::uint32_t ip, std::uint16_t port) const {
        const auto it = carried_at.find((std::uint64_t{ip} << 16) | port);
        return it == carried_at.end() ? std::nullopt : std::optional{it->second};
    }

    /// §12 (F3): a direct seat at this ENet address (its own first tuple). Its room path may move (to its own new
    /// tuple, a member's or a volunteer's lane); the core then seals for it, and ENet keeps this one address.
    std::optional<std::uint64_t> DirectSeatAt(std::uint32_t ip, std::uint16_t port) const {
        for (const auto& [seat, entry] : seats) {
            if (entry.peer.ip == ip && entry.peer.port == port && !carried.contains(seat)) {
                return seat;
            }
        }
        return std::nullopt;
    }

    /// The address ENet knows a seat by: a carried seat's synthetic one, a direct seat's first tuple.
    std::optional<Endpoint> SeatPeer(std::uint64_t seat) const {
        if (const auto it = carried.find(seat); it != carried.end()) {
            return it->second;
        }
        if (const auto it = seats.find(seat); it != seats.end()) {
            return it->second.peer;
        }
        return std::nullopt;
    }

    void ForgetCarried(std::uint64_t seat) {
        if (const auto it = carried.find(seat); it != carried.end()) {
            carried_at.erase((std::uint64_t{it->second.ip} << 16) | it->second.port);
            carried.erase(it);
        }
        carried_hint.erase(seat);
        outside.erase(seat);
        down_windows.erase(seat);
    }

    /// R25 (Ruling 1333): each carried or outside seat's down direction of its carrier's window, as this room sends
    /// into it (tunnel_budget.h). Room service thread, as CarriedSend and the room's proxy forwarding.
    std::map<std::uint64_t, Network::TunnelBudget> down_windows;

    /// R25: a game copy for the member at this ENet address. Only a carried or outside seat is asked; every other
    /// member's copy is never looked at.
    bool AdmitGameCopy(std::uint32_t ip, std::uint16_t port, std::size_t bytes) {
        const auto seat = CarriedSeatAt(ip, port);
        if (!seat) {
            return true;
        }
        if (!down_windows[*seat].AdmitGame(bytes)) {
            ++admission_counts.game_dropped;
            admission_counts.game_dropped_bytes += bytes;
            return false;
        }
        ++admission_counts.game_admitted;
        return true;
    }

    /// The submit callback: one frame onto the carrier's ordered control. A refused frame is dropped and counted;
    /// the carrier keeps its seat (R1267 a0d9: never sent away). It never re-enters the adapter.
    struct Submit {
        Impl* impl = nullptr;
        std::uint64_t seat = 0;
    };
    static std::uint32_t SubmitControl(void* context, const std::uint8_t* frame, std::size_t size) {
        auto* submit = static_cast<Submit*>(context);
        auto& d = *submit->impl;
        if (d.link == nullptr || size == 0 ||
            !d.link->SendControl(submit->seat, std::span<const std::uint8_t>{frame, size})) {
            ++d.admission_counts.submit_refused;
            return 1;
        }
        ++d.admission_counts.submitted;
        return 0;
    }

    bool AdmissionCapable(const MemberControl& member) const {
        return member.control != nullptr && eden_room_m3b_member_admission_capable(member.control) != 0;
    }

    /// Nominations at open and renewal, the carriers' service, then the carried seats on their way in.
    /// `nominate` false once a transfer started: no new nomination and no re-offered frame. The marks and any waiting
    /// frame go then: the core revokes a carrier's nomination when its service runs while the room does not admit,
    /// so after a refused or cancelled attempt every capable seat is nominated afresh (a seat whose nomination the
    /// core still holds gets no second one), and no frame sealed before the attempt is offered after it. Live
    /// carriers keep their service.
    ///
    /// A seat nominated before the attempt is asked once after it (`held_over`): accepted, it is nominated afresh;
    /// refused, the core still holds its nomination (or cannot nominate it now) and it counts as nominated, so its
    /// later refusals are not counted. It is still asked on every pass, as every capable seat is (see the loop).
    void ServiceAdmission(std::uint64_t utc, std::uint64_t now, bool nominate) {
        if (!nominate) {
            held_over.insert(nominated.begin(), nominated.end());
            nominated.clear();
            WipePendingNominations();
        }
        std::array<std::uint8_t, 8> code{};
        eden_room_v3_display_state shown{};
        if (eden_room_v3_display(handle, &shown) == EDEN_DHT_OK) {
            std::copy(std::begin(shown.code), std::end(shown.code), code.begin());
            crypto_wipe(shown.code, sizeof(shown.code));
        }
        if (code != nominated_code) {
            nominated.clear(); // a renewed code: every carrier is nominated again under it
            held_over.clear();
            WipePendingNominations();
            crypto_wipe(nominated_code.data(), nominated_code.size());
            nominated_code = code;
        }
        crypto_wipe(code.data(), code.size());
        for (auto& [seat, member] : controls) {
            if (!AdmissionCapable(member)) {
                continue;
            }
            if (nominate) {
                // Asked on every pass, also for a seat already nominated: the core revokes a nomination by itself
                // (room full, admission paused, invite over) and only its own answer says when a fresh one is due.
                // It gives none while it still holds this seat's nomination for the current invite, so a nominated
                // seat costs one refused call a pass and gets no second frame; that refusal is not counted.
                // R1284 4: the one encoded frame is kept until the control queue takes it; the seat counts as
                // nominated only then. A refused frame is offered again on the next pass (no second nomination).
                // Written limit (R1284 4, b): if a later frame for this seat was taken in between, the member refuses
                // the re-offered one as a replay and the seat waits for the next code (SendControl refuses rarely).
                auto pending = pending_nominations.find(seat);
                if (pending == pending_nominations.end()) {
                    std::array<std::uint8_t, EDEN_ROOM_M3B_ADMISSION_NOMINATION_BYTES> frame{};
                    if (eden_room_m3b_admission_nominate(handle, seat, member.control, utc, now, frame.data()) ==
                        EDEN_DHT_OK) {
                        pending = pending_nominations.emplace(seat, frame).first;
                        held_over.erase(seat);
                    } else if (held_over.erase(seat) != 0) {
                        // Nominated before the transfer and refused now: the core still holds it (or cannot take
                        // it now). Counted once here; its later refusals are not counted (it is still asked each
                        // pass, so a revoked nomination is renewed as soon as the core allows).
                        nominated.insert(seat);
                        ++admission_counts.nomination_held_over;
                    } else if (!nominated.contains(seat)) {
                        ++admission_counts.nominations_refused; // not eligible now (no proved leg, no place)
                    }
                    crypto_wipe(frame.data(), frame.size());
                } else {
                    ++admission_counts.nomination_resent;
                }
                if (pending != pending_nominations.end()) {
                    Submit submit{this, seat};
                    if (SubmitControl(&submit, pending->second.data(), pending->second.size()) == 0) {
                        crypto_wipe(pending->second.data(), pending->second.size());
                        pending_nominations.erase(pending);
                        nominated.insert(seat);
                        ++admission_counts.nominations;
                        Trace("admission: a member nominated");
                    }
                }
            }
            Submit submit{this, seat};
            // The core's result is never dropped: it answers OK whenever the room's worker exists and the arguments
            // hold, so anything else (no room, a poisoned handle) is counted; this seat's expiry and Close then wait
            // for the next pass, which asks again.
            if (eden_room_m3b_admission_service(handle, seat, member.control, now, &Impl::SubmitControl, &submit) !=
                EDEN_DHT_OK) {
                ++admission_counts.service_refused;
            }
        }
        eden_room_m3b_admission_attachment attachment{};
        while (eden_room_m3b_next_carried_attachment(handle, now, &attachment) == EDEN_DHT_OK) {
            ++admission_counts.carried_attachments;
            seats[attachment.seat] = Seat{CarriedAddress(attachment.seat), false};
            carried_hint[attachment.seat] = FromAbi(attachment.observed);
            Trace("admission: a carried seat on its way in");
        }
    }

    /// A member's kind 23 (a carried handshake flight) on its own control.
    void OnAdmissionFlight(std::uint64_t seat, MemberControl& member, std::span<const std::uint8_t> frame) {
        Submit submit{this, seat};
        if (eden_room_m3b_admission_control(handle, seat, member.control, frame.data(), frame.size(), UtcSeconds(),
                                            clock(), &Impl::SubmitControl, &submit) == EDEN_DHT_OK) {
            ++admission_counts.flights;
        } else {
            ++admission_counts.flights_refused;
        }
    }

#ifdef EDEN_P2P_VOLUNTEER
    /// 0.3.2 volunteering, each idle pass on the room thread (after ServiceAdmission): the refresh opportunity for the
    /// standby ticket, outside seats on their way in, and the outside routes' leases. The core keeps the ticket's
    /// readiness, renewal (28 s), its end (match start, full or closed room, code or term change) and the guest's
    /// Join; nothing here starts or ends a ticket.
    void ServiceOutside(std::uint64_t now) {
        // The existing 28 s publication refresh opportunity: offered every pass, the core takes one per 28 s
        // (MappingRefresh) and only while a ticket or route lives. No OPTED_IN: this room never carries for others.
        if (eden_room_m3b_volunteer_service(handle, now, EDEN_ROOM_M3B_VOLUNTEER_REFRESH) != EDEN_DHT_OK) {
            ++admission_counts.outside_service_refused;
        }
        eden_room_m3b_admission_attachment attachment{};
        while (eden_room_m3b_next_outside_attachment(handle, clock(), &attachment) == EDEN_DHT_OK) {
            ++admission_counts.outside_attachments;
            seats[attachment.seat] = Seat{CarriedAddress(attachment.seat), false};
            Endpoint hint = FromAbi(attachment.observed); // the core's filtered hint, or zero
            if (options.allow_loopback && hint.ip == TestLoopbackPublicIpv4) {
                // Tests only: a loopback volunteer names the guest in its public view of loopback (volunteer.h).
                // The address the volunteer carries across (volunteer_carrier.rs:313 -> host/volunteer.rs:106) is the
                // only one an Eden side compares or uses; mapped back here, so no introduction names it.
                hint.ip = LoopbackIpv4;
            }
            carried_hint[attachment.seat] = hint;
            outside.insert(attachment.seat);
            Trace("admission: an outside seat on its way in");
        }
        for (const auto seat : outside) {
            std::array<std::uint8_t, EDEN_ROOM_M3B_VOLUNTEER_RENEWAL_WIRE> wire{};
            eden_dht_endpoint target{};
            std::size_t written = 0;
            // Opportunity every pass: the core opens one renewal per 28 s and repeats an unanswered one with the same
            // bytes after 2 s, at most twice (Rulings 1273 A, 1275 A).
            // A fresh clock() read, never the pass's stored `now`: every call on an outside seat (seal, open, verify,
            // commit, renewal) runs on this room thread and reads clock() at the call, so its time never goes back.
            const auto rc = eden_room_m3b_seal_outside_renewal(handle, seat, clock(), 1, wire.data(), wire.size(),
                                                               &target, &written);
            if (rc == EDEN_ROOM_V3_NO_RESULT) {
                continue; // nothing due (or not attached yet)
            }
            if (rc != EDEN_DHT_OK || written == 0 || written > wire.size()) {
                ++admission_counts.outside_renewal_refused;
                continue;
            }
            if (Send(this, target, wire.data(), written) == 0) {
                ++admission_counts.outside_renewals_sent;
            } else {
                ++admission_counts.outside_renewal_refused;
            }
        }
    }
#endif

    /// The room's ENet datagram to a carried seat, sealed for its tunnel and sent on the room socket.
    int CarriedSend(std::uintptr_t socket_native, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                    std::size_t size) {
        auto seat = CarriedSeatAt(ip, port);
        // F3: a direct seat whose path moved (to its own new tuple, a member's or a volunteer's lane) is sealed there
        // by the core; one still on its first tuple goes plain, as always (the core seals nothing for it).
        const bool direct_seat = !seat && !SyntheticCarried(Endpoint{ip, port}) && (seat = DirectSeatAt(ip, port));
        if (!seat) {
            if (SyntheticCarried(Endpoint{ip, port})) {
                ++admission_counts.synthetic_swallowed; // R1284 2: a forgotten seat's ENet (its DISCONNECT): dropped
                return static_cast<int>(size);
            }
            return -2;
        }
        std::array<std::uint8_t, EDEN_ROOM_M3B_ADMISSION_WIRE_MAX> wire;
        eden_dht_endpoint target{};
        std::size_t written = 0;
        if (direct_seat) {
            if (eden_room_m3b_seal_carried(handle, *seat, clock(), data, size, wire.data(), wire.size(), &target,
                                           &written) != EDEN_DHT_OK ||
                written == 0) {
                written = 0;
#ifdef EDEN_P2P_VOLUNTEER
                if (eden_room_m3b_seal_outside(handle, *seat, clock(), data, size, wire.data(), wire.size(), &target,
                                               &written) != EDEN_DHT_OK) {
                    written = 0;
                }
#endif
            }
            if (written == 0 || written > wire.size()) {
                return -2; // not moved: its first, plain path
            }
            ++admission_counts.sealed;
            return SendSealed(socket_native, *seat, FromAbi(target), wire.data(), written, size);
        }
#ifdef EDEN_P2P_VOLUNTEER
        const bool outside_seat = outside.contains(*seat);
#else
        constexpr bool outside_seat = false;
#endif
        std::uint32_t sealed = EDEN_DHT_INVALID;
        // §12: the core picks the seat's path. A seat that resumed onto the other kind of lane (a volunteer's seat
        // onto a member, a member's seat onto a volunteer) or onto its own path (R2) is sealed there, whatever
        // carried it in: the lane it joined through is only the first one tried.
#ifdef EDEN_P2P_VOLUNTEER
        if (outside_seat) {
            // An outside volunteer's tunnel: the same record and sizes, under the outside hop scope.
            sealed = eden_room_m3b_seal_outside(handle, *seat, clock(), data, size, wire.data(), wire.size(), &target,
                                                &written);
        }
#endif
        if (sealed != EDEN_DHT_OK || written == 0) {
            written = 0;
            sealed = eden_room_m3b_seal_carried(handle, *seat, clock(), data, size, wire.data(), wire.size(), &target,
                                                &written);
        }
#ifdef EDEN_P2P_VOLUNTEER
        if (!outside_seat && (sealed != EDEN_DHT_OK || written == 0)) {
            written = 0;
            sealed = eden_room_m3b_seal_outside(handle, *seat, clock(), data, size, wire.data(), wire.size(), &target,
                                                &written);
        }
#endif
        if (sealed != EDEN_DHT_OK || written == 0 || written > wire.size()) {
            ++(outside_seat ? admission_counts.outside_seal_refused : admission_counts.seal_refused);
            return 0; // not sent: ENet treats it as lost
        }
        ++(outside_seat ? admission_counts.outside_sealed : admission_counts.sealed);
        return SendSealed(socket_native, *seat, FromAbi(target), wire.data(), written, size);
    }

    /// A seat's sealed datagram on the room socket; ENet's own `size` when it went out whole.
    int SendSealed(std::uintptr_t socket_native, std::uint64_t seat, const Endpoint& to, const std::uint8_t* wire,
                   std::size_t written, std::size_t size) {
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = htonl(to.ip);
        sin.sin_port = htons(to.port);
#ifdef _WIN32
        const int sent = sendto(static_cast<SOCKET>(socket_native), reinterpret_cast<const char*>(wire),
                                static_cast<int>(written), 0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
#else
        const auto sent = sendto(static_cast<int>(socket_native), wire, written, 0,
                                 reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
#endif
        if (sent >= 0 && static_cast<std::size_t>(sent) == written) {
            admission_counts.sent_bytes += written;
            down_windows[seat].Sent(written); // the carrier charges it to this seat's down window
            return static_cast<int>(size);
        }
        return sent < 0 && !WouldBlock() ? -1 : 0;
    }

    /// The tunnel step of the room's receive intercept: a carried seat's datagram from its member, opened as that
    /// seat's ENet datagram. -1 for anything open_carried does not take (the adapter's ingress then sees it).
    int CarriedOpen(std::uint32_t ip, std::uint16_t port, const std::uint8_t* data, std::size_t size,
                    std::uint8_t* out, std::size_t out_capacity, std::size_t* written, std::uint32_t* from_ip,
                    std::uint16_t* from_port) {
        std::uint64_t seat = 0;
        std::size_t opened = 0;
        if (!seats.empty() && size >= 4 &&
            (std::memcmp(data, "SEA1", 4) == 0 || std::memcmp(data, "SEC1", 4) == 0 ||
             std::memcmp(data, "SEH1", 4) == 0)) {
            // FFI-CHANGES-paths R1/R5: a seat's own path to the creator. The core answers a new tuple itself on the
            // room socket (cookie, then challenge, each no larger than the request), moves the path on the sealed
            // echo, and opens payload only from the seat's proven tuple: delivered as that seat's ENet datagram,
            // never anything for the room's ingress.
            if (eden_room_m3b_open_carried(handle, ToAbi(Endpoint{ip, port}), clock(), data, size, out, out_capacity,
                                           &seat, &opened) == EDEN_DHT_OK &&
                opened != 0 && opened <= out_capacity && SeatPeer(seat)) {
                outside.erase(seat); // §12: on its own path now, no volunteer's lease
                const auto address = *SeatPeer(seat); // F3: a direct seat keeps its first tuple for ENet
                *written = opened;
                *from_ip = address.ip;
                *from_port = address.port;
                return 1;
            }
            return 0;
        }
        if (seats.empty() || size < 5 || std::memcmp(data, "EDRA\x01", 5) != 0) {
            return -1;
        }
#ifdef EDEN_P2P_VOLUNTEER
        {
            // F3/§12: also a seat that resumed onto a volunteer's lane (none of them joined outside).
            // An outside route's lease acknowledgement: typed control, consumed here, never ENet's.
            if (size == EDEN_ROOM_M3B_VOLUNTEER_RENEWAL_WIRE &&
                eden_room_m3b_open_outside_renewal(handle, ToAbi(Endpoint{ip, port}), clock(), data, size) ==
                    EDEN_DHT_OK) {
                ++admission_counts.outside_renewal_acks;
                return 0;
            }
            if (eden_room_m3b_open_outside(handle, ToAbi(Endpoint{ip, port}), clock(), data, size, out, out_capacity,
                                           &seat, &opened) == EDEN_DHT_OK &&
                // §12: any seat this room carries, also one that resumed onto a volunteer's lane from a member's.
                opened != 0 && opened <= out_capacity && SeatPeer(seat)) {
                ++admission_counts.outside_opened;
                // §12 (co6): a seat that resumed onto a volunteer's lane rides it as an outside seat does from its
                // join: the creator keeps that lane's lease (the renewal loop) for it.
                outside.insert(seat);
                admission_counts.received_bytes += size;
                const auto address = *SeatPeer(seat);
                *written = opened;
                *from_ip = address.ip;
                *from_port = address.port;
                return 1;
            }
            ++admission_counts.outside_open_refused; // not an outside seat's: the member tunnels' open decides
            seat = 0;
            opened = 0;
        }
#endif
        if (eden_room_m3b_open_carried(handle, ToAbi(Endpoint{ip, port}), clock(), data, size, out, out_capacity,
                                       &seat, &opened) != EDEN_DHT_OK ||
            opened == 0 || opened > out_capacity || !SeatPeer(seat)) {
            ++admission_counts.open_unmatched;
            if (FindRoute(Endpoint{ip, port}) != nullptr) {
                // R1284 5: on a carrier's route (a seated member's own tuple) a frame that does not open is consumed
                // here: forged, repeated or late, never something for the room's ingress.
                ++admission_counts.open_consumed;
                return 0;
            }
            return -1;
        }
        ++admission_counts.opened;
        admission_counts.received_bytes += size;
        outside.erase(seat); // §12: on a member's tunnel now, no volunteer's lease
        const auto address = *SeatPeer(seat);
        *written = opened;
        *from_ip = address.ip;
        *from_port = address.port;
        return 1;
    }
#endif
    /// The creator's stable member ID for this room's rosters (random, nonzero).
    std::array<std::uint8_t, 16> creator_id{};
    std::uint64_t rosters_sent = 0;
    std::uint64_t pairs_introduced = 0;
    /// Guest pairs whose introduction reached both guests, by (lower, higher) member; gone with either member.
    std::set<std::pair<std::array<std::uint8_t, 16>, std::array<std::uint8_t, 16>>> introduced;
    bool Introduced(const std::array<std::uint8_t, 16>& a, const std::array<std::uint8_t, 16>& b) const {
        return introduced.contains(a < b ? std::pair{a, b} : std::pair{b, a});
    }
    /// Set at the start of a hand-over: no new seat is verified or committed from then on.
    bool frozen = false;

    using MemberId = std::array<std::uint8_t, 16>;
#ifdef EDEN_P2P_CREATOR_LINKS
    // --- R1250 A: the creator's own pairs (creator_pairs.h) -------------------------------------------------------
    //
    // Started only for a seat whose control agreed creator links (bit 3): without such a seat nothing here runs and
    // the room behaves as before. The engine is the guests' pair engine in its creator role; the hub feeds it the
    // roster and map it seals, seals its introductions (seal_own_intro), hands it the datagrams of its pairs' room
    // addresses and the hub-path frames members address to the creator, and sends what it sends.
    std::shared_ptr<CreatorPairs> creator_pairs;
    std::set<MemberId> own_introduced; ///< Guests the creator holds a pair session with (gone with the member).
    eden_room_m2_roster_info creator_roster{};
    eden_room_m2_roster_addresses creator_map{};
    std::mutex creator_mutex; ///< Guards the three below: the engine calls its sink from any thread.
    std::function<bool(std::span<const std::uint8_t>)> creator_deliver;
    std::function<bool(std::span<const std::vector<std::uint8_t>>, std::size_t)> creator_room;
    /// The engine's hub-path frames (to member, frame), sent on the room's service thread (OnIdle).
    std::deque<std::pair<MemberId, std::vector<std::uint8_t>>> creator_relays;
    bool creator_unattached_traced = false; ///< "no creator member attached" traced (once per room).
    /// The engine's datagrams, queued under its own lock and sent by the same caller right after it returns
    /// (FlushCreatorDatagrams): no socket send happens under the engine's lock, and none waits for a later pass.
    struct CreatorSend {
        Endpoint to;
        std::vector<std::uint8_t> bytes;
        std::function<bool()> allow;
        std::function<void()> sent;
    };
    std::deque<CreatorSend> creator_datagrams;

    void FlushCreatorDatagrams() {
        std::deque<CreatorSend> queued;
        {
            std::lock_guard lock{creator_mutex};
            queued.swap(creator_datagrams);
        }
        for (auto& send : queued) {
            if (send.allow && !send.allow()) {
                continue; // rechecked at the send, as a member's raw queue does
            }
            CreatorDatagram(send.to, std::move(send.bytes));
            if (send.sent) {
                send.sent();
            }
        }
    }

    /// A datagram of the creator's pairs on the room socket (tests: on their wire instead).
    void CreatorDatagram(const Endpoint& to, std::vector<std::uint8_t> bytes) {
#ifdef EDEN_P2P_MEMBER_ADMISSION
        if (options.member_admission && SyntheticCarried(to)) {
            ++admission_counts.synthetic_swallowed; // R1284 2: never on the wire, the test wire included
            return;
        }
#endif
#ifdef EDEN_P2P_PLANNED_FIXTURES
        if (options.allow_loopback && options.test_creator_datagram) {
            options.test_creator_datagram(to, std::move(bytes)); // test builds only
            return;
        }
#endif
        if (!socket_closed) {
            (void)Send(this, ToAbi(to), bytes.data(), bytes.size());
        }
    }

    CreatorPairs* CreatorEngine() {
        if (creator_pairs) {
            return creator_pairs.get();
        }
        {
            std::lock_guard lock{creator_mutex}; // CodeRoomHub::CreatorEngine reads it from other threads
            creator_pairs = MakeCreatorPairs(options.trace);
        }
        CodeRoomPairs::Sink sink;
        sink.datagram = [this](const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()>,
                               std::function<bool()> allow) {
            std::lock_guard lock{creator_mutex};
            creator_datagrams.push_back({to, std::move(bytes), std::move(allow), {}});
        };
        sink.datagram_sent = [this](const Endpoint& to, std::vector<std::uint8_t> bytes, std::function<void()>,
                                    std::function<bool()> allow, std::function<void()> sent) {
            std::lock_guard lock{creator_mutex};
            creator_datagrams.push_back({to, std::move(bytes), std::move(allow), std::move(sent)});
        };
        sink.relay = [this](std::span<const std::uint8_t, 16> member, std::span<const std::uint8_t> frame) {
            MemberId to{};
            std::copy(member.begin(), member.end(), to.begin());
            std::lock_guard lock{creator_mutex};
            creator_relays.emplace_back(to, std::vector<std::uint8_t>(frame.begin(), frame.end()));
            return true;
        };
        sink.deliver = [this](std::span<const std::uint8_t> message) {
            std::function<bool(std::span<const std::uint8_t>)> deliver;
            {
                std::lock_guard lock{creator_mutex};
                deliver = creator_deliver;
            }
            return deliver && deliver(message);
        };
        sink.room = [this](std::span<const std::vector<std::uint8_t>> copies, std::size_t reserve) {
            std::function<bool(std::span<const std::vector<std::uint8_t>>, std::size_t)> room;
            {
                std::lock_guard lock{creator_mutex};
                room = creator_room;
            }
            return room && room(copies, reserve);
        };
        sink.control = [](std::span<const std::uint8_t>) { return false; }; // the creator holds no member control
        creator_pairs->Bind(std::move(sink));
        creator_pairs->SetRoom(creator_roster, creator_map, std::span<const std::uint8_t, 16>{creator_id});
        Trace("creator links: the creator's pair engine started");
        return creator_pairs.get();
    }

    bool CarriedSeat(std::uint64_t seat) const {
#ifdef EDEN_P2P_MEMBER_ADMISSION
        return carried.contains(seat);
#else
        (void)seat;
        return false;
#endif
    }

    /// The creator's pair with the guest of `seat`, when its control agreed creator links: one introduction sealed
    /// on that guest's control (no candidates); the creator's session goes to its engine with the seat's observed
    /// room address as the pair's only address.
    void IntroduceCreator(std::uint64_t seat, const Endpoint& room_address, std::uint64_t generation,
                          std::uint32_t lifetime_ms) {
        const auto it = controls.find(seat);
        if (it == controls.end() || !it->second.mapped ||
            eden_room_m3b_creator_links_capable(it->second.control) == 0 ||
            (room_address.port == 0 && !CarriedSeat(seat))) {
            return;
        }
        const auto guest = IdOf(it->second.info);
        if (own_introduced.contains(guest)) {
            return;
        }
        {
            // Nothing would read the pair lane without the creator's own member attached (AttachCreatorPairs): no
            // creator pair then, and every guest keeps the room path to the creator, as before creator links.
            std::lock_guard lock{creator_mutex};
            if (!creator_deliver) {
                if (!creator_unattached_traced) {
                    creator_unattached_traced = true;
                    Trace("creator links: no creator member attached; no creator pair introduced");
                }
                return;
            }
        }
        eden_room_m2_intro_info intro{};
        std::copy(std::begin(it->second.info.room), std::end(it->second.info.room), intro.room);
        intro.coordinator_generation = it->second.info.coordinator_generation;
        intro.roster_generation = generation;
        auto a = creator_id;
        auto b = guest;
        if (b < a) {
            std::swap(a, b);
        }
        std::copy(a.begin(), a.end(), intro.members[0]);
        std::copy(b.begin(), b.end(), intro.members[1]);
        intro.lifetime_ms = lifetime_ms;
        std::uint8_t secret[32]{};
        std::uint8_t challenge[16]{};
        if (!OsRandomBytes(intro.pair, sizeof(intro.pair)) || !OsRandomBytes(secret, sizeof(secret)) ||
            !OsRandomBytes(challenge, sizeof(challenge))) {
            Trace("creator link: no randomness");
            crypto_wipe(secret, sizeof(secret));
            return;
        }
        std::uint8_t frame[512];
        eden_room_m2_pair* pair = nullptr;
        const auto opened_ms = SteadyMs(); // the pair engine's clock
        const auto n = eden_room_m2_seal_own_intro(it->second.control, &intro, secret, opened_ms, challenge, frame,
                                                   sizeof(frame), &pair);
        crypto_wipe(secret, sizeof(secret));
        crypto_wipe(challenge, sizeof(challenge));
        if (n == 0 || pair == nullptr) {
            Trace("creator link not introduced");
            if (pair != nullptr) {
                eden_room_m2_pair_stop(pair);
            }
            return;
        }
        if (!Send(seat, frame, n)) {
            eden_room_m2_pair_stop(pair);
            crypto_wipe(frame, sizeof(frame));
            return;
        }
        crypto_wipe(frame, sizeof(frame));
        if (CreatorEngine()->AdoptOwnPair(pair, intro, opened_ms, room_address)) {
            own_introduced.insert(guest);
            Trace("creator link introduced");
        }
    }

    /// The engine's hub-path frames, on the room's service thread: to each member as the room forwards a member's.
    /// A frame for a member that left, or whose connection is gone, is counted and dropped: it never sends anyone
    /// away, ends the room or holds the pass (the room's own path for that member ended with it).
    void SendCreatorRelays(CodeRoomHub& hub) {
        std::deque<std::pair<MemberId, std::vector<std::uint8_t>>> queued;
        {
            std::lock_guard lock{creator_mutex};
            queued.swap(creator_relays);
        }
        for (const auto& [to, frame] : queued) {
            const auto seat = std::find_if(controls.begin(), controls.end(),
                                           [&](const auto& entry) { return IdOf(entry.second.info) == to; });
            if (seat == controls.end() || link == nullptr ||
                !link->SendCarried(seat->first, creator_id, std::span<const std::uint8_t>{frame})) {
                if (hub.relay_counts.creator_dropped.fetch_add(1) == 0) {
                    Trace("creator link: a hub-path frame dropped (its member is gone)"); // once; the count has the rest
                }
            }
        }
    }
#endif
    static MemberId IdOf(const eden_room_m2_member_info& info) {
        MemberId id{};
        std::copy(std::begin(info.member), std::end(info.member), id.begin());
        return id;
    }

    /// An introduction candidate: the tuple the hub sees for a member, if a peer elsewhere could use it.
    static eden_dht_endpoint Candidate(const Endpoint& seen) {
        const std::uint8_t first = static_cast<std::uint8_t>(seen.ip >> 24);
        const bool usable = seen.port != 0 && seen.ip != 0 && first != 127 && first < 224 &&
                            !(first == 169 && static_cast<std::uint8_t>(seen.ip >> 16) == 254);
        return usable ? ToAbi(seen) : eden_dht_endpoint{};
    }

    bool Send(std::uint64_t seat, const std::uint8_t* frame, std::size_t size) {
        if (link == nullptr) {
            return false;
        }
        if (size == 0 || !link->SendControl(seat, std::span<const std::uint8_t>{frame, size})) {
            // A member that misses a roster, map or introduction could keep a departed peer or a one-sided pair:
            // end its connection instead; its Release sends the others a corrected roster.
            Trace("control frame not queued; retiring its member");
            link->Retire(seat);
            return false;
        }
        return true;
    }

    /// After each committed change: the roster (the creator plus exactly the active guests, sorted) and its address
    /// map to every guest with a control channel.
    /// The roster (the creator plus every member, sorted) and its address map at the adapter's committed generation.
    /// A successor's room lists the staying guests still expected back, at their kept addresses. Returns the entry
    /// count (0: none can be built) and whether every address is known.
    std::size_t BuildRoster(eden_room_m2_roster_info& roster, eden_room_m2_roster_addresses& map, bool& mapped) {
        std::uint64_t generation = 0;
        if (link == nullptr || eden_room_m2_roster_generation(handle, &generation) != EDEN_DHT_OK) {
            Trace("roster generation unavailable");
            return 0;
        }
        std::vector<std::pair<MemberId, std::optional<std::array<std::uint8_t, 4>>>> entries;
        auto creator = link->CreatorAddress();
#ifdef EDEN_P2P_ROOM_M3
        if (!creator && restored) {
            creator = creator_address; // a successor's own address, kept, before its local member joined
        }
        for (const auto& [seat, member] : returning_members) {
            entries.emplace_back(IdOf(member.info), member.address);
        }
#endif
        entries.emplace_back(creator_id, creator);
        for (const auto& [seat, member] : controls) {
            entries.emplace_back(IdOf(member.info), link->SeatAddress(seat));
        }
        if (entries.size() > HubCapacity) {
            return 0;
        }
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        roster = {};
        roster.generation = generation;
        std::copy(creator_id.begin(), creator_id.end(), roster.coordinator);
        map = {};
        map.generation = generation;
        mapped = true;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            std::copy(entries[i].first.begin(), entries[i].first.end(), roster.members[i]);
            if (entries[i].second) {
                std::copy(entries[i].second->begin(), entries[i].second->end(), map.addrs[i]);
            } else {
                mapped = false;
            }
        }
        return entries.size();
    }

    void SendRosters() {
        if (link == nullptr || controls.empty()) {
            return;
        }
        for (auto& entry : controls) {
            entry.second.mapped = false;
        }
        eden_room_m2_roster_info roster{};
        eden_room_m2_roster_addresses map{};
        bool mapped = false;
        const std::size_t members = BuildRoster(roster, map, mapped);
        if (members == 0) {
            return;
        }
#ifdef EDEN_P2P_ROOM_RELAY
        RelayRoster(roster);
#endif
#ifdef EDEN_P2P_CREATOR_LINKS
        // The creator's own engine sees the same roster and map as the guests (members that left take their pair
        // with the creator along).
        creator_roster = roster;
        creator_map = map;
        if (creator_pairs) {
            creator_pairs->SetRoom(roster, map, std::span<const std::uint8_t, 16>{creator_id});
        }
#endif
        const std::uint64_t generation = roster.generation;
        std::uint8_t frame[512];
        std::size_t sealed = 0;
        for (auto& [seat, member] : controls) {
            const auto n = eden_room_m2_seal_roster(member.control, &roster, frame, sizeof(frame));
            if (!Send(seat, frame, n)) {
                Trace("roster not sent");
                continue;
            }
            ++sealed;
            if (!mapped) {
                continue;
            }
            const auto m = eden_room_m2_seal_addresses(member.control, &map, frame, sizeof(frame));
            member.mapped = Send(seat, frame, m);
            if (!member.mapped) {
                Trace("address map not sent");
            }
        }
        if (!mapped) {
            Trace("address map incomplete");
        }
        rosters_sent += sealed;
        Trace("roster generation=" + std::to_string(generation) + " members=" + std::to_string(members) +
              " sent=" + std::to_string(sealed));
    }

    /// The new guest and each other guest form a new pair: one introduction, protected for each of the two on its
    /// own control channel. Each copy names the other guest's tuple as the hub sees it. Existing pairs stay.
    void Introduce(std::uint64_t seat) {
        const auto joined = controls.find(seat);
        if (link == nullptr || joined == controls.end() || !joined->second.mapped) {
            return;
        }
        // The introduction lifetime is the core's (PairTiming, Ruling 855); none without it, and no fallback figure.
        const auto& timing = RoomAbi::PairTiming();
        if (!timing) {
            Trace("introduction: core timing refused");
            return;
        }
        std::uint64_t generation = 0;
        if (eden_room_m2_roster_generation(handle, &generation) != EDEN_DHT_OK) {
            return;
        }
        const auto seen = [this](std::uint64_t s) {
            const auto it = seats.find(s);
            if (it == seats.end()) {
                return eden_dht_endpoint{};
            }
            Endpoint address = it->second.peer;
#ifdef EDEN_P2P_MEMBER_ADMISSION
            if (carried.contains(s)) {
                // A carried seat's room connection has a synthetic address: the others get the carrier's observed
                // hint for it, or no candidate (contract: stored apart from the transport address, never the carrier's).
                const auto hint = carried_hint.find(s);
                address = hint == carried_hint.end() ? Endpoint{} : hint->second;
            }
#endif
            if (options.allow_loopback && options.test_pair_candidate && address.ip == LoopbackIpv4) {
                return Candidate(options.test_pair_candidate(address));
            }
            return Candidate(address);
        };
        for (auto& [other, member] : controls) {
            if (other == seat || !member.mapped) {
                continue;
            }
            eden_room_m2_intro_info intro{};
            std::copy(std::begin(joined->second.info.room), std::end(joined->second.info.room), intro.room);
            intro.coordinator_generation = joined->second.info.coordinator_generation;
            intro.roster_generation = generation;
            auto a = IdOf(joined->second.info);
            auto b = IdOf(member.info);
            if (b < a) {
                std::swap(a, b);
            }
            std::copy(a.begin(), a.end(), intro.members[0]);
            std::copy(b.begin(), b.end(), intro.members[1]);
            intro.lifetime_ms = timing->introduction_lifetime_ms;
            std::uint8_t secret[32]{};
            if (!OsRandomBytes(intro.pair, sizeof(intro.pair)) || !OsRandomBytes(secret, sizeof(secret))) {
                Trace("introduction: no randomness");
                crypto_wipe(secret, sizeof(secret));
                return;
            }
            std::uint8_t frame[512];
            bool both = true;
            // The joined guest learns where the other one is, and the other one learns where the joined guest is.
            for (const auto& [to, about] : {std::pair{seat, other}, std::pair{other, seat}}) {
                intro.candidates[0] = seen(about);
#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
                intro.candidates[1] = {};
                if (local_reports_enabled) {
                    const auto receiver = seats.find(to);
                    const auto peer = seats.find(about);
                    if (receiver != seats.end() && receiver->second.member && peer != seats.end() &&
                        peer->second.member) {
                        (void)eden_room_local_pair_candidate(seen(to), intro.candidates[0],
                            receiver->second.local_report, peer->second.local_report, &intro.candidates[1]);
                    }
                }
#endif
                auto* control = controls[to].control;
                const auto n = eden_room_m2_seal_intro(control, &intro, secret, frame, sizeof(frame));
                both = Send(to, frame, n) && both;
            }
            crypto_wipe(secret, sizeof(secret));
            crypto_wipe(frame, sizeof(frame));
            if (both) {
                ++pairs_introduced;
                introduced.emplace(a, b);
#if defined(EDEN_P2P_ROOM_RELAY) || defined(EDEN_P2P_ROOM_PLANNED)
                // What the hub later carries for this pair is read against this introduction only.
                ObservedPair observation;
                std::copy(std::begin(intro.pair), std::end(intro.pair), observation.pair.begin());
                observation.term = intro.coordinator_generation;
                observed.insert_or_assign(std::pair{a, b}, observation);
#endif
            } else {
                Trace("introduction not sent");
            }
        }
#ifdef EDEN_P2P_CREATOR_LINKS
        // R1250 A: after the guests' pairs, the creator's own with the joined guest (its seat agreed creator links;
        // contract 4.2). Its only address is the seat's room connection as the hub sees it.
        if (const auto s = seats.find(seat); s != seats.end()) {
            Endpoint room_address = s->second.peer; // the exact tuple of its room connection, whatever its scope
#ifdef EDEN_P2P_MEMBER_ADMISSION
            // FFI-CHANGES-paths.md row 7 / R6: a carried seat's creator pair gets a direct leg. Its synthetic address is
            // never on the wire; its candidate is the tuple its carrier observed (the core's filtered hint, never
            // 198.18/15), which is where the guest's offers to the creator's room endpoints come from. The existing
            // offer/accept/acknowledge proves it; no hint, or no answer, keeps the pair on the member route as before.
            if (carried.contains(seat)) {
                const auto hint = carried_hint.find(seat);
                room_address = hint != carried_hint.end() ? hint->second : Endpoint{};
            }
#endif
            if (options.allow_loopback && options.test_pair_candidate && room_address.ip == LoopbackIpv4) {
                room_address = options.test_pair_candidate(room_address); // a fixture's wire end for that loopback socket
            }
            IntroduceCreator(seat, room_address, generation, timing->introduction_lifetime_ms);
        }
#endif
    }
#endif

#if defined(EDEN_P2P_ROOM_RELAY) || defined(EDEN_P2P_ROOM_PLANNED)
    // --- the pair frames the hub carries (R812 i; E-P1) ----------------------------------------------------------
    //
    // Read once per carried frame and shared: the relay strands a fallen pair from it, and the planned hand-over
    // discards any leg whose fallback it carried since its collection (R842).

    static constexpr std::uint8_t PairData = 1;
    static constexpr std::uint8_t PairOffer = 2;
    static constexpr std::uint8_t PairAccept = 3;
    static constexpr std::uint8_t PairFallback = 4;
    using MemberPair = std::pair<MemberId, MemberId>; ///< (lower, higher)

    /// An introduced pair as the hub carries it: its frames are matched to the introduction (pair ID and term, both
    /// in the plain pair header) and to a fresh sequence per side, never to a type prefix alone. Advisory: only the
    /// endpoints can authenticate a pair frame.
    struct ObservedPair {
        std::array<std::uint8_t, 16> pair{};
        std::uint64_t term = 0;
        std::array<std::uint64_t, 2> controls{}; ///< Last offer/accept/fallback sequence per side.
        std::array<std::uint64_t, 2> data{};     ///< Last data sequence per side.
    };
    std::map<MemberPair, ObservedPair> observed;

    static std::uint64_t Be64(const std::uint8_t* bytes) {
        std::uint64_t value = 0;
        for (int i = 0; i < 8; ++i) {
            value = (value << 8) | bytes[i];
        }
        return value;
    }

    /// The pair kind of `frame` sent by side `side` (0: the lower member ID), if it is a fresh frame of this
    /// introduction: EDMT 2 header, side byte, pair ID, sequence (BE64) and term (BE64) in the clear.
    static std::optional<std::uint8_t> Observe(ObservedPair& pair, std::size_t side, std::span<const std::uint8_t> frame) {
        constexpr std::size_t Control = EDEN_ROOM_M2_PAIR_OVERHEAD + 16;
        if (frame.size() <= EDEN_ROOM_M2_PAIR_OVERHEAD ||
            frame.size() > EDEN_ROOM_M2_PAIR_OVERHEAD + EDEN_ROOM_M2_PAIR_PAYLOAD_MAX ||
            std::memcmp(frame.data(), "EDMT\x02", 5) != 0 || frame[6] != side ||
            !std::equal(pair.pair.begin(), pair.pair.end(), frame.begin() + 8) || Be64(frame.data() + 32) != pair.term) {
            return std::nullopt;
        }
        std::uint64_t* last = nullptr;
        const std::uint8_t kind = frame[5];
        if (kind == PairData && frame[7] <= 1) {
            last = &pair.data[side];
        } else if ((kind == PairOffer || kind == PairAccept || kind == PairFallback) && frame[7] == 0 &&
                   frame.size() == Control) {
            last = &pair.controls[side];
        } else {
            return std::nullopt;
        }
        const std::uint64_t sequence = Be64(frame.data() + 24);
        if (sequence <= *last) {
            return std::nullopt;
        }
        *last = sequence;
        return kind;
    }

    static MemberPair Ordered(const MemberId& a, const MemberId& b) {
        return a < b ? MemberPair{a, b} : MemberPair{b, a};
    }

    /// A member left: nothing observed of its pairs remains.
    void ForgetObserved(const MemberId& gone) {
        std::erase_if(observed,
                      [&](const auto& entry) { return entry.first.first == gone || entry.first.second == gone; });
    }

    /// The room queued a pair frame from one seated member to another: read once, then each user of it.
    void OnCarried(CodeRoomHub& hub, std::uint64_t from_seat, std::uint64_t to_seat, std::span<const std::uint8_t> frame) {
        const auto a = controls.find(from_seat);
        const auto b = controls.find(to_seat);
        if (a == controls.end() || b == controls.end()) {
            return;
        }
        const auto from = IdOf(a->second.info);
        const auto key = Ordered(from, IdOf(b->second.info));
        const auto it = observed.find(key);
        if (it == observed.end()) {
            return;
        }
        const auto kind = Observe(it->second, from == key.second ? 1 : 0, frame);
        if (!kind) {
            return;
        }
#ifdef EDEN_P2P_ROOM_PLANNED
        PlannedWitness(hub, key, *kind);
#endif
#ifdef EDEN_P2P_ROOM_RELAY
        RelayObserved(hub, key, *kind);
#endif
    }
#endif

#ifdef EDEN_P2P_ROOM_RELAY
    // --- participant relay, the coordinator (R797, R801, R804, R806, R812; E-R3) ---------------------------------
    //
    // One core pool per roster generation, for the roster every member's control was sealed with. A member's
    // intent (EDMI 12) and route report (EDMI 15) are opened by the pool on that member's own control, each checked
    // for its exact length first. A changed consent goes to every member as the core's snapshot (EDMI 13), ahead of
    // any grant on the same control. A pair is stranded only by the hub's own observation (R812 i): it carried the
    // pair's fallback (EDMT 4) and then its game data (EDMT 1); an accept (EDMT 3) ends both. A leg is proved only
    // by the core's own reachability collection (R812 ii, R820, as SSC S6c): each new stranded observation opens one
    // (EDAE 9 on EDMI 7; a newer one replaces the open one) when a stranded pair of seated members has a consenting
    // candidate, and so does resumed game data of a pair still stranded without a grant, at most once per steady
    // window (R828 item 6, R832, below); each member answers from its own pairs' direct evidence (EDAE 10), and every filed answer adds the
    // core's mutual-edge graph. A proved leg goes with its own fallback, and with the pool (roster, term) or its
    // consent. Candidates are the other consenting seated members with both legs proved; the core ranks them by the
    // admitted reports (advisory only) and allocates (allocate_reported). The grant material (EDMI 14) goes to both
    // endpoints and the relay. No candidate or no slot: the pair stays on the hub, the last resort. No framing,
    // figure, timer or ceiling of our own: every frame here is one control frame on the room's existing channel.

    static constexpr std::uint8_t RelayIntentKind = 12;
    static constexpr std::uint8_t RelayBit = 4; ///< RelayGrant::told: bit 0, 1 the endpoints, this one the relay.

    /// One allocation and its grant distribution.
    struct RelayGrant {
        std::uint8_t slot = 0;
        std::uint64_t serial = 0; ///< Read from the allocation, before any material went out.
        // The issuing pool's scope, kept for the coordinator release with notices (E-R6, R816).
        std::array<std::uint8_t, 16> room{};
        std::uint64_t term = 0;
        std::uint64_t roster_generation = 0;
        MemberPair endpoints;
        std::vector<MemberId> candidates; ///< The core chose among these.
        std::optional<MemberId> relay;    ///< Known once the core sealed its material (it names the relay only so).
        std::uint8_t told = 0;
        /// 0.3.2 (R1224): a room route from the core's route step (a detour of a pair that may be direct, or a pair
        /// with no direct route), automatic and without consent. Released by the step's RETURN_DIRECT or when a party
        /// leaves its seat; never for "no longer stranded".
        bool room_route = false;
    };

    /// The open reachability collection: its core reports, which seats were asked, and the legs that fell back
    /// since it opened. The core's graph is cumulative within one collection, so a later reply could bring back an
    /// edge lost meanwhile: those legs are never merged from it (R821). Opened, accepted, read and stopped on the
    /// room's thread only.
    struct RelayAsking {
        eden_room_m3b_reports* reports = nullptr;
        std::array<std::uint8_t, EDEN_ROOM_M3B_COLLECTION_LEN> context{};
        std::set<std::uint64_t> asked;
        std::set<MemberPair> invalidated;
    };

    eden_room_m3b_relay_pool* relay_pool = nullptr;
    eden_room_m2_roster_info relay_roster{}; ///< The pool's roster: the collection's, in its graph's index order.
    std::uint64_t relay_generation = 0;
    std::array<std::uint8_t, 16> relay_room{};
    std::uint64_t relay_term = 0;
    bool consent_changed = false;          ///< An intent changed this pool's consent: its snapshot is told.
    bool routing_only_snapshot = false;    ///< 0.3.2: told for routing only (no intent yet): capable seats only.
    /// 0.3.2 (R1234): the spare forwarding the creator offers in its local row. The core takes this row as given and
    /// refuses one above its own forwarding limit (FORWARD_LIMIT = 16 * 1024, relay.rs; RouteReport::valid_legs); it
    /// clamps only a member's sealed report v2. SSC passes the same figure (allocate.rs).
    static constexpr std::uint16_t ChairSpare = 16 * 1024;
    /// 0.3.2: the core's report interval (MIN_INTERVAL_MS, 2 s; a member's reports keep it too): a row offered sooner
    /// is held as pending, not taken.
    static constexpr std::uint64_t ChairRowIntervalMs = 2000;
    bool chair_row_taken = true;           ///< 0.3.2: the core took the creator's last local row (traced on a change).
    std::uint64_t chair_row_offered_ms = 0; ///< 0.3.2: when the creator's last local row was offered (0: never).
#ifdef EDEN_P2P_CREATOR_LINKS
    bool creator_consent_told = false; ///< R1250 A: the creator's engine holds the pool's current snapshot.
    std::uint64_t creator_row_offered_ms = 0; ///< R1250 A: when its own pairs' samples were last offered (0: never).
    bool creator_row_taken = false; ///< R1250 A: the core took the last ones (traced on a change, the first included).
#endif
#if defined(EDEN_P2P_PLANNED_FIXTURES) && defined(EDEN_P2P_ROOM_ROUTING)
    // --- Ruling 1263 B: the route-decision trace (test builds only, SessionOptions::test_route_trace) ------------
    std::map<MemberId, std::uint32_t> route_trace_reports; ///< Reports v2 the pool took, per member.
    std::map<MemberId, std::uint32_t> route_trace_refused; ///< Reports v2 the pool refused, per member.
    std::string route_trace_last; ///< The last step's inputs and result, without ages: a line only on a change.
    std::uint64_t route_trace_creator_row_ms = 0; ///< When the creator's pair row was last taken (0: never).
    std::uint64_t route_trace_chair_row_ms = 0;   ///< When the chair's transport row was last taken (0: never).
    std::string route_trace_creator_row;          ///< The creator pair row last offered, as text.
    std::string route_trace_chair_row;            ///< The chair transport row last offered, as text.

    /// Test builds only (the whole block is EDEN_P2P_PLANNED_FIXTURES); a real-network rig needs no loopback for it.
    bool RouteTraceOn() const {
        return options.test_route_trace;
    }

    /// One row as text, in the pool's roster order: per place srtt/rttvar/loss (bp); "c" marks the creator.
    std::string RowText(const eden_room_m3b_relay_leg_sample (&legs)[8]) const {
        const auto members = RelayMembers();
        std::string text;
        for (std::size_t i = 0; i < members.size() && i < 8; ++i) {
            text += " " + std::to_string(i) + (members[i] && *members[i] == creator_id ? "c" : "") + "=" +
                    std::to_string(legs[i].srtt_ms) + "/" + std::to_string(legs[i].rttvar_ms) + "/" +
                    std::to_string(legs[i].loss_basis_points);
        }
        return text;
    }

    static std::string MaskText(const std::uint8_t (&rows)[8], std::size_t n) {
        std::string text;
        for (std::size_t i = 0; i < n && i < 8; ++i) {
            text += (i == 0 ? "" : ",") + std::to_string(rows[i]);
        }
        return text;
    }

    /// One line per route step whose inputs or result changed: the evidence, each member's standing (seated, creator
    /// links agreed on its control, reports v2 the pool took/refused), the creator's pair row and the chair's
    /// transport row with their ages, and the result. With no decision, the reason as far as the hub can tell it;
    /// the guests' own rows are in their traces ("route row report v2"), the rest is the core's (unknown, not
    /// better, waiting for the interval, barred).
    void TraceRouteStep(const eden_room_m3b_route_evidence& evidence, const std::set<MemberId>& seated,
                        const eden_room_m3b_route_decision* decision, std::uint64_t now, const char* why) {
        if (!RouteTraceOn()) {
            return;
        }
#ifdef EDEN_P2P_CREATOR_LINKS
        const bool creator_on = creator_pairs != nullptr;
#else
        const bool creator_on = false;
#endif
        const auto members = RelayMembers();
        const auto n = std::min<std::size_t>(members.size(), 8);
        std::string key = "gen=" + std::to_string(evidence.roster_generation) +
                          " capable=" + std::to_string(evidence.capable) + " proved=" + MaskText(evidence.proved, n) +
                          " stranded=" + MaskText(evidence.stranded, n) +
                          " forwarding=" + MaskText(evidence.forwarding, n);
        std::string counts;
        std::string reason;
        for (std::size_t i = 0; i < n; ++i) {
            if (!members[i]) {
                continue;
            }
            const auto& id = *members[i];
            if (id == creator_id) {
                key += " | " + std::to_string(i) + "c creator_pairs=" + (creator_on ? "1" : "0");
                continue;
            }
            const auto seat = SeatOf(id);
            const auto* control = seat ? controls.at(*seat).control : nullptr;
#ifdef EDEN_P2P_CREATOR_LINKS
            const bool bit3 = control != nullptr && eden_room_m3b_creator_links_capable(control) != 0;
#else
            const bool bit3 = false;
#endif
            const bool agreed_routing = control != nullptr && eden_room_m3b_relay_control_capable(control) != 0;
            const auto taken = route_trace_reports.contains(id) ? route_trace_reports.at(id) : 0u;
            const auto refused = route_trace_refused.contains(id) ? route_trace_refused.at(id) : 0u;
            key += " | " + std::to_string(i) + " seated=" + (seated.contains(id) ? "1" : "0") +
                   " routing=" + (agreed_routing ? "1" : "0") + " creator_links=" + (bit3 ? "1" : "0") +
                   " reported=" + (taken != 0 ? "1" : "0");
            counts += " " + std::to_string(i) + ":" + std::to_string(taken) + "/" + std::to_string(refused);
            // The core marks a guest creator-pair capable from the control of a report v2 it took (feedback.rs).
            if (creator_on && reason.empty() && (!bit3 || taken == 0)) {
                reason = "creator pair not capable for member " + std::to_string(i) +
                         (!bit3 ? " (its control did not agree creator links)" : " (no report v2 taken yet)");
            }
        }
        // Per seat in roster order: the creator's own pair row (srtt/rttvar/loss bp, sample age) and its ENet reading of
        // the room connection (round trip/variance/loss bp, the chair row handed to observe_local).
        key += " | creator_pair_row " + route_trace_creator_row + " | creator_enet_row " + route_trace_chair_row;
        std::string result;
        if (decision == nullptr) {
            result = "none";
            if (why != nullptr) {
                reason = why;
            } else if (reason.empty() && creator_on && route_trace_creator_row_ms == 0) {
                reason = "the creator's pair row was never taken";
            } else if (reason.empty() && creator_on && now - route_trace_creator_row_ms > 2 * ChairRowIntervalMs) {
                reason = "the creator's pair row is stale";
            } else if (reason.empty()) {
                reason = "the core's (unknown, not better, waiting for the interval or barred)";
            }
        } else {
            result = decision->action == EDEN_ROOM_M3B_ROUTE_REQUEST_DETOUR  ? "detour"
                     : decision->action == EDEN_ROOM_M3B_ROUTE_RETURN_DIRECT ? "return"
                                                                              : "none";
            reason.clear();
        }
        key += " | result=" + result + (reason.empty() ? "" : " why=" + reason);
        if (key == route_trace_last) {
            return;
        }
        route_trace_last = key;
        const auto age = [now](std::uint64_t at) { return at == 0 ? std::string{"never"} : std::to_string(now - at); };
        Trace("route step " + key + " | reports" + counts + " | creator_pair_row_age_ms=" +
              age(route_trace_creator_row_ms) + " creator_enet_row_age_ms=" + age(route_trace_chair_row_ms));
    }
#endif
#ifdef EDEN_P2P_CREATOR_LINKS
    std::set<MemberId> creator_direct; ///< R1250 A: this pass, the guests whose creator pair is direct both ways.
#endif
    std::set<std::uint64_t> consent_told;  ///< Seats sealed the current snapshot (sent, or retired trying).
    std::set<MemberId> consenting;         ///< The pool's consent rows: a changed intent flips its member's row.
    std::set<MemberPair> fallen;           ///< The hub carried the pair's fallback and not yet its accept.
    std::set<MemberPair> stranded;         ///< Fallen, and the hub carried its game data since (R812 i).
    std::set<MemberPair> proved;           ///< Mutual direct legs from the core's collection graph (R812 ii).
    std::set<MemberPair> kept_on_hub;      ///< Stranded pairs already counted as left on the hub.
    /// Ruling 1342 3: pairs of a carried seat whose accept already asked for a collection. The hub reads an accept's
    /// kind and sequence without a key, so each pair asks once: a member repeating accepts cannot restart the open
    /// collection pass after pass. Later evidence comes with the steady window, as for every pair.
    std::set<MemberPair> accept_asked;
    /// Ruling 1342 2 (as SSC bf6f470): route reports taken per member, and per pair the consent relay that released
    /// its grant with that relay's report count then. It is not asked again for that pair until it reports again.
    std::map<MemberId, std::uint64_t> reports_from;
    std::map<MemberPair, std::pair<MemberId, std::uint64_t>> released_by;
    std::vector<RelayGrant> relay_grants;
    std::optional<RelayAsking> relay_asking;
    bool collection_wanted = false; ///< A new stranded observation asks for a collection.

    // Idle rooms have no keepalive (R828 item 6, R832; as SSC 614e9ae): a member answers a collection only from
    // direct evidence of the last DIRECT_EVIDENCE_MS (5 s), so legs that were idle when a stranded pair was
    // collected proved nothing then. A pair still stranded, whose fresh game data the hub carries again, and for
    // neither of whose members a grant exists, asks for one more collection once the last one opened (any trigger)
    // is at least a steady window old. So at most one extra collection per window for the pool, and none while the
    // room is idle: only carried data asks. A new pool starts with no time, so its first collection is not delayed;
    // a new stranded observation still opens one at once, as before.
    // The steady window is the core's STEADY_WINDOW_MS, from its timing (PairTiming, Ruling 855); SSC 614e9ae uses
    // the same figure for the same rule (participant/allocate.rs).
    bool wanted_by_resume = false;  ///< Log only: the wanted collection is a re-collection.
    std::optional<std::uint64_t> collection_opened_ms; ///< When this pool's last collection opened (any trigger).

    std::optional<std::uint64_t> SeatOf(const MemberId& id) const {
        for (const auto& [seat, member] : controls) {
            if (IdOf(member.info) == id) {
                return seat;
            }
        }
        return std::nullopt;
    }

    /// The pool roster's members in its order, the coordinator included; an unused (all-zero) place is empty.
    std::vector<std::optional<MemberId>> RelayMembers() const {
        std::vector<std::optional<MemberId>> members;
        for (const auto& entry : relay_roster.members) {
            MemberId id{};
            std::copy(std::begin(entry), std::end(entry), id.begin());
            const bool listed = std::any_of(id.begin(), id.end(), [](auto b) { return b != 0; });
            members.push_back(listed ? std::optional{id} : std::nullopt);
        }
        return members;
    }

    void StopAsking() {
        if (relay_asking) {
            eden_room_m3b_collection_stop(relay_asking->reports);
            relay_asking.reset();
        }
    }

    /// The pool for the roster just sealed (SendRosters, or a successor's greeting); kept within one generation and
    /// term. Nothing proved, asked or consenting crosses into the new pool.
    void RelayRoster(const eden_room_m2_roster_info& roster) {
        const eden_room_m2_member_info* info = nullptr;
        if (!controls.empty()) {
            info = &controls.begin()->second.info;
        } else if (!returning_members.empty()) {
            info = &returning_members.begin()->second.info;
        }
        if (info == nullptr ||
            (relay_pool != nullptr && relay_generation == roster.generation &&
             relay_term == info->coordinator_generation)) {
            return;
        }
        std::array<std::uint8_t, 16> room{};
        std::copy(std::begin(info->room), std::end(info->room), room.begin());
        auto* pool = eden_room_m3b_relay_pool_new(&roster, room.data(), info->coordinator_generation,
                                                  static_cast<std::uint8_t>(info->capacity));
        if (pool == nullptr) {
            Trace("relay pool not opened");
            return;
        }
        // FFI-CHANGES-batch1.md row 3a: the application's peaks (relay_peaks.h), on every roster's pool.
        if (const auto peaks = GetRelayPeaks();
            eden_room_m3b_relay_pool_set_peaks(pool, peaks.pair_bytes, peaks.tunnel_bytes_per_member) != EDEN_DHT_OK) {
            Trace("relay pool peaks refused");
        }
        if (!relay_grants.empty()) {
            // Their pool, and every slot in it, goes with its roster. No notice can follow: the core seals one only on
            // a control still on the issuing roster, and the members' paths no longer authorize on the new one.
            Trace("relay grants left with the old roster=" + std::to_string(relay_grants.size()));
        }
        eden_room_m3b_relay_pool_stop(relay_pool);
        relay_pool = pool;
        relay_roster = roster;
        relay_generation = roster.generation;
        relay_room = room;
        relay_term = info->coordinator_generation;
        consent_changed = false; // a new pool starts with nobody consenting: nothing new to tell
#ifdef EDEN_P2P_ROOM_ROUTING
        // 0.3.2: in-room routing needs every capable member to hold the pool's snapshot even when nobody ever
        // consents. Report v2 and room grants are sealed and opened against it. So a new pool tells its (all-Off)
        // snapshot at once to every routing-capable seat, and to each that joins later (the told loop runs while this
        // is set). An older member is told only after an intent changes, exactly as before: it sees nothing new.
        consent_changed = true;
        routing_only_snapshot = true;
#endif
        consent_told.clear();
#ifdef EDEN_P2P_CREATOR_LINKS
        creator_consent_told = false; // the new pool's snapshot goes to the creator's engine too
#endif
        consenting.clear();
        relay_grants.clear();
        // Fallen pairs of members still listed carry over; nothing stranded or proved does (its next hub data
        // strands it again, and a new collection proves anew), and no collection of the old roster stays open.
        const auto members = RelayMembers();
        const auto listed = [&](const MemberId& id) {
            return std::any_of(members.begin(), members.end(), [&](const auto& member) { return member == id; });
        };
        std::erase_if(fallen, [&](const MemberPair& pair) { return !listed(pair.first) || !listed(pair.second); });
        stranded.clear();
        proved.clear();
        kept_on_hub.clear();
        StopAsking();
        collection_wanted = false;
        wanted_by_resume = false;
        collection_opened_ms.reset(); // a new pool: its first collection is not delayed (R832)
    }

    void StopRelay() {
        StopAsking();
        eden_room_m3b_relay_pool_stop(relay_pool);
        relay_pool = nullptr;
        relay_grants.clear();
        // R1303 A: at Close, the carried seats' creator legs go too (StrandCarried adds them only while admitting).
        std::erase_if(stranded, [&](const MemberPair& p) { return p.first == creator_id || p.second == creator_id; });
    }

#ifdef EDEN_P2P_MEMBER_ADMISSION
    /// R1303 A: a committed carried seat's creator pair has no direct leg (R1260 A, R1284 1): it counts as stranded
    /// with the creator from the commit on, so the pass asks the reachability collection that proves the carrier's
    /// legs and the route step can choose a member route. Re-derived on every pass (a new pool or a consent change
    /// clears `stranded`): only with member admission on, only for a carried seat that holds a control (committed)
    /// and the pool's snapshot (seated), and never once a hand-over froze the room; a leg no longer wanted (the seat
    /// left, a hand-over) goes at once. Admission off: `carried` is empty and no creator leg is ever stranded, so
    /// nothing changes. Any other stranded pair keeps its own observation and its own collection (CollectionNeeded
    /// looks at every stranded pair).
    void StrandCarried(const std::set<MemberId>& seated) {
        std::set<MemberPair> want;
        if (options.member_admission && !frozen) {
            for (const auto& [seat, address] : carried) {
                const auto it = controls.find(seat);
                if (it != controls.end() && seated.contains(IdOf(it->second.info))) {
                    want.insert(Ordered(creator_id, IdOf(it->second.info)));
                }
            }
        }
        std::erase_if(stranded, [&](const MemberPair& p) {
            return (p.first == creator_id || p.second == creator_id) && !want.contains(p);
        });
        for (const auto& leg : want) {
            if (stranded.insert(leg).second) {
                collection_wanted = true; // as a new stranded observation
                wanted_by_resume = false;
                Trace("relay: a carried seat's creator pair is stranded (no direct leg)");
            } else if (!collection_wanted && RecollectionDue(leg)) {
                // As RelayObserved's resumed data (R828 item 6): the first collection may come before the carrier's
                // pair with the newcomer was proved; one more once the last is a steady window old and no grant
                // names either end. A creator leg never passes through RelayObserved, so it is asked here.
                collection_wanted = true;
                wanted_by_resume = true;
            }
        }
    }
#endif

#ifdef EDEN_P2P_MEMBER_ADMISSION
    /// A seated member whose room connection is carried (by a member or an outside volunteer).
    bool CarriedMember(const MemberId& id) const {
        const auto seat = SeatOf(id);
        return seat && carried.contains(*seat);
    }
#endif

    /// A member left: nothing proved of its pairs remains (ForgetObserved drops what was observed).
    void ForgetRelayMember(const MemberId& gone) {
        const auto involves = [&](const MemberPair& pair) { return pair.first == gone || pair.second == gone; };
        std::erase_if(fallen, involves);
        std::erase_if(stranded, involves);
        std::erase_if(proved, involves);
        std::erase_if(kept_on_hub, involves);
        std::erase_if(accept_asked, involves);
        reports_from.erase(gone);
        std::erase_if(released_by, [&](const auto& entry) {
            return involves(entry.first) || entry.second.first == gone;
        });
    }

    /// One EDMI 16 notice per admitted participant of a released grant, sealed and sent in control order; the receipt
    /// is freed after. The core seals nothing for a non-participant, the requester, a repeat or another scope, and
    /// spends nothing then, so offering every control is exact. Returns the members told.
    std::set<MemberId> NotifyRelease(CodeRoomHub& hub, eden_room_m3b_relay_release_receipt* receipt) {
        std::set<MemberId> told;
        std::uint8_t notice[EDEN_ROOM_M3B_RELAY_RELEASE];
        for (auto& [seat, member] : controls) {
            if (eden_room_m3b_relay_release_notice_seal(receipt, member.control, notice) != EDEN_DHT_OK) {
                continue;
            }
            told.insert(IdOf(member.info));
            if (Send(seat, notice, sizeof(notice))) {
                ++hub.relay_counts.release_notices;
            }
        }
        crypto_wipe(notice, sizeof(notice));
        eden_room_m3b_relay_release_receipt_stop(receipt);
        return told;
    }

    /// E-R6 (R816): frees `grant`'s pool slot by its exact serial in its issuing pool's scope and tells its
    /// participants. NO_RESULT means the slot is already free (a member's release, or a pool that dropped it with a
    /// consent change): nothing to tell then.
    void ReleaseGrant(CodeRoomHub& hub, const RelayGrant& grant, const char* why) {
#ifdef EDEN_P2P_CREATOR_LINKS
        DropCreatorEnd(grant, why); // no notice reaches the creator's own end: it ends here
#endif
        eden_room_m3b_relay_release_receipt* receipt = nullptr;
        if (eden_room_m3b_relay_release_with_notice(relay_pool, grant.room.data(), grant.term, grant.roster_generation,
                                                    grant.serial, &receipt) != EDEN_DHT_OK ||
            receipt == nullptr) {
            Trace(std::string{"relay grant already free: "} + why);
            return;
        }
        (void)NotifyRelease(hub, receipt);
        ++hub.relay_counts.released;
        Trace(std::string{"relay grant released: "} + why);
    }

#ifdef EDEN_P2P_ROOM_RETURN_DRAIN
    /// R1250 B: the route step returned a room route to direct (`now`: the same clock sample as the step). The core
    /// drains a qualified healthy return (its receipt seals EDMI 21: endpoints stop sending on it at once, the carrier
    /// forwards only that scope's remaining frames for a bounded drain, and the slot stays held until then), or
    /// releases it at once when its carrier leg failed (EDMI 16). The notices go out as for any release.
    void ReturnGrant(CodeRoomHub& hub, const RelayGrant& grant, std::uint64_t now) {
        eden_room_m3b_relay_release_receipt* receipt = nullptr;
        if (eden_room_m3b_relay_return_room_route(relay_pool, grant.room.data(), grant.term, grant.roster_generation,
                                                  grant.serial, now, &receipt) != EDEN_DHT_OK ||
            receipt == nullptr) {
            Trace("relay grant already free: room route: direct again");
#ifdef EDEN_P2P_CREATOR_LINKS
            DropCreatorEnd(grant, "already free");
#endif
            return;
        }
#ifdef EDEN_P2P_CREATOR_LINKS
        if (creator_pairs && CreatorEndpoint(grant)) {
            // R1250 A: the creator's own end gets no notice (one fewer): it applies the same receipt to its path
            // and drains as a member's would. A receipt that releases at once (the carrier leg failed) drains
            // nothing: the route is lost.
            const auto guest = OtherEnd(grant, creator_id);
            const bool drained =
                creator_pairs->ReturnOwnRoute(guest, [receipt](eden_room_m3b_relay_path* path) -> std::uint64_t {
                    std::uint64_t drain_until = 0;
                    return eden_room_m3b_relay_return_own(receipt, path, &drain_until) == EDEN_DHT_OK ? drain_until
                                                                                                    : 0;
                });
            if (!drained) {
                creator_pairs->DropOwnRoute(guest, "returned without drain");
            }
        }
#endif
        (void)NotifyRelease(hub, receipt);
        ++hub.relay_counts.released;
        Trace("relay grant released: room route: direct again");
    }
#endif

#ifdef EDEN_P2P_CREATOR_LINKS
    // --- R1250 A: routes with the creator as an endpoint -----------------------------------------------------------
    //
    // The route step treats the creator's pairs as any pair (its evidence below: its own direct legs and samples).
    // A detour of a creator pair is an ordinary room grant: its material goes to the guest endpoint and the carrier;
    // the creator opens its own end from the pool (relay_path_own) on its own pair session. A healthy return applies
    // the receipt to that end (return_own, ReturnGrant); a route the creator gives up is freed with release_own; any
    // other release ends its end here, as a notice would at a member.

    bool CreatorEndpoint(const RelayGrant& grant) const {
        return grant.endpoints.first == creator_id || grant.endpoints.second == creator_id;
    }

    static MemberId OtherEnd(const RelayGrant& grant, const MemberId& one) {
        return grant.endpoints.first == one ? grant.endpoints.second : grant.endpoints.first;
    }

    void DropCreatorEnd(const RelayGrant& grant, const char* why) {
        if (creator_pairs && grant.room_route && CreatorEndpoint(grant)) {
            creator_pairs->DropOwnRoute(OtherEnd(grant, creator_id), why);
        }
    }

    /// A new room grant naming the creator as an endpoint: its own end opens now. Refused (its pair is gone or not
    /// seated): the grant is freed at once, the carrier not barred.
    bool OpenCreatorEnd(CodeRoomHub& hub, RelayGrant& grant, std::uint64_t now) {
        const auto opened = creator_pairs->OpenOwnRoute(
            OtherEnd(grant, creator_id), [&](eden_room_m2_pair* pair) {
                return eden_room_m3b_relay_path_own(relay_pool, grant.slot, pair, now, &RoomAbi::OsEntropy, nullptr);
            });
        if (!opened) {
            ReleaseOwn(hub, grant, false, now, "creator end not opened");
            return false;
        }
        grant.told |= grant.endpoints.first == creator_id ? 1 : 2; // no material to itself
        Trace("room route: the creator's own end opened");
        return true;
    }

    void ReleaseOwn(CodeRoomHub& hub, const RelayGrant& grant, bool failed, std::uint64_t now, const char* why) {
        eden_room_m3b_relay_release_receipt* receipt = nullptr;
        if (eden_room_m3b_relay_release_own(relay_pool, grant.serial, failed ? 1 : 0, now, &receipt) !=
                EDEN_DHT_OK ||
            receipt == nullptr) {
            Trace(std::string{"relay grant already free: "} + why);
            return;
        }
        (void)NotifyRelease(hub, receipt);
        ++hub.relay_counts.released;
        Trace(std::string{"relay grant released by the creator: "} + why);
    }

    /// The routes the creator's engine gave up (never proved, stalled): each grant freed and its participants told.
    void ServiceCreatorReleases(CodeRoomHub& hub, std::uint64_t now) {
        if (!creator_pairs) {
            return;
        }
        for (const auto& [guest, failed] : creator_pairs->TakeOwnReleases()) {
            const auto ends = Ordered(creator_id, guest);
            const auto it = std::find_if(relay_grants.begin(), relay_grants.end(), [&](const RelayGrant& g) {
                return g.room_route && g.endpoints == ends;
            });
            if (it == relay_grants.end() || relay_pool == nullptr) {
                continue; // already freed by someone else
            }
            ReleaseOwn(hub, *it, failed, now, failed ? "room route failed" : "room route given up");
            relay_grants.erase(it);
        }
    }

    /// The creator's own pairs as evidence: their direct legs (proved) and live samples, the report a member's v2
    /// would carry, offered on the core's report pace. Without creator pairs nothing changes.
    void ObserveCreatorPairs(std::uint64_t now) {
        creator_direct.clear();
        if (!creator_pairs) {
            return;
        }
        for (const auto& id : creator_pairs->DirectOwnPairs()) {
            creator_direct.insert(id);
        }
        if (creator_row_offered_ms != 0 && now - creator_row_offered_ms < ChairRowIntervalMs) {
            return;
        }
        eden_room_m3b_relay_leg_sample legs[8]{};
        std::uint16_t ack_delay = EDEN_ROOM_M3B_ACK_DELAY_UNKNOWN;
        std::uint64_t sampled_at = 0;
        if (!creator_pairs->SampleOwnLegs(now, legs, ack_delay, sampled_at)) {
#if defined(EDEN_P2P_PLANNED_FIXTURES) && defined(EDEN_P2P_ROOM_ROUTING)
            route_trace_creator_row = "not offered: no live sample";
#endif
            return;
        }
        creator_row_offered_ms = now;
        const bool taken =
            eden_room_m3b_relay_observe_creator_pairs(relay_pool, legs, ack_delay, sampled_at, now) == EDEN_DHT_OK;
#if defined(EDEN_P2P_PLANNED_FIXTURES) && defined(EDEN_P2P_ROOM_ROUTING)
        route_trace_creator_row = std::string{taken ? "taken" : "refused"} + " sample_age_ms=" +
                                  std::to_string(now - sampled_at) + " ack_delay=" + std::to_string(ack_delay) + RowText(legs);
        if (taken) {
            route_trace_creator_row_ms = now;
        }
#endif
        if (taken != creator_row_taken) {
            creator_row_taken = taken;
            Trace(taken ? "creator pair samples taken" : "creator pair samples refused by the core");
        }
    }
#endif

    /// A member's EDMI 16 freed its exact grant: the other participants are told once, and the hub's record of that
    /// grant goes. Endpoint pairs never share a grant here (allocation skips any pair either of whose members a grant
    /// names), so the grant both of whose endpoints the release reached is the one; failing that, the only grant
    /// naming the requester. With neither, the record stays and its own release finds the slot already free.
    void OnRelayRelease(CodeRoomHub& hub, MemberControl& member, std::span<const std::uint8_t> frame) {
        auto& counts = hub.relay_counts;
        eden_room_m3b_relay_release_receipt* receipt = nullptr;
        if (relay_pool == nullptr || frame.size() != EDEN_ROOM_M3B_RELAY_RELEASE ||
            eden_room_m3b_relay_release_accept(relay_pool, member.control, frame.data(), clock(), &receipt) !=
                EDEN_DHT_OK ||
            receipt == nullptr) {
            ++counts.releases_refused; // wrong length, stale, repeated, or inside the core's release window
            Trace("relay release refused");
            return;
        }
        ++counts.releases_taken;
        const auto requester = IdOf(member.info);
        auto reached = NotifyRelease(hub, receipt);
        reached.insert(requester);
#ifdef EDEN_P2P_CREATOR_LINKS
        if (creator_pairs) {
            reached.insert(creator_id); // the creator's own end needs no notice (DropCreatorEnd below)
        }
#endif
        const auto names = [&](const RelayGrant& grant, const MemberId& id) {
            return grant.endpoints.first == id || grant.endpoints.second == id || grant.relay == id;
        };
        auto it = std::find_if(relay_grants.begin(), relay_grants.end(), [&](const RelayGrant& grant) {
            return names(grant, requester) && reached.contains(grant.endpoints.first) &&
                   reached.contains(grant.endpoints.second);
        });
        if (it == relay_grants.end() &&
            std::count_if(relay_grants.begin(), relay_grants.end(),
                          [&](const RelayGrant& grant) { return names(grant, requester); }) == 1) {
            it = std::find_if(relay_grants.begin(), relay_grants.end(),
                              [&](const RelayGrant& grant) { return names(grant, requester); });
        }
        if (it != relay_grants.end()) {
            if (!it->room_route && it->relay && *it->relay == requester) {
                released_by[it->endpoints] = {requester, reports_from[requester]};
            }
#ifdef EDEN_P2P_CREATOR_LINKS
            DropCreatorEnd(*it, "released by a member");
#endif
            relay_grants.erase(it);
        }
        Trace("relay release taken");
    }

    /// EDMI 12 (intent), 15 (route report) and 16 (release, E-R6) on a member's own control.
    void OnRelayControl(CodeRoomHub& hub, MemberControl& member, std::span<const std::uint8_t> frame) {
        auto& counts = hub.relay_counts;
        if (frame[5] == RelayIntentKind) {
            std::uint32_t changed = 0;
            if (relay_pool == nullptr || frame.size() != EDEN_ROOM_M3B_RELAY_INTENT ||
                eden_room_m3b_relay_pool_receive(relay_pool, member.control, frame.data(), &changed) != EDEN_DHT_OK) {
                ++counts.intents_refused;
                Trace("relay intent refused");
                return;
            }
            ++counts.intents;
            if (changed != 0) {
                // The pool flipped this member's row. It dropped every consent-scoped allocation of the old consent
                // (its snapshot fences their scopes), and no evidence or collection outlives the consent it was taken
                // under. It keeps its room grants (0.3.2: they are not consent-scoped), so their records stay here
                // too: forgotten, their slots would be held with no record to release them by until the next roster.
                const auto id = IdOf(member.info);
                if (!consenting.erase(id)) {
                    consenting.insert(id);
                }
                const auto dropped = std::erase_if(relay_grants, [](const RelayGrant& g) { return !g.room_route; });
                if (dropped != 0) {
                    Trace("relay consent changed; grants dropped=" + std::to_string(dropped));
                }
                consent_changed = true;
                routing_only_snapshot = false; // an intent changed: every seat is told, as before 0.3.2
                consent_told.clear();
#ifdef EDEN_P2P_CREATOR_LINKS
                creator_consent_told = false;
#endif
                stranded.clear(); // observed again under the new consent
                proved.clear();
                kept_on_hub.clear();
                StopAsking();
                collection_wanted = false;
                wanted_by_resume = false;
            }
            return;
        }
        if (frame[5] == EDEN_ROOM_M3B_ROUTE_REPORT_KIND) {
#ifdef EDEN_P2P_ROOM_ROUTING
            // 0.3.2: a capable member's report v2 (live leg timing); a v1 row from an older member as before.
            if (relay_pool != nullptr && frame.size() == EDEN_ROOM_M3B_ROUTE_REPORT_V2) {
                if (eden_room_m3b_relay_report_v2_accept(relay_pool, member.control, frame.data(), frame.size(),
                                                         clock()) == EDEN_DHT_OK) {
                    ++counts.reports;
                    ++reports_from[IdOf(member.info)];
#if defined(EDEN_P2P_PLANNED_FIXTURES) && defined(EDEN_P2P_ROOM_ROUTING)
                    ++route_trace_reports[IdOf(member.info)]; // test builds: per member, for the route trace
#endif
                } else {
                    ++counts.reports_refused;
#if defined(EDEN_P2P_PLANNED_FIXTURES) && defined(EDEN_P2P_ROOM_ROUTING)
                    ++route_trace_refused[IdOf(member.info)];
#endif
                }
                return;
            }
#endif
            if (relay_pool != nullptr && frame.size() == EDEN_ROOM_M3B_ROUTE_REPORT &&
                eden_room_m3b_relay_report_accept(relay_pool, member.control, frame.data(), clock()) == EDEN_DHT_OK) {
                ++counts.reports;
                ++reports_from[IdOf(member.info)];
            } else {
                ++counts.reports_refused; // wrong length, early (the core keeps the latest for its slot), or stale
            }
            return;
        }
        if (frame[5] == EDEN_ROOM_M3B_RELAY_RELEASE_KIND) {
            OnRelayRelease(hub, member, frame);
        }
    }

    /// A member's EDAE 10 for the open collection (EDMI 7). The core checks the kind before it spends the control's
    /// sequence, so any other authority message is left whole for the hand-over's handlers. A filed report adds the
    /// core's mutual direct edges to the proved legs, less those that fell back since the collection opened.
    bool OnRelayReach(CodeRoomHub& hub, MemberControl& member, std::span<const std::uint8_t> frame) {
        if (frozen || !relay_asking ||
            eden_room_m3b_collection_accept(relay_asking->reports, member.control, frame.data(), frame.size()) !=
                EDEN_DHT_OK) {
            return false;
        }
        ++hub.relay_counts.reached;
        // Every roster place but the coordinator's is eligible (a candidate mask; it does not filter rows).
        const auto members = RelayMembers();
        std::uint8_t eligible = 0;
        for (std::size_t i = 0; i < members.size() && i < 8; ++i) {
            if (members[i] && *members[i] != creator_id) {
                eligible = static_cast<std::uint8_t>(eligible | (1u << i));
            }
        }
        std::uint8_t graph[8]{};
        if (eden_room_m3b_collection_graph(relay_asking->reports, eligible, graph) != EDEN_DHT_OK) {
            return true;
        }
        for (std::size_t i = 0; i < members.size() && i < 8; ++i) {
            for (std::size_t j = i + 1; j < members.size() && j < 8; ++j) {
                if (!members[i] || !members[j] || (graph[i] >> j & 1u) == 0 || (graph[j] >> i & 1u) == 0) {
                    continue;
                }
                const auto leg = Ordered(*members[i], *members[j]);
                if (!relay_asking->invalidated.contains(leg)) {
                    proved.insert(leg);
                }
            }
        }
        return true;
    }

    /// A fresh frame of an introduced pair that the room carried between two seated members (R812 i).
    void RelayObserved(CodeRoomHub& hub, const MemberPair& key, std::uint8_t kind) {
        if (kind == PairFallback) {
            // The pair's own leg is no longer proved, and the open collection may not bring it back.
            fallen.insert(key);
            proved.erase(key);
            if (relay_asking) {
                relay_asking->invalidated.insert(key);
            }
        } else if (kind == PairAccept) {
            fallen.erase(key);
            stranded.erase(key);
            kept_on_hub.erase(key);
#ifdef EDEN_P2P_MEMBER_ADMISSION
            // Ruling 1342 3: a carried seat's pair went direct (first that with its carrier, the one member it can
            // reach): the legs a member route needs can be proved now, so while the seat's creator pair still waits
            // for its route, the collection opens at once instead of after the steady window. Steady rooms keep
            // theirs: this asks only for a carried seat without a grant, once for each of its pairs (accept_asked).
            for (const auto& end : {key.first, key.second}) {
                const auto creator_leg = Ordered(creator_id, end);
                if (CarriedMember(end) && stranded.contains(creator_leg) &&
                    std::none_of(relay_grants.begin(), relay_grants.end(),
                                 [&](const RelayGrant& g) { return g.endpoints == creator_leg; }) &&
                    accept_asked.insert(key).second) {
                    collection_wanted = true;
                    wanted_by_resume = false;
                    Trace("relay: a carried seat's pair is direct; collection wanted");
                    break;
                }
            }
#endif
        } else if (kind == PairData && fallen.contains(key)) {
            if (stranded.insert(key).second) {
                collection_wanted = true; // a new observation of a pair without a direct path asks for a collection
                wanted_by_resume = false;
                ++hub.relay_counts.stranded;
                Trace("relay: a fallen pair's game data is on the hub");
            } else if (!collection_wanted && RecollectionDue(key)) {
                collection_wanted = true; // its traffic resumed: candidate legs may show fresh evidence (R828 item 6)
                wanted_by_resume = true;
            }
        }
    }

    /// R828 item 6 (R832, as SSC 614e9ae): fresh hub data of a pair already stranded asks for one more collection
    /// when no grant names either member and this pool's last collection is at least the steady window old.
    bool RecollectionDue(const MemberPair& ends) const {
        if (!collection_opened_ms || std::any_of(relay_grants.begin(), relay_grants.end(), [&](const RelayGrant& g) {
                return g.endpoints.first == ends.first || g.endpoints.first == ends.second ||
                       g.endpoints.second == ends.first || g.endpoints.second == ends.second;
            })) {
            return false;
        }
#ifdef EDEN_P2P_PLANNED_FIXTURES
        if (options.allow_loopback && options.test_relay_collection_aged && options.test_relay_collection_aged()) {
            return true;
        }
#endif
        const auto& timing = RoomAbi::PairTiming();
        const auto now = clock();
        return timing && now >= *collection_opened_ms && now - *collection_opened_ms >= timing->steady_window_ms;
    }

    /// 0.3.2: whether this member's control negotiated in-room routing (capability bit 2). False without a seat.
    bool RoutingCapable(const MemberId& id) const {
#ifdef EDEN_P2P_ROOM_ROUTING
        const auto seat = SeatOf(id);
        const auto it = seat ? controls.find(*seat) : controls.end();
        return it != controls.end() && eden_room_m3b_relay_control_capable(it->second.control) != 0;
#else
        (void)id;
        return false;
#endif
    }

#ifdef EDEN_P2P_ROOM_ROUTING
    /// Ruling 1342 1: a pair the room-route step serves (both ends and at least one more member negotiated in-room
    /// routing, as the step reads them) gets its route from that step only, whatever a member's volunteering switch
    /// says. The consent path stays for a pair with an older member and for outside volunteers.
    bool RouteStepPair(const eden_room_m3b_route_evidence& evidence, const MemberPair& ends) const {
        if (std::popcount(static_cast<unsigned>(evidence.capable)) < 3) {
            return false;
        }
        const auto members = RelayMembers();
        const auto capable = [&](const MemberId& id) {
            for (std::size_t i = 0; i < members.size() && i < 8; ++i) {
                if (members[i] && *members[i] == id) {
                    return (evidence.capable >> i & 1u) != 0;
                }
            }
            return false;
        };
        return capable(ends.first) && capable(ends.second);
    }
#endif

    /// Whether some stranded pair of `seated` members has a candidate, another of `seated`: a consenting one, or
    /// (0.3.2: connectivity fallback inside the room is automatic) a routing-capable one when both endpoints are
    /// routing-capable too, which is three capable members. A pair with an older member needs a volunteer, as before.
    bool CollectionNeeded(const std::set<MemberId>& seated) const {
        for (const auto& ends : stranded) {
            // R1303 A: a stranded leg with the creator is only ever a live carried seat's creator pair (StrandCarried,
            // member admission on); the creator is then an end without a seat. Every other leg as before.
            const bool creator_leg = ends.first == creator_id || ends.second == creator_id;
            const auto end_seated = [&](const MemberId& id) {
                return seated.contains(id) || (creator_leg && id == creator_id);
            };
            const auto end_capable = [&](const MemberId& id) { return creator_leg && id == creator_id ? true : RoutingCapable(id); };
            if (proved.contains(ends) || !end_seated(ends.first) || !end_seated(ends.second)) {
                continue;
            }
            const bool capable_pair = end_capable(ends.first) && end_capable(ends.second);
            for (const auto& relay : seated) {
                if (relay != ends.first && relay != ends.second &&
                    (consenting.contains(relay) || (capable_pair && RoutingCapable(relay)))) {
                    return true;
                }
            }
        }
        return false;
    }

    /// The pass's collection (R814, R820): after a new stranded observation, a new one with a fresh nonce replaces
    /// the open one, but only when a stranded pair of seated members has a consenting candidate. A demand whose seats
    /// do not hold the snapshot yet is kept while the pool's roster could still meet it. Then the open collection
    /// to each seated member not yet asked, once.
    void ServiceCollection(CodeRoomHub& hub, const std::set<MemberId>& seated, std::uint64_t now) {
        auto& counts = hub.relay_counts;
        if (collection_wanted) {
            bool hold = false;
#ifdef EDEN_P2P_PLANNED_FIXTURES
            hold = options.allow_loopback && options.test_hold_relay_collection && options.test_hold_relay_collection();
#endif
            std::array<std::uint8_t, EDEN_ROOM_M3B_COLLECTION_LEN> context{};
            eden_room_m3b_reports* reports = nullptr;
            if (!CollectionNeeded(seated)) {
                std::set<MemberId> listed;
                for (const auto& member : RelayMembers()) {
                    if (member && *member != creator_id) {
                        listed.insert(*member);
                    }
                }
                collection_wanted = CollectionNeeded(listed);
                wanted_by_resume = wanted_by_resume && collection_wanted;
            } else if (!hold && OsRandomBytes(context.data() + 32, 16)) {
                // EDAE 9 context: room, term (BE64), roster generation (BE64), nonce.
                std::copy(relay_room.begin(), relay_room.end(), context.begin());
                for (int i = 0; i < 8; ++i) {
                    context[16 + i] = static_cast<std::uint8_t>(relay_term >> (56 - 8 * i));
                    context[24 + i] = static_cast<std::uint8_t>(relay_generation >> (56 - 8 * i));
                }
                if (eden_room_m3b_collection_start(context.data(), &relay_roster, &reports) == EDEN_DHT_OK) {
                    StopAsking();
                    relay_asking.emplace();
                    relay_asking->reports = reports;
                    relay_asking->context = context;
                    collection_wanted = false;
                    collection_opened_ms = now;
                    ++counts.collections;
                    if (wanted_by_resume) {
                        ++counts.recollections;
                    }
                    Trace(wanted_by_resume ? "relay collection opened (traffic resumed)" : "relay collection opened");
                    wanted_by_resume = false;
                }
            }
        }
        if (!relay_asking) {
            return;
        }
        for (const auto& [seat, member] : controls) {
            if (!seated.contains(IdOf(member.info)) || relay_asking->asked.contains(seat)) {
                continue;
            }
#ifdef EDEN_P2P_ROOM_ROUTING
            // 0.3.2: while nobody volunteers, the collection is for the room's own routing and asks its
            // routing-capable members only; an older member is asked as before, once somebody volunteers.
            if (consenting.empty() && !RoutingCapable(IdOf(member.info))) {
                continue;
            }
#endif
            std::uint8_t message[EDEN_ROOM_M3_AUTHORITY_MAX]{};
            std::uint8_t frame[EDEN_ROOM_M3_AUTHORITY_MAX + 32]{};
            std::size_t length = 0;
            std::size_t sealed = 0;
            if (eden_room_m3_authority_encode(EDEN_ROOM_M3B_REACHABILITY_COLLECTION, relay_asking->context.data(),
                                              relay_asking->context.size(), message, &length) != EDEN_DHT_OK ||
                eden_room_m3_control_seal(member.control, message, length, frame, &sealed) != EDEN_DHT_OK) {
                continue; // not sealed now: asked on a later pass
            }
            // Spent, sent or not: a member whose control frame is not queued is retired by Send.
            relay_asking->asked.insert(seat);
            ++counts.asked;
            (void)Send(seat, frame, sealed);
        }
    }

#ifdef EDEN_P2P_ROOM_ROUTING
    /// 0.3.2 (R1224): the evidence the core's route step reads, in the pool's roster order: which members negotiated
    /// routing (capability bit 2) and hold a seat, and per row the mutual legs proved, the stranded pairs and the
    /// pairs already on a grant. The costs (RTT, jitter, loss) are the core's, from the members' reports v2.
    eden_room_m3b_route_evidence RouteEvidence(const std::set<MemberId>& seated) const {
        eden_room_m3b_route_evidence evidence{};
        evidence.roster_generation = relay_generation;
        const auto members = RelayMembers();
        const auto bit = [&](std::uint8_t (&rows)[8], std::size_t i, std::size_t j) {
            rows[i] = static_cast<std::uint8_t>(rows[i] | (1u << j));
            rows[j] = static_cast<std::uint8_t>(rows[j] | (1u << i));
        };
        bool creator_capable = CreatorRoutes();
#ifdef EDEN_P2P_CREATOR_LINKS
        // R1250 A: with pairs of its own the creator is an endpoint for the route step whether or not it may carry
        // for others. The test option that keeps it out as an intermediary only withholds its carrier row
        // (ObserveChairLegs); without the bit here the step never looked at a creator pair in such a room.
        creator_capable = creator_capable ||
                          (creator_pairs != nullptr && !(options.allow_loopback && options.test_without_room_routing));
#endif
        for (std::size_t i = 0; i < members.size() && i < 8; ++i) {
            if (members[i] && *members[i] == creator_id && creator_capable) {
                // R1234: the creator is a candidate when it negotiated routing too (its legs: ObserveChairLegs).
                evidence.capable = static_cast<std::uint8_t>(evidence.capable | (1u << i));
                continue;
            }
            if (!members[i] || !seated.contains(*members[i])) {
                continue;
            }
            const auto seat = SeatOf(*members[i]);
            if (seat && eden_room_m3b_relay_control_capable(controls.at(*seat).control) != 0) {
                evidence.capable = static_cast<std::uint8_t>(evidence.capable | (1u << i));
            }
        }
        for (std::size_t i = 0; i < members.size() && i < 8; ++i) {
            for (std::size_t j = i + 1; j < members.size() && j < 8; ++j) {
                if (!members[i] || !members[j]) {
                    continue;
                }
                const auto leg = Ordered(*members[i], *members[j]);
                // The core refuses the whole evidence (and with it every route step of the pass) when a pair is both
                // stranded and proved, or both stranded and forwarding (eden_room_v3.h, RelayRouteEvidence::valid). A
                // stranded pair stays in `stranded` here while its grant carries it, and a collection can prove it
                // again before its return: a pair on a grant is forwarding, not on the hub; a pair still on the hub
                // is not a proved leg.
                const bool granted = std::any_of(relay_grants.begin(), relay_grants.end(),
                                                 [&](const RelayGrant& g) { return g.endpoints == leg; });
                bool own_direct = false;
#ifdef EDEN_P2P_CREATOR_LINKS
                // R1250 A: a creator pair's leg is proved by the creator's own engine (no collection asks it).
                own_direct = (*members[i] == creator_id && creator_direct.contains(*members[j])) ||
                             (*members[j] == creator_id && creator_direct.contains(*members[i]));
#endif
                if (stranded.contains(leg) && !granted) {
                    bit(evidence.stranded, i, j);
                } else if (proved.contains(leg) || own_direct) {
                    bit(evidence.proved, i, j);
                }
                if (granted) {
                    bit(evidence.forwarding, i, j);
                }
            }
        }
        return evidence;
    }

    /// The core's route step, once per pass, until it has nothing more to say (bounded by the pairs of a room of
    /// eight). A detour request is revalidated and allocated by the core and becomes a grant here, distributed below
    /// like any other; RETURN_DIRECT releases the pair's room route with notices. No number of ours: margin,
    /// hysteresis and limits are the core's named constants (R1224 change 5).
    /// The creator's legs (R1234): its own ENet reading of each member's room connection, given to the core as the
    /// chair's local report row (receive ACK adjustment 0; spare = ChairSpare). No report to itself, no probe; the core
    /// still needs both endpoints' own direct reports to choose the chair. A row the core refuses leaves the creator
    /// without a row and so never a candidate: traced once on the change, never per pass.
    void ObserveChairLegs(std::uint64_t now) {
        if (!CreatorRoutes()) {
            return; // not a candidate: no local row
        }
        eden_room_m3b_relay_leg_sample legs[8]{};
        const auto members = RelayMembers();
        bool any = false;
        const auto clamp = [](std::uint32_t v) { return static_cast<std::uint16_t>(std::min<std::uint32_t>(v, 0xFFFE)); };
        for (std::size_t i = 0; i < members.size() && i < 8; ++i) {
            if (!members[i] || *members[i] == creator_id) {
                continue;
            }
            const auto seat = SeatOf(*members[i]);
            const auto reading = seat ? link->SeatLink(*seat) : std::nullopt;
            if (!reading) {
                continue; // no reading: the place stays zero ("no sample")
            }
            legs[i].srtt_ms = clamp(reading->rtt_ms);
            legs[i].rttvar_ms = clamp(reading->rtt_variance_ms);
            legs[i].loss_basis_points = clamp(std::min<std::uint32_t>(reading->loss_basis_points, 10000));
            any = true;
        }
        // One row per the core's report interval, as a member reports: the core holds a row offered sooner as pending
        // and answers it like a refusal (store_route_row), so only a row offered on this pace tells a real refusal.
        if (any && (chair_row_offered_ms == 0 || now - chair_row_offered_ms >= ChairRowIntervalMs)) {
            chair_row_offered_ms = now;
            const bool taken =
                eden_room_m3b_relay_observe_local(relay_pool, legs, ChairSpare, 0, now, now) == EDEN_DHT_OK;
#if defined(EDEN_P2P_PLANNED_FIXTURES) && defined(EDEN_P2P_ROOM_ROUTING)
            route_trace_chair_row = std::string{taken ? "taken" : "refused"} + RowText(legs);
            if (taken) {
                route_trace_chair_row_ms = now;
            }
#endif
            if (taken != chair_row_taken) {
                chair_row_taken = taken;
                Trace(taken ? "chair row taken" : "chair row refused by the core: the creator is no candidate");
            }
        }
    }

#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
    /// A carried pair STREAM copy (RelayAdmit): the core authorizes it only for the two endpoints of the current
    /// chair allocation with both controls admitted and live, and charges the creator's forwarding allowance; it
    /// never opens the pair ciphertext. Refused copies are dropped (a stream datagram the game may lose).
    struct ChairSubmit {
        CodeRoomLink* link = nullptr;
        std::uint64_t seat = 0;
        const std::array<std::uint8_t, 16>* from_word = nullptr;
        bool sent = false;
    };

    static std::uint32_t ChairSubmitTo(void* context, const std::uint8_t* bytes, std::size_t size) {
        auto* to = static_cast<ChairSubmit*>(context);
        to->sent = to->link != nullptr &&
                   to->link->SendCarried(to->seat, *to->from_word, std::span<const std::uint8_t>{bytes, size});
        return to->sent ? 1 : 0;
    }

    void ChairStreamAdmit(CodeRoomHub& hub, std::uint64_t from_seat, std::uint64_t to_seat,
                          const std::array<std::uint8_t, 16>& from_word, std::span<const std::uint8_t> frame) {
        const auto from = controls.find(from_seat);
        const auto to = controls.find(to_seat);
        if (relay_pool == nullptr || link == nullptr || from == controls.end() || to == controls.end()) {
            ++hub.relay_counts.chair_refused;
            return;
        }
        ChairSubmit submit{link, to_seat, &from_word};
        if (eden_room_m3b_chair_stream_forward(relay_pool, from->second.control, to->second.control, frame.data(),
                                               frame.size(), clock(), &ChairSubmitTo, &submit) != EDEN_DHT_OK ||
            !submit.sent) {
            ++hub.relay_counts.chair_refused;
            return;
        }
        ++hub.relay_counts.chair_forwarded;
    }
#endif

    /// Whether the creator offers in-room routing (its own room handle enabled it, room_v3.cpp).
    bool CreatorRoutes() const {
        return !(options.allow_loopback &&
                 (options.test_without_room_routing || options.test_creator_not_intermediary));
    }

    void ServiceRoomRoutes(CodeRoomHub& hub, const std::set<MemberId>& seated, std::uint64_t now) {
        auto& counts = hub.relay_counts;
        ObserveChairLegs(now);
#ifdef EDEN_P2P_CREATOR_LINKS
        ObserveCreatorPairs(now);
#endif
        const auto id_of = [](const std::uint8_t (&raw)[16]) {
            MemberId id{};
            std::copy(std::begin(raw), std::end(raw), id.begin());
            return id;
        };
        for (int step = 0; step < 28; ++step) {
            const auto evidence = RouteEvidence(seated);
            if (std::popcount(static_cast<unsigned>(evidence.capable)) < 3) {
#if defined(EDEN_P2P_PLANNED_FIXTURES) && defined(EDEN_P2P_ROOM_ROUTING)
                TraceRouteStep(evidence, seated, nullptr, now, "fewer than three capable members");
#endif
                return; // a route needs two capable endpoints and a capable intermediary: today's rules only
            }
            eden_room_m3b_route_decision decision{};
#ifdef EDEN_P2P_MEMBER_ADMISSION
            // 0.3.2: the admission-aware step: a carried seat's creator pair has no direct leg and may take a member
            // route on connectivity (the handle supplies the live carried seats); every other pair as before. A room
            // that does not offer member admission keeps the 0.3.1 step and allocation, which ask the handle nothing.
            // R1311 B: the worker time is read at the call, never the pass's stored `now`. The handle answers this
            // step with its live carried seats, and an outside seat's tunnel endpoint treats a time earlier than the
            // last one it saw (this pass's tick, a seal or renewal at clock()) as a clock restart and revokes itself
            // for good (core admission_tunnel.rs Lifetime::live): the creator then closes that route and the
            // volunteer carries nothing more. The pool keeps the pass's time.
            const std::uint64_t pool_now = now;
            const auto worker_now = [this] { return clock(); };
            const auto stepped =
                options.member_admission
                    ? eden_room_m3b_admission_route_step(handle, relay_pool, &evidence, worker_now(), pool_now, &decision)
                    : eden_room_m3b_relay_route_step(relay_pool, &evidence, now, &decision);
#else
            // FFI-CHANGES-paths.md row 6 (batch 2, open): a stranded mark steps the route at once, outside this cadence.
            const auto stepped = eden_room_m3b_relay_route_step(relay_pool, &evidence, now, &decision);
#endif
            if (stepped != EDEN_DHT_OK) {
#if defined(EDEN_P2P_PLANNED_FIXTURES) && defined(EDEN_P2P_ROOM_ROUTING)
                TraceRouteStep(evidence, seated, nullptr, now, nullptr);
#endif
                return;
            }
#if defined(EDEN_P2P_PLANNED_FIXTURES) && defined(EDEN_P2P_ROOM_ROUTING)
            TraceRouteStep(evidence, seated, &decision, now, nullptr);
#endif
            const auto ends = Ordered(id_of(decision.endpoints[0]), id_of(decision.endpoints[1]));
            if (decision.action == EDEN_ROOM_M3B_ROUTE_REQUEST_DETOUR) {
                eden_room_m3b_relay_choice choice{};
#ifdef EDEN_P2P_MEMBER_ADMISSION
                const auto allocated =
                    options.member_admission
                        ? eden_room_m3b_admission_allocate_route(handle, relay_pool, &evidence, &decision, worker_now(),
                                                                 pool_now, &RoomAbi::OsEntropy, nullptr, &choice)
                        : eden_room_m3b_relay_allocate_room_route(relay_pool, &evidence, &decision, now,
                                                                  &RoomAbi::OsEntropy, nullptr, &choice);
#else
                const auto allocated = eden_room_m3b_relay_allocate_room_route(relay_pool, &evidence, &decision, now,
                                                                               &RoomAbi::OsEntropy, nullptr, &choice);
#endif
                if (allocated != EDEN_DHT_OK) {
                    Trace("room route: request not allocated");
                    return; // the core revalidated and declined: no second ask in this pass
                }
                RelayGrant grant;
                grant.slot = static_cast<std::uint8_t>(choice.slot);
                grant.serial = choice.serial;
                grant.room = relay_room;
                grant.term = relay_term;
                grant.roster_generation = relay_generation;
                grant.endpoints = ends;
                grant.candidates = {id_of(decision.relay)};
                grant.room_route = true;
                if (id_of(decision.relay) == creator_id) {
                    // R1234: the creator as intermediary. The same sealed grant goes to both endpoints only; the
                    // creator installs no forwarder and no relay path, and carries the pair's STREAM copies over the
                    // admitted room connection (RelayAdmit, ChairStreamAdmit).
                    grant.relay = creator_id;
                    grant.told |= RelayBit;
                }
#ifdef EDEN_P2P_CREATOR_LINKS
                if (creator_pairs && CreatorEndpoint(grant) && !OpenCreatorEnd(hub, grant, now)) {
                    return; // freed at once: no second ask in this pass
                }
#endif
                relay_grants.push_back(std::move(grant));
                ++counts.allocations;
                Trace(std::string{"room route: detour allocated"} +
                      (id_of(decision.relay) == creator_id ? " (chair)" : ""));
            } else if (decision.action == EDEN_ROOM_M3B_ROUTE_RETURN_DIRECT) {
                const auto it = std::find_if(relay_grants.begin(), relay_grants.end(), [&](const RelayGrant& g) {
                    return g.room_route && g.endpoints == ends;
                });
                if (it != relay_grants.end()) {
#ifdef EDEN_P2P_ROOM_RETURN_DRAIN
                    ReturnGrant(hub, *it, now); // R1250 B: a healthy return drains (EDMI 21)
#else
                    ReleaseGrant(hub, *it, "room route: direct again");
#endif
                    relay_grants.erase(it);
                }
            } else {
                return; // nothing to do
            }
        }
    }
#endif

    /// One pass, after the room's own work: the consent snapshot, the collection, the grants' evidence, selection
    /// and distribution. Only seats that hold the current snapshot take part.
    void ServiceRelay(CodeRoomHub& hub, std::uint64_t now) {
#ifdef EDEN_P2P_ROOM_ROUTING
        // 0.3.2: the seats whose control agreed in-room routing (handshake bit 2 offered by both ends), now.
        hub.relay_counts.routing_capable.store(static_cast<std::uint64_t>(
            std::count_if(controls.begin(), controls.end(), [](const auto& entry) {
                return entry.second.control != nullptr &&
                       eden_room_m3b_relay_control_capable(entry.second.control) != 0;
            })));
#endif
        if (relay_pool == nullptr || link == nullptr || frozen) {
            return;
        }
        auto& counts = hub.relay_counts;
        bool hold_consent = false;
#ifdef EDEN_P2P_PLANNED_FIXTURES
        hold_consent = options.allow_loopback && options.test_hold_relay_consent && options.test_hold_relay_consent();
#endif
        if (consent_changed && !hold_consent) {
            std::uint8_t frame[EDEN_ROOM_M3B_RELAY_CONSENT];
            for (const auto& [seat, member] : controls) {
#ifdef EDEN_P2P_ROOM_ROUTING
                if (routing_only_snapshot && eden_room_m3b_relay_control_capable(member.control) == 0) {
                    continue; // nobody stated an intent: only routing-capable members need it; an older one sees
                              // nothing new (it is told once an intent changes, as before)
                }
#endif
                if (consent_told.contains(seat) ||
                    eden_room_m3b_relay_seal_consent(relay_pool, member.control, frame) != EDEN_DHT_OK) {
                    continue; // a control not on this pool's roster yet is told on a later pass
                }
                consent_told.insert(seat);
                if (Send(seat, frame, sizeof(frame))) {
                    ++counts.consents_sent;
                }
            }
#ifdef EDEN_P2P_CREATOR_LINKS
            // R1250 A (Ruling 1254 a): the creator's engine holds the same snapshot as an owned object from the pool,
            // refreshed with each one the pool seals; it has no control to open a sealed one on.
            if (creator_pairs && !creator_consent_told) {
                creator_consent_told = true;
                creator_pairs->SetOwnConsent(eden_room_m3b_relay_pool_consent(relay_pool));
            }
#endif
        }
        std::set<MemberId> seated;
        for (const auto seat : consent_told) {
            if (const auto it = controls.find(seat); it != controls.end()) {
                seated.insert(IdOf(it->second.info));
            }
        }
#ifdef EDEN_P2P_MEMBER_ADMISSION
        StrandCarried(seated);
#endif
        ServiceCollection(hub, seated, now);
        const auto qualified = [&](const MemberPair& ends, const MemberId& relay) {
            return seated.contains(relay) && consenting.contains(relay) && proved.contains(Ordered(ends.first, relay)) &&
                   proved.contains(Ordered(ends.second, relay));
        };
        // E-R6: an unused grant never holds a pool slot. One whose evidence lapsed (a party left its seat or consent,
        // or a leg is no longer proved), or whose pair is no longer stranded (it is direct again, or it ended), is
        // released here with its notices, before any allocation below, so the notices precede replacement material on
        // every control (R816) and both endpoints are free for it at once. A grant never proved before the path's own
        // proof window is released only through these two lapses (no Eden figure; the core does not expose that
        // deadline at this pin).
        std::erase_if(relay_grants, [&](const RelayGrant& grant) {
            bool holds = seated.contains(grant.endpoints.first) && seated.contains(grant.endpoints.second);
#ifdef EDEN_P2P_CREATOR_LINKS
            if (grant.room_route && creator_pairs && CreatorEndpoint(grant)) {
                // R1250 A: the creator is always seated; its pair holds while the guest's seat does.
                holds = seated.contains(OtherEnd(grant, creator_id));
            }
#endif
            if (grant.room_route) {
                // The route step owns its evidence (legs, loss, cost) and returns the pair itself; here only a party
                // that left its seat ends it at once (a lost route is never delayed, R1224 change 3).
                if (!holds || (grant.relay && !seated.contains(*grant.relay) && *grant.relay != creator_id)) {
                    ++counts.release_due;
                    ReleaseGrant(hub, grant, "room route party left");
                    return true;
                }
                return false;
            }
            if (holds && grant.relay) {
                holds = qualified(grant.endpoints, *grant.relay);
            } else if (holds) {
                // Before its grant is sealed the relay is one of the candidates: all must still hold.
                holds = std::all_of(grant.candidates.begin(), grant.candidates.end(),
                                    [&](const MemberId& relay) { return qualified(grant.endpoints, relay); });
            }
            if (!holds) {
                ++counts.release_due;
                ReleaseGrant(hub, grant, "evidence lapsed");
                return true;
            }
            if (!stranded.contains(grant.endpoints)) {
                ReleaseGrant(hub, grant, "pair no longer stranded");
                return true;
            }
            return false;
        });
        counts.proved = proved.size();
        // An all-Off room grants nothing by consent (the stranded loop below); 0.3.2 room routes need no consent.
        static const std::set<MemberPair> no_pairs;
        const auto& consent_stranded = consenting.empty() ? no_pairs : stranded;
#ifdef EDEN_P2P_ROOM_ROUTING
        const auto room_evidence = RouteEvidence(seated);
#endif
        for (const auto& ends : consent_stranded) {
            if (proved.contains(ends) || !seated.contains(ends.first) || !seated.contains(ends.second)) {
                continue;
            }
#ifdef EDEN_P2P_ROOM_ROUTING
            if (RouteStepPair(room_evidence, ends)) {
                continue; // Ruling 1342 1: a pair of the room takes its route from the room-route step only
            }
#endif
            // Both endpoints stay occupied until release notices precede replacement material (R816).
            if (std::any_of(relay_grants.begin(), relay_grants.end(), [&](const RelayGrant& grant) {
                    return grant.endpoints.first == ends.first || grant.endpoints.first == ends.second ||
                           grant.endpoints.second == ends.first || grant.endpoints.second == ends.second;
                })) {
                continue;
            }
            std::vector<eden_room_m3b_relay_option> ranked;
            std::vector<MemberId> candidates;
            for (const auto& [seat, member] : controls) {
                const auto id = IdOf(member.info);
                if (id == ends.first || id == ends.second || ranked.size() == 8 || !qualified(ends, id)) {
                    continue;
                }
                if (const auto released = released_by.find(ends);
                    released != released_by.end() && released->second.first == id &&
                    released->second.second == reports_from[id]) {
                    continue; // it released this pair's grant and has not reported since
                }
                // Only the relay's ID counts: the core ranks by its admitted reports, not by these fields.
                eden_room_m3b_relay_option option{};
                std::copy(id.begin(), id.end(), option.relay);
                ranked.push_back(option);
                candidates.push_back(id);
            }
            std::uint8_t endpoints[2][16];
            std::copy(ends.first.begin(), ends.first.end(), endpoints[0]);
            std::copy(ends.second.begin(), ends.second.end(), endpoints[1]);
            eden_room_m3b_relay_choice choice{};
#ifdef EDEN_P2P_ROOM_RELAY_STREAM
            // R1006 B9 / R1007 4: the room's own ENet round trips to the two endpoints (0: no sample), so the core
            // refuses a candidate whose legs are more than one game frame one way slower than the hub.
            eden_room_m3b_relay_hub_rtt hub_rtt{};
            for (std::size_t i = 0; i < 2; ++i) {
                const auto& end = i == 0 ? ends.first : ends.second;
                const auto seat = SeatOf(end);
                const auto rtt = seat ? link->SeatRoundTrip(*seat) : 0u;
                hub_rtt.hub_rtt_ms[i] = static_cast<std::uint16_t>(std::min<std::uint32_t>(rtt, 0xFFFF));
            }
            const auto allocated =
                !ranked.empty() &&
                eden_room_m3b_relay_allocate_reported_with_hub_rtt(relay_pool, endpoints, ranked.data(), ranked.size(),
                                                                   nullptr, now, &RoomAbi::OsEntropy, nullptr,
                                                                   &hub_rtt, &choice) == EDEN_DHT_OK;
            if (!ranked.empty() && hub_rtt.rejected_sum_ms != 0) {
                // A refused candidate is no error (R1007 4): the sums only, never an ID or address.
                Trace("relay: candidate refused by round trip hub_sum_ms=" +
                      std::to_string(hub_rtt.hub_rtt_ms[0] + hub_rtt.hub_rtt_ms[1]) +
                      " lowest_refused_sum_ms=" + std::to_string(hub_rtt.rejected_sum_ms) +
                      " selected_sum_ms=" + std::to_string(hub_rtt.selected_sum_ms));
            }
            if (!allocated) {
#else
            if (ranked.empty() ||
                eden_room_m3b_relay_allocate_reported(relay_pool, endpoints, ranked.data(), ranked.size(), nullptr,
                                                      now, &RoomAbi::OsEntropy, nullptr, &choice) != EDEN_DHT_OK) {
#endif
                if (kept_on_hub.insert(ends).second) {
                    ++counts.kept_on_hub;
                    Trace(std::string{"relay: the pair stays on the hub ("} +
                          (ranked.empty() ? "no proved candidate" : "no allocation") + ")");
                }
                continue;
            }
            RelayGrant grant;
            grant.slot = static_cast<std::uint8_t>(choice.slot);
            grant.serial = choice.serial;
            grant.room = relay_room;
            grant.term = relay_term;
            grant.roster_generation = relay_generation;
            grant.endpoints = ends;
            grant.candidates = std::move(candidates);
            relay_grants.push_back(std::move(grant));
            kept_on_hub.erase(ends);
            ++counts.allocations;
            Trace("relay allocated candidates=" + std::to_string(relay_grants.back().candidates.size()));
        }
#ifdef EDEN_P2P_ROOM_ROUTING
        ServiceRoomRoutes(hub, seated, now);
#endif
        // Material only on a control that already holds the current consent snapshot (it precedes the grant there).
        std::uint8_t material[EDEN_ROOM_M3B_RELAY_GRANT];
        const auto tell = [&](RelayGrant& grant, const MemberId& id, std::uint8_t bit) {
            const auto seat = SeatOf(id);
            if (!seat || !consent_told.contains(*seat) ||
                eden_room_m3b_relay_grant(relay_pool, controls.at(*seat).control, grant.slot, 0, material) !=
                    EDEN_DHT_OK) {
                return false; // not now, or no party to this grant (the core seals nothing and spends nothing then)
            }
            grant.told |= bit;
            if (Send(*seat, material, sizeof(material))) {
                ++counts.grants_sent;
            }
            return true;
        };
        for (auto& grant : relay_grants) {
            constexpr std::uint8_t All = 1 | 2 | RelayBit;
            if (grant.told == All) {
                continue;
            }
            if ((grant.told & 1) == 0) {
                (void)tell(grant, grant.endpoints.first, 1);
            }
            if ((grant.told & 2) == 0) {
                (void)tell(grant, grant.endpoints.second, 2);
            }
            if ((grant.told & RelayBit) == 0) {
                const std::vector<MemberId> relays = grant.relay ? std::vector<MemberId>{*grant.relay} : grant.candidates;
                for (const auto& id : relays) {
                    if (tell(grant, id, RelayBit)) {
                        grant.relay = id;
                        break;
                    }
                }
            }
            if (grant.told == All) {
                Trace("relay grant material sent to both endpoints and the relay");
            }
        }
        crypto_wipe(material, sizeof(material));
    }
#endif

#ifdef EDEN_P2P_ROOM_M3
    // --- planned hand-over (the creator leaves) -------------------------------------------------------------------
    //
    // An ordinary room stays unarmed: it seals no cohort, takes no lease and waits for no vote. Only BeginHandOver
    // starts this, in the contract's order: precheck keys and maps; freeze verification and commits; seal the exact
    // live cohort to every guest (EDMI 6, which arms the room); request the lease (EDAE 1) and finish it with the
    // guests' ballots (EDAE 2); queue the live snapshot (EDMI 3) on every control while leased; retire the term. Then,
    // once the vote holds have passed, the creator signs its own removal and proposes the guests' cohort (EDAE 4),
    // collects the transition ballots (EDAE 5) and sends both halves of the certificate (EDAE 6). All on 0x1a.

    using Ballot = std::array<std::uint8_t, EDEN_ROOM_M3_BALLOT_LEN>;
    static constexpr std::uint8_t VoterKeyKind = 5;
    static constexpr std::uint8_t AuthorityKind = 7;
    /// Waiting for lease ballots; the adapter's own limit is 4 s from the request.
    static constexpr std::uint64_t LeaseWaitMs = 3'500;
    /// Waiting for a removal step; a vote is held for 5 s, so the removal can be signed only after that.
    static constexpr std::uint64_t RemovalWaitMs = 8'000;
    /// The whole hand-over, from the freeze to a staying guest's report of the successor (both products).
    static constexpr std::uint64_t HandOverWindowMs = 20'000;

    struct HandOver {
        /// The creator's own: opened at the hand-over, or the certifying chair's (borrowed, not stopped here).
        eden_room_m3_voter* voter = nullptr;
        bool borrowed_voter = false;
        eden_room_m3_roster* cohort = nullptr; ///< The live cohort: the creator and every guest.
        eden_room_m3_roster* next = nullptr;   ///< The guests alone, one generation on.
        eden_room_m3_lease_attempt* attempt = nullptr;
        std::array<std::uint8_t, 16> room{};
        std::uint64_t term = 0;
        std::uint64_t generation = 0;
        std::size_t voters = 0;
        std::array<std::uint8_t, EDEN_ROOM_M3_LEASE_REQUEST_LEN> request{};
        std::array<std::uint8_t, 32> request_digest{};
        std::array<std::uint8_t, 32> transition_digest{};
        std::map<MemberId, Ballot> lease_ballots;      ///< By member, the creator's own included.
        std::map<MemberId, Ballot> transition_ballots; ///< By member, the creator's own included.
        std::vector<eden_room_m3_voter_info> guests;   ///< The next cohort, by member.
        std::array<std::uint8_t, 32> successor_digest{}; ///< The next term's request, as a staying guest reported it.
        std::uint64_t deadline = 0;
        std::uint64_t started = 0; ///< The freeze; the whole hand-over has 20 s from here.
        /// The planned flow's joint removal after Retire: the rosters are planned's (not stopped here), and the
        /// removal steps are kept in `step` while the hub stays PlannedRetired (fenced) until a survivor attaches.
        bool planned = false;
        bool borrowed_rosters = false;
        HubHandOver step = HubHandOver::None;
    } hand_over;

    static bool Before(const eden_room_m3_voter_info& a, const eden_room_m3_voter_info& b) {
        return std::memcmp(a.member, b.member, sizeof(a.member)) < 0;
    }

    static const char* StageName(HubHandOver stage) {
        switch (stage) {
        case HubHandOver::None:
            return "none";
        case HubHandOver::Checking:
            return "checking";
        case HubHandOver::Refused:
            return "refused";
        case HubHandOver::Leasing:
            return "leasing";
        case HubHandOver::Retired:
            return "retired";
        case HubHandOver::Removing:
            return "removing";
        case HubHandOver::Removed:
            return "removed";
        case HubHandOver::Attached:
            return "attached";
        case HubHandOver::Failed:
            return "failed";
        case HubHandOver::Collecting:
            return "collecting";
        case HubHandOver::Prepared:
            return "prepared";
        case HubHandOver::Cancelled:
            return "cancelled";
        case HubHandOver::PlannedRetired:
            return "planned retired";
        }
        return "?";
    }

    void Stage(CodeRoomHub& hub, HubHandOver stage, const char* why = nullptr) {
        if (stage != HubHandOver::Checking) {
            certified_wait_since = 0;
        }
        hub.hand_over.store(stage);
        Trace(std::string{"hand-over "} + StageName(stage) + (why != nullptr ? std::string{": "} + why : ""));
    }

    /// A removal step: the hub's stage for the leased flow; for the planned flow only `hand_over.step`, as the hub
    /// stays PlannedRetired (fenced, no admission) until a staying survivor reports the successor.
    void Step(CodeRoomHub& hub, HubHandOver next) {
        if (!hand_over.planned) {
            Stage(hub, next);
            return;
        }
        hand_over.step = next;
        Trace(std::string{"planned hand-over step "} + StageName(next));
    }

    /// After the freeze nothing is undone: the room stays fenced (no admission) and its members stay.
    void Fail(CodeRoomHub& hub, const char* why) {
        eden_room_m3_lease_attempt_stop(hand_over.attempt);
        hand_over.attempt = nullptr;
        Stage(hub, HubHandOver::Failed, why);
    }

    void StopHandOver() {
        eden_room_m3_lease_attempt_stop(hand_over.attempt);
        if (!hand_over.borrowed_rosters) {
            eden_room_m3_roster_stop(hand_over.next);
            eden_room_m3_roster_stop(hand_over.cohort);
        }
        if (hand_over.voter != nullptr && !hand_over.borrowed_voter) {
            eden_room_m3_voter_stop(hand_over.voter);
        }
        hand_over = HandOver{};
#ifdef EDEN_P2P_ROOM_PLANNED
        StopPlanned();
#endif
    }

#ifdef EDEN_P2P_ROOM_PLANNED
    // --- the M3b planned flow (R760 b), the incumbent's part 1 ---------------------------------------------------
    //
    // After the same precheck as M3a, and only with the exact certified electorate live: freeze the collection on
    // this worker (admission and the code pause), seal the planned cohort (EDMI 10) on every live control, then the
    // frozen snapshot (EDMI 3), then the collection context (EDAE 9). Every survivor answers with its reachability
    // report (EDAE 10), accepted before the generic opener. With every report in, the shared direct Leave qualifier
    // must name a turn-zero candidate with a proved edge to every other survivor, less any leg whose fallback the hub
    // carried since (R838, R842); none cancels before sealing. Then seal the manifest with the same eligibility,
    // prepare, and send the Prepare (EDAE 11: manifest then receipt). Before Retire anything
    // that fails cancels: the adapter attempt is cancelled, the freeze lifted and the waiting permit restored, and
    // the room keeps its members and admits again (Cancelled). Retire is not reached in part 1.

    // Losing a pre-Retire attempt must not evict a member. Control sequences admit gaps.
    bool SendPlanned(std::uint64_t seat, const std::uint8_t* bytes, std::size_t size) {
        return link != nullptr && size != 0 && link->SendControl(seat, {bytes, size});
    }

    bool SendRetire(std::uint64_t seat, std::span<const std::uint8_t> frame) {
#ifdef EDEN_P2P_PLANNED_FIXTURES
        if (options.allow_loopback && options.test_accept_retire && !options.test_accept_retire(seat, frame)) {
            return false;
        }
#endif
        return SendPlanned(seat, frame.data(), frame.size());
    }

    /// Every survivor's report, from the frozen collection.
    static constexpr std::uint64_t CollectWaitMs = RoomAbi::PlannedCollectWaitMs;

    struct Planned {
        std::array<std::uint8_t, 16> nonce{};
        std::array<std::uint8_t, EDEN_ROOM_M3B_COLLECTION_LEN> collection{};
        eden_room_m3_roster* live = nullptr;      ///< The certified live electorate (owned).
        eden_room_m3_roster* survivors = nullptr; ///< The guests alone, one generation on (owned).
        eden_room_m3b_reports* reports = nullptr;
        eden_room_m2_roster_info roster{};        ///< The frozen roster the collection binds.
        std::set<MemberId> reported;
        eden_room_m3b_plan plan{};                ///< Points at `live` and `survivors`.
        bool sealed = false;                      ///< The manifest is sealed: cancel by its digest.
        bool frozen = false;                      ///< The adapter attempt is frozen: cancel it.
        std::array<std::uint8_t, EDEN_ROOM_M3B_MANIFEST_LEN> manifest{};
        std::array<std::uint8_t, EDEN_ROOM_M3B_RECEIPT_BYTES> prepared{};
        eden_room_m3b_installed* installed = nullptr; ///< planned_survivors' collector, after the Prepare.
        std::set<MemberId> installed_from;
        // At most one sealed receipt per old seat. Retry only failed local enqueue, never a sent frame.
        std::map<std::uint64_t, std::vector<std::uint8_t>> pending_retire;
        std::uint64_t started = 0;
        std::uint64_t deadline = 0;
        std::set<MemberPair> fell;       ///< Survivor pairs whose fallback the hub carried since the collection.
        std::optional<MemberId> winner;  ///< The direct Leave qualifier's candidate, sealed at turn zero.
    } planned;
    std::uint64_t planned_cancels = 0;

    /// R842: the hub carried a survivor pair's fallback (EDMT 4) after the collection opened. Its sampled edge is
    /// discarded before sealing (FinishCollection); after the Prepare, one at the candidate cancels before Retire.
    void PlannedWitness(CodeRoomHub& hub, const MemberPair& key, std::uint8_t kind) {
        const auto stage = hub.hand_over.load();
        if (kind != PairFallback || !planned.frozen ||
            (stage != HubHandOver::Collecting && stage != HubHandOver::Prepared)) {
            return;
        }
#ifdef EDEN_P2P_PLANNED_FIXTURES
        if (options.allow_loopback && options.test_blind_planned_witness && options.test_blind_planned_witness()) {
            return;
        }
#endif
        if (planned.fell.insert(key).second) {
            Trace("planned: a survivor pair fell back since the collection");
        }
    }

    bool PlannedLegFell(const MemberId& member) const {
        return std::any_of(planned.fell.begin(), planned.fell.end(),
                           [&](const MemberPair& pair) { return pair.first == member || pair.second == member; });
    }

    void StopPlanned() {
        eden_room_m3b_installed_stop(planned.installed); // the collector may borrow the plan
        planned.installed = nullptr;
        planned.plan = {}; // release both borrowed roster pointers before their owners
        eden_room_m3b_collection_stop(planned.reports);
        eden_room_m3_roster_stop(planned.survivors);
        eden_room_m3_roster_stop(planned.live);
        crypto_wipe(planned.nonce.data(), planned.nonce.size());
        crypto_wipe(planned.collection.data(), planned.collection.size());
        planned = Planned{};
    }

#ifdef EDEN_ROOM_M3B_PLANNED_ABORT
    /// The authenticated rollback (EDAE 18) on every survivor's old control, best effort (a lost one ends by the
    /// survivor's local expiry): the collection nonce before the manifest is sealed, its digest afterwards. Only
    /// for a frozen attempt, which is the only kind anything was sent for, and never after Retire.
    void SendPlannedAbort() {
        if (planned.frozen) {
            SendPlannedAbort(planned.sealed);
        }
    }

    void SendPlannedAbort(bool by_digest) {
        const auto& p = planned;
        std::array<std::uint8_t, 1 + EDEN_ROOM_M3B_MANIFEST_BYTES> body{};
        std::size_t size = 0;
        if (by_digest) {
            body[0] = 1;
            std::copy(std::begin(p.plan.manifest), std::end(p.plan.manifest), body.begin() + 1);
            size = 1 + EDEN_ROOM_M3B_MANIFEST_BYTES;
        } else {
            body[0] = 0;
            std::copy(p.nonce.begin(), p.nonce.end(), body.begin() + 1);
            size = 1 + p.nonce.size();
        }
#ifdef EDEN_P2P_PLANNED_FIXTURES
        if (options.allow_loopback && options.test_abort_body) {
            options.test_abort_body({body.data(), size});
        }
#endif
        std::size_t sent = 0;
        for (auto& [seat, member] : controls) {
            if (SendAuthority(seat, member.control, EDEN_ROOM_M3B_PLANNED_ABORT, {body.data(), size})) {
                ++sent;
            }
        }
        crypto_wipe(body.data(), body.size());
        Trace(std::string{"planned abort sent tag="} + (by_digest ? "1" : "0") + " controls=" + std::to_string(sent) +
              "/" + std::to_string(controls.size()));
    }
#endif

    /// Before Retire: tell every survivor (EDAE 18), cancel the adapter attempt, lift the freeze, restore the
    /// waiting permit; the room is kept.
    void CancelPlanned(CodeRoomHub& hub, std::uint64_t now, const char* why) {
#ifdef EDEN_ROOM_M3B_PLANNED_ABORT
        SendPlannedAbort();
#endif
        bool cancelled = true;
        if (planned.frozen) {
            cancelled = (planned.sealed ? eden_room_m3b_cancel(handle, planned.plan.manifest)
                                        : eden_room_m3b_cancel_collection(handle, planned.nonce.data())) ==
                        EDEN_DHT_OK;
        }
        const bool waiting = !planned.frozen ||
                             (cancelled && eden_room_m3b_waiting(handle, 1, now) == EDEN_DHT_OK);
        if (!cancelled || !waiting) {
            Stage(hub, HubHandOver::Failed, "planned cancellation not confirmed");
            return;
        }
        frozen = false;
        ++planned_cancels;
        StopPlanned();
        Trace(std::string{"planned cancel adapter="} + (cancelled ? "1" : "0") + " waiting=" + (waiting ? "1" : "0"));
        Stage(hub, HubHandOver::Cancelled, why);
    }

    /// From StartHandOver, after the precheck: `live` is the certified live electorate (taken over here).
    void StartPlanned(CodeRoomHub& hub, std::uint64_t now, eden_room_m3_roster* live, std::uint64_t generation) {
        StopPlanned();
        auto& p = planned;
        p.live = live;
        const auto& first = controls.begin()->second.info;
        std::array<std::uint8_t, 16> room{};
        std::copy(std::begin(first.room), std::end(first.room), room.begin());
        std::vector<eden_room_m3_voter_info> guests;
        for (const auto& [seat, member] : controls) {
            guests.push_back(*member.voter);
        }
        std::sort(guests.begin(), guests.end(), Before);
        eden_room_m2_roster_addresses map{};
        bool mapped = false;
        const bool zero_nonce = !OsRandomBytes(p.nonce.data(), p.nonce.size()) ||
                                std::all_of(p.nonce.begin(), p.nonce.end(), [](auto b) { return b == 0; });
        const char* refused = nullptr;
        if (zero_nonce) {
            refused = "no randomness";
        } else if (eden_room_m3_roster_open(room.data(), generation + 1, guests.data(), guests.size(),
                                            &p.survivors) != EDEN_DHT_OK) {
            refused = "survivors not opened";
        } else if (BuildRoster(p.roster, map, mapped) == 0 || !mapped || p.roster.generation != generation) {
            refused = "roster not built";
        }
        if (refused == nullptr) {
            // EDAE 9 context: room, term (BE64), roster generation (BE64), nonce.
            std::copy(room.begin(), room.end(), p.collection.begin());
            for (int i = 0; i < 8; ++i) {
                p.collection[16 + i] = static_cast<std::uint8_t>(first.coordinator_generation >> (56 - 8 * i));
                p.collection[24 + i] = static_cast<std::uint8_t>(generation >> (56 - 8 * i));
            }
            std::copy(p.nonce.begin(), p.nonce.end(), p.collection.begin() + 32);
            if (eden_room_m3b_collection_start(p.collection.data(), &p.roster, &p.reports) != EDEN_DHT_OK) {
                refused = "collection not started";
            } else if (eden_room_m3b_freeze_collection(handle, p.nonce.data(), now) != EDEN_DHT_OK) {
                refused = "freeze refused";
            }
        }
        crypto_wipe(&map, sizeof(map));
        if (refused != nullptr) {
            StopPlanned(); // nothing froze: the room carries on
            Stage(hub, HubHandOver::Refused, refused);
            return;
        }
        p.frozen = true;
        frozen = true;
        p.started = now;
        hub.planned_deadline_ms.store(p.started + HandOverWindowMs);
        // Every planned cohort seal precedes the first snapshot seal (that one closes the cohort path).
        std::uint8_t roster_frame[EDEN_ROOM_M3B_PLANNED_VOTER_ROSTER_LEN];
        for (auto& [seat, member] : controls) {
            if (eden_room_m3b_seal_planned_voter_roster(handle, member.control, p.live, chair, now, roster_frame) !=
                    EDEN_DHT_OK ||
                !SendPlanned(seat, roster_frame, sizeof(roster_frame))) {
                CancelPlanned(hub, now, "planned cohort not sent");
                return;
            }
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
            // Ruling 854: right after the matching EDMI 10, the kind-19 ask (once per control): every survivor
            // checks its proved legs now, so the collection takes fresh direct evidence, not the last 5 s of traffic.
            std::uint8_t ask[EDEN_ROOM_M3B_HANDOVER_ASK_BYTES];
            const bool asked = eden_room_m3b_handover_ask_seal(handle, member.control, p.collection.data(), now, ask) ==
                                   EDEN_DHT_OK &&
                               SendPlanned(seat, ask, sizeof(ask));
            crypto_wipe(ask, sizeof(ask));
            if (!asked) {
                CancelPlanned(hub, now, "hand-over check not asked");
                return;
            }
#endif
        }
#ifdef EDEN_P2P_ROOM_HANDOVER_CHECK
        Trace("hand-over check asked survivors=" + std::to_string(controls.size()));
#endif
        const auto utc_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                           std::chrono::system_clock::now().time_since_epoch())
                                                           .count());
        std::uint8_t snapshot[EDEN_ROOM_M3_SNAPSHOT_LEN];
        for (auto& [seat, member] : controls) {
            const bool sent = eden_room_m3_seal_snapshot(handle, member.control, utc_ms, now, snapshot) ==
                                  EDEN_DHT_OK &&
                              SendPlanned(seat, snapshot, sizeof(snapshot));
            crypto_wipe(snapshot, sizeof(snapshot));
            if (!sent) {
                CancelPlanned(hub, now, "snapshot not sent");
                return;
            }
        }
        for (auto& [seat, member] : controls) {
            if (!SendAuthority(seat, member.control, EDEN_ROOM_M3B_REACHABILITY_COLLECTION, p.collection)) {
                CancelPlanned(hub, now, "collection not sent");
                return;
            }
        }
        p.deadline = now + CollectWaitMs;
        Stage(hub, HubHandOver::Collecting);
    }

    /// Collecting: every survivor's report, then the manifest, the Prepare receipt and EDAE 11 to every survivor.
    void FinishCollection(CodeRoomHub& hub, std::uint64_t now) {
        auto& p = planned;
        if (now >= p.deadline) {
            CancelPlanned(hub, now, "collection expired");
            return;
        }
        if (p.reported.size() != controls.size()) {
            return;
        }
#ifdef EDEN_P2P_PLANNED_FIXTURES
        if (options.allow_loopback && options.test_hold_collection && options.test_hold_collection()) {
            return;
        }
#endif
        // Every guest of the frozen roster may be the candidate; the adapter picks by corroborated routes.
        constexpr std::size_t places = std::extent_v<decltype(p.roster.members)>;
        static_assert(places <= 8, "the eligibility mask is one byte");
        std::uint8_t eligible = 0;
        for (std::size_t i = 0; i < places; ++i) {
            const bool listed = std::any_of(std::begin(p.roster.members[i]), std::end(p.roster.members[i]),
                                            [](auto b) { return b != 0; });
            if (listed && !std::equal(creator_id.begin(), creator_id.end(), std::begin(p.roster.members[i]))) {
                eligible = static_cast<std::uint8_t>(eligible | (1u << i));
            }
        }
        // 0.3.4: Eden first, then a Switch while the room is small enough for it (HandOverPasses). The mask that found
        // the candidate is the one the manifest is sealed with.
        std::uint8_t hosts_eight = eligible;
#ifdef EDEN_P2P_MEMBER_ADMISSION
        if (eden_room_m3c_hosts_eight_mask(handle, &p.roster, &hosts_eight) != EDEN_DHT_OK) {
            hosts_eight = 0;
        }
#endif
        const auto passes = HandOverPasses(eligible, hosts_eight, controls.size());
        if (eligible != 0 && passes[0] == 0 && passes[1] == 0) {
            hub.nobody_fits.store(true); // before the stage: its readers ask once they see Cancelled
            CancelPlanned(hub, now, "nobody who stays can host a room of this size");
            return;
        }
        std::uint8_t next_pass = passes[1];
        eligible = passes[0];
        // R838/R842: turn zero must have a proved direct edge to every other survivor, on this exact Leave roster
        // and this fresh collection; none cancels before sealing (the room, its creator and admission are kept).
        // A candidate with a leg whose fallback the hub carried since the collection is not eligible: that edge is
        // discarded, and the qualifier asked again with the mask the manifest is then sealed with. Each round drops
        // one place or takes the second pass, so this ends.
        std::array<std::uint8_t, 16> winner{};
        while (true) {
            if (eligible == 0 ||
                eden_room_m3b_direct_leave_qualifier(p.reports, p.survivors, eligible, winner.data()) != EDEN_DHT_OK) {
                if (next_pass != 0) {
                    eligible = std::exchange(next_pass, std::uint8_t{0});
                    continue;
                }
                CancelPlanned(hub, now, "no direct Leave qualifier");
                return;
            }
            if (!PlannedLegFell(winner)) {
                break;
            }
            std::size_t place = places;
            for (std::size_t i = 0; i < places; ++i) {
                if (std::equal(winner.begin(), winner.end(), std::begin(p.roster.members[i]))) {
                    place = i;
                }
            }
            if (place == places) {
                CancelPlanned(hub, now, "qualifier outside the roster");
                return;
            }
            Trace("planned: a candidate's witnessed fallback discards it");
            eligible = static_cast<std::uint8_t>(eligible & ~(1u << place));
        }
        // A strict transfer binds the certified live electorate as its own prior (R784): survivors hold only that
        // one roster (EDMI 10). A distinct predecessor belongs to the private transfer (EDAE 8 first; not built).
        if (eden_room_m3b_manifest_seal(handle, p.reports, p.live, p.live, p.survivors, eligible, 0,
                                        p.manifest.data(), &p.plan) != EDEN_DHT_OK) {
            CancelPlanned(hub, now, "manifest not sealed");
            return;
        }
        p.sealed = true;
        if (!std::equal(winner.begin(), winner.end(), std::begin(p.plan.candidate))) {
            CancelPlanned(hub, now, "sealed candidate is not the qualifier's");
            return;
        }
        p.winner = winner;
        if (eden_room_m3b_prepare(handle, &p.plan, chair, now, p.prepared.data()) != EDEN_DHT_OK) {
            CancelPlanned(hub, now, "not prepared");
            return;
        }
        // The live-worker collector for every survivor's old-control Installed report (EDAE 13), before any can come.
        if (eden_room_m3b_planned_survivors(handle, &p.plan, chair, now, &p.installed) != EDEN_DHT_OK ||
            p.installed == nullptr) {
            CancelPlanned(hub, now, "no Installed collector");
            return;
        }
        std::array<std::uint8_t, EDEN_ROOM_M3B_PREPARE_MESSAGE_LEN> body{};
        std::copy(p.manifest.begin(), p.manifest.end(), body.begin());
        std::copy(p.prepared.begin(), p.prepared.end(), body.begin() + EDEN_ROOM_M3B_MANIFEST_LEN);
        for (auto& [seat, member] : controls) {
            if (!SendAuthority(seat, member.control, EDEN_ROOM_M3B_PLANNED_PREPARE, body)) {
                CancelPlanned(hub, now, "prepare not sent");
                return;
            }
        }
        Trace("planned prepare sent survivors=" + std::to_string(controls.size()));
        Stage(hub, HubHandOver::Prepared);
    }

    /// Prepared, with every survivor's Installed report accepted: retire_ready fences this worker and signs the
    /// Retire receipt, sent as EDAE 14 on every old control. No cancel is possible from here; a lost Retire is the
    /// survivor's to recover (its expiry no longer runs once Retire verifies, and A stays fenced regardless).
    void FinishRetire(CodeRoomHub& hub, std::uint64_t now) {
        auto& p = planned;
        std::array<std::uint8_t, EDEN_ROOM_M3B_RECEIPT_BYTES> retired{};
        if (eden_room_m3b_retire_ready(handle, &p.plan, chair, p.installed, now, retired.data()) != EDEN_DHT_OK) {
            CancelPlanned(hub, now, "retire not ready");
            return;
        }
        eden_room_m3b_installed_stop(p.installed);
        p.installed = nullptr;
        // Committed: the creator leaves with this hand-over, so its own native goodbye (a station's Disconnect, an
        // access point's Destroy) goes out now, routed by this room to its members ahead of the Retire and of the
        // removal that later releases their connections (R902, R905). It only queues: this thread must go on.
        if (link != nullptr) {
            link->ForwardCreatorGoodbye();
        }
        std::size_t sent = 0;
        for (auto& [seat, member] : controls) {
            if (SendAuthority(seat, member.control, EDEN_ROOM_M3B_PLANNED_RETIRE, retired)) {
                ++sent;
            }
        }
        crypto_wipe(retired.data(), retired.size());
        Trace("planned retire sent survivors=" + std::to_string(sent) + "/" + std::to_string(controls.size()));
        if (sent + p.pending_retire.size() != controls.size()) {
            Fail(hub, "retire could not be sealed");
            return;
        }
        // The joint removal (old cohort to the survivors) reuses M3a's EDAE 4-6 on the planned rosters: the chair
        // votes from the certified live electorate, so the survivors' successor lease is eligible on the smaller
        // roster. The hub stays PlannedRetired (fenced) throughout.
        hand_over = HandOver{}; // unused by the planned flow so far; ServiceHandOver checked `controls` non-empty
        auto& h = hand_over;
        const auto& first = controls.begin()->second.info;
        std::copy(std::begin(first.room), std::end(first.room), h.room.begin());
        h.term = first.coordinator_generation;
        h.generation = p.roster.generation;
        for (const auto& [seat, member] : controls) {
            h.guests.push_back(*member.voter);
        }
        std::sort(h.guests.begin(), h.guests.end(), Before);
        h.voters = h.guests.size() + 1;
        h.voter = chair;
        h.borrowed_voter = true;
        h.cohort = p.live;
        h.next = p.survivors;
        h.borrowed_rosters = true;
        h.planned = true;
        h.step = HubHandOver::Retired;
        h.started = p.started;
        h.deadline = now + RemovalWaitMs;
        Stage(hub, HubHandOver::PlannedRetired);
#if defined(EDEN_ROOM_M3B_PLANNED_ABORT) && defined(EDEN_P2P_PLANNED_FIXTURES)
        // Tests only: a faulty incumbent's Abort after Retire, by nonce and by digest; survivors must refuse both.
        if (options.allow_loopback && options.test_abort_after_retire && options.test_abort_after_retire()) {
            SendPlannedAbort(false);
            SendPlannedAbort(true);
        }
#endif
    }
#endif

    // --- background certification of the electorate (Ruling 753) -------------------------------------------------
    //
    // The creator's voter is drawn when the room opens, before any reservation, and the adapter certifies it alone as
    // generation one. From then on every committed join or release only marks the live generation; after the
    // ordinary work of each pass the hub lets the adapter collect ballots and install certificates (poll), then
    // offers each member's control at most one certification frame (EDMI 11), queued like any control frame. A frame
    // the queue cannot take now is not committed and comes again on a later pass. A member answers on its own
    // control. Nothing waits for it: admission, rosters and the code go on as before, and it pauses while a
    // hand-over runs. A hand-over then takes the exact certified electorate when it is the live one.

    static constexpr std::uint8_t CertificationKind = 11;
    /// How long a hand-over request waits, before anything freezes, for the live electorate to be certified.
    static constexpr std::uint64_t CertifiedWaitMs = 3'000;

    eden_room_m3_voter* chair = nullptr; ///< The creator's voter from the room's creation (certifying rooms only).
    bool certifying = false;
#ifdef EDEN_P2P_ROOM_CERTIFY
    std::unique_ptr<eden_room_m3b_cert_buffers> certification_work; ///< Off the service thread's stack, reused.
#endif
    std::uint64_t certification_sent = 0;
    std::uint64_t certification_heard = 0;
    std::uint64_t certification_refused = 0;
    std::uint64_t certification_installed = 0;
    std::uint64_t certified_wait_since = 0; ///< A hand-over request waiting for the certified electorate, or 0.

    // Graceful leave (DESIGN "Graceful-leave carrier"): a member's leave notice frees its seat at once; when the
    // adapter issues a departure token, that member's old control stays as the carrier of its one old-half vote
    // until its connection closes or the room's DepartureCarrierMs runs out (then Release ends it). No gameplay,
    // relay or admission goes over it: it is in neither `seats` nor `controls`.
#ifdef EDEN_P2P_ROOM_CERTIFY
    struct Carrier {
        Endpoint peer;
        eden_room_m2_control* control = nullptr;
        eden_room_m3b_cert_departure* token = nullptr;
    };
    std::map<std::uint64_t, Carrier> carriers;
#endif
    std::uint64_t departures_carried = 0;
    std::uint64_t departure_votes = 0;

    /// The old tuple of a departure carrier: its datagrams still reach ENet (never a new admission).
    bool CarrierRoute(const Endpoint& peer) const {
#ifdef EDEN_P2P_ROOM_CERTIFY
        return std::any_of(carriers.begin(), carriers.end(),
                           [&peer](const auto& entry) { return entry.second.peer == peer; });
#else
        (void)peer;
        return false;
#endif
    }

    /// Ends this seat's departure carrier, if it has one.
    bool EndCarrier(std::uint64_t seat) {
#ifdef EDEN_P2P_ROOM_CERTIFY
        const auto it = carriers.find(seat);
        if (it == carriers.end()) {
            return false;
        }
        eden_room_m3b_certify_depart_stop(it->second.token);
        eden_room_m2_control_stop(it->second.control);
        carriers.erase(it);
        Trace("departure carrier closed votes=" + std::to_string(departure_votes));
        return true;
#else
        (void)seat;
        return false;
#endif
    }

    /// Open: before the first reservation, the creator alone becomes the room's certified electorate.
    void CertifyGenesis() {
#ifdef EDEN_P2P_ROOM_CERTIFY
        std::array<std::uint8_t, 16> room{};
        eden_room_m3_voter_info own{};
        eden_room_m3_roster* genesis = nullptr;
        auto work = std::make_unique<eden_room_m3b_cert_buffers>();
        const bool enabled =
            eden_room_m3b_certify_genesis_room(handle, room.data()) == EDEN_DHT_OK &&
            eden_room_m3_voter_open(room.data(), creator_id.data(), &RoomAbi::OsEntropy, nullptr, &chair, &own) ==
                EDEN_DHT_OK &&
            chair != nullptr && eden_room_m3_roster_open(room.data(), 1, &own, 1, &genesis) == EDEN_DHT_OK &&
            eden_room_m3b_certify_enable(handle, chair, genesis) == EDEN_DHT_OK;
        eden_room_m3_roster_stop(genesis);
        crypto_wipe(room.data(), room.size());
        crypto_wipe(&own, sizeof(own));
        if (enabled) {
            certification_work = std::move(work);
            certifying = true;
        } else if (chair != nullptr) {
            eden_room_m3_voter_stop(chair);
            chair = nullptr;
        }
        Trace(std::string{"certification start=genesis enabled="} + (enabled ? "1" : "0"));
#else
        Trace("certification start=genesis enabled=0 (adapter has no certification calls)");
#endif
    }

    /// Restore: the cohort that the players who stayed certified goes on being certified here, with the voting key this
    /// host had as their guest. That makes its own hand-over later the same as the first one. Takes the key.
    void CertifySuccessor(eden_room_m3_voter* voter, const eden_room_m3_roster* cohort) {
        chair = voter;
#ifdef EDEN_P2P_ROOM_CERTIFY
        auto work = std::make_unique<eden_room_m3b_cert_buffers>();
        certifying = eden_room_m3b_certify_enable(handle, chair, cohort) == EDEN_DHT_OK;
        if (certifying) {
            certification_work = std::move(work);
        }
#else
        (void)cohort;
#endif
        Trace(std::string{"certification start=successor enabled="} + (certifying ? "1" : "0"));
    }

    /// 0.3.4, a room that was taken over: whether everybody in it can move to a new host again. An older version cannot
    /// (FollowHandOvers): it would take the next Retire and then never vote, so nobody could take the room.
    bool AllMoveAgain() {
#ifdef EDEN_P2P_MEMBER_ADMISSION
        eden_room_m2_roster_info roster{};
        eden_room_m2_roster_addresses map{};
        bool mapped = false;
        std::uint8_t moves = 0;
        const bool built = BuildRoster(roster, map, mapped) > 1;
        crypto_wipe(&map, sizeof(map));
        if (!built || eden_room_m3c_moves_again_mask(handle, &roster, &moves) != EDEN_DHT_OK) {
            return false;
        }
        for (std::size_t i = 0; i < std::extent_v<decltype(roster.members)>; ++i) {
            const auto* id = roster.members[i];
            const bool listed = std::any_of(id, id + sizeof(roster.members[i]), [](auto b) { return b != 0; });
            if (listed && !std::equal(creator_id.begin(), creator_id.end(), id) && (moves & (1u << i)) == 0) {
                return false;
            }
        }
        return true;
#else
        return false;
#endif
    }

    std::uint64_t moves_checked = 0; ///< The roster generation that `hands_on` was last set for.

    void ServiceHandsOn(CodeRoomHub& hub) {
        std::uint64_t generation = 0;
        if (!restored || hub.successor_room || link == nullptr ||
            eden_room_m2_roster_generation(handle, &generation) != EDEN_DHT_OK || generation == moves_checked) {
            return;
        }
        moves_checked = generation;
        const bool all = AllMoveAgain();
        if (hub.hands_on.exchange(all) != all || !all) {
            Trace(std::string{"this room can change its host again="} + (all ? "1" : "0"));
        }
    }

#ifdef EDEN_P2P_ROOM_CERTIFY
    struct CertificationTarget {
        Impl* impl;
        std::uint64_t seat;
    };

    /// The adapter's submit: a copy into the member's reliable control queue, or refused (nothing re-enters it).
    static std::uint32_t SubmitCertification(void* context, const std::uint8_t* frame, std::size_t size) {
        const auto* target = static_cast<const CertificationTarget*>(context);
        auto* link = target->impl->link;
        const bool queued = link != nullptr && size != 0 &&
                            link->SendControl(target->seat, std::span<const std::uint8_t>{frame, size});
        return queued ? EDEN_DHT_OK : EDEN_DHT_INVALID;
    }
#endif

    /// After the pass's ordinary work: the chair's share, then at most one frame per member. Not while a hand-over
    /// runs (the adapter refuses it too once the room is frozen, leased or retired).
    void ServiceCertification(CodeRoomHub& hub, std::uint64_t now) {
#ifdef EDEN_P2P_ROOM_CERTIFY
        const auto stage = hub.hand_over.load();
        if (!certifying || frozen || link == nullptr ||
            !(stage == HubHandOver::None || stage == HubHandOver::Refused || stage == HubHandOver::Checking ||
              stage == HubHandOver::Cancelled)) {
            return;
        }
        if (eden_room_m3b_certify_poll(handle, chair, now) == EDEN_DHT_OK) {
            ++certification_installed;
            Trace("certification installed count=" + std::to_string(certification_installed));
        }
        for (auto& [seat, member] : controls) {
            CertificationTarget target{this, seat};
            if (eden_room_m3b_certify_host_send(handle, member.control, nullptr, now, certification_work.get(),
                                                &SubmitCertification, &target) == EDEN_DHT_OK) {
                ++certification_sent;
            }
        }
        // A departed member's carrier: the proposal for its old-half vote, on its old control with its token.
        for (auto& [seat, carrier] : carriers) {
            CertificationTarget target{this, seat};
            if (eden_room_m3b_certify_host_send(handle, carrier.control, carrier.token, now,
                                                certification_work.get(), &SubmitCertification,
                                                &target) == EDEN_DHT_OK) {
                ++certification_sent;
            }
        }
#else
        (void)hub;
        (void)now;
#endif
    }

    /// A member's certification frame on its own control: its vote or its install acknowledgement.
    void OnCertification(MemberControl& member, std::span<const std::uint8_t> frame, std::uint64_t now) {
#ifdef EDEN_P2P_ROOM_CERTIFY
        if (!certifying) {
            return;
        }
        if (eden_room_m3b_certify_host_receive(handle, member.control, nullptr, now, frame.data(), frame.size(),
                                               certification_work.get()) == EDEN_DHT_OK) {
            ++certification_heard;
        } else {
            ++certification_refused;
        }
#else
        (void)member;
        (void)frame;
        (void)now;
#endif
    }

    /// A frame on a departure carrier: only its certification answer (the old-half vote) is taken.
    void OnCarrierFrame(std::uint64_t seat, std::span<const std::uint8_t> frame, std::uint64_t now) {
#ifdef EDEN_P2P_ROOM_CERTIFY
        const auto it = carriers.find(seat);
        if (it == carriers.end() || !certifying || frame.size() < 6 || frame[5] != CertificationKind) {
            return;
        }
        if (eden_room_m3b_certify_host_receive(handle, it->second.control, it->second.token, now, frame.data(),
                                               frame.size(), certification_work.get()) == EDEN_DHT_OK) {
            ++certification_heard;
            ++departure_votes;
            Trace("departure vote heard");
        } else {
            ++certification_refused;
        }
#else
        (void)seat;
        (void)frame;
        (void)now;
#endif
    }

    /// The certified electorate when it is the live one (owned), else null.
    eden_room_m3_roster* CertifiedLive() const {
#ifdef EDEN_P2P_ROOM_CERTIFY
        eden_room_m3_roster* certified = nullptr;
        if (certifying && eden_room_m3b_certify_current(handle, &certified) == EDEN_DHT_OK) {
            return certified;
        }
        eden_room_m3_roster_stop(certified);
#endif
        return nullptr;
    }

    void StopCertification() {
        if (certifying || chair != nullptr) {
            Trace("certification sent=" + std::to_string(certification_sent) +
                  " heard=" + std::to_string(certification_heard) +
                  " refused=" + std::to_string(certification_refused) +
                  " installed=" + std::to_string(certification_installed) +
                  " departures=" + std::to_string(departures_carried) +
                  " departure_votes=" + std::to_string(departure_votes));
        }
#ifdef EDEN_P2P_ROOM_CERTIFY
        while (!carriers.empty()) {
            EndCarrier(carriers.begin()->first);
        }
#endif
        if (chair != nullptr) {
            eden_room_m3_voter_stop(chair);
            chair = nullptr;
        }
        certifying = false;
#ifdef EDEN_P2P_ROOM_CERTIFY
        certification_work.reset();
#endif
    }

    /// One EDAE message on a member's control (EDMI 7, sent as 0x1a).
    bool SendAuthority(std::uint64_t seat, eden_room_m2_control* control, std::uint8_t kind,
                       std::span<const std::uint8_t> body) {
        std::uint8_t message[EDEN_ROOM_M3_AUTHORITY_MAX]{};
        std::uint8_t frame[EDEN_ROOM_M3_AUTHORITY_MAX + 32]{};
        std::size_t length = 0;
        std::size_t sealed = 0;
        const bool ok =
            eden_room_m3_authority_encode(kind, body.data(), body.size(), message, &length) == EDEN_DHT_OK &&
            eden_room_m3_control_seal(control, message, length, frame, &sealed) == EDEN_DHT_OK &&
#ifdef EDEN_P2P_ROOM_PLANNED
            (kind == EDEN_ROOM_M3B_PLANNED_RETIRE ? SendRetire(seat, {frame, sealed}) :
             kind == EDEN_ROOM_M3B_REACHABILITY_COLLECTION || kind == EDEN_ROOM_M3B_PLANNED_PREPARE
#ifdef EDEN_ROOM_M3B_PLANNED_ABORT
                     || kind == EDEN_ROOM_M3B_PLANNED_ABORT
#endif
                 ? SendPlanned(seat, frame, sealed)
                 : Send(seat, frame, sealed));
#else
            Send(seat, frame, sealed);
#endif
#ifdef EDEN_P2P_ROOM_PLANNED
        if (!ok && kind == EDEN_ROOM_M3B_PLANNED_RETIRE && sealed != 0 && sealed <= sizeof(frame)) {
            planned.pending_retire[seat].assign(frame, frame + sealed);
        }
#endif
        crypto_wipe(message, sizeof(message));
        return ok;
    }

    void ServiceHandOver(CodeRoomHub& hub, std::uint64_t now) {
        // Sample the stage first. A concurrent new request is serviced on the next pass.
        const auto stage = hub.hand_over.load();
#ifdef EDEN_P2P_ROOM_PLANNED
        if ((stage == HubHandOver::Checking && hub.planned_requested.load()) ||
            stage == HubHandOver::Collecting || stage == HubHandOver::Prepared) {
            if (hub.cancel_requested.exchange(false)) {
                CancelPlanned(hub, now, "cancelled by the host");
                return;
            }
            if (planned.frozen) {
                std::uint64_t current = 0;
                if (eden_room_m2_roster_generation(handle, &current) != EDEN_DHT_OK ||
                    current != planned.roster.generation) {
                    CancelPlanned(hub, now, "roster changed");
                    return;
                }
            }
        }
        switch (stage) {
        case HubHandOver::Collecting:
            FinishCollection(hub, now);
            return;
        case HubHandOver::Prepared:
            // A leg at the sealed candidate that fell back since the collection cancels before Retire (R842).
            if (planned.winner && PlannedLegFell(*planned.winner)) {
                CancelPlanned(hub, now, "a candidate's leg fell back");
                return;
            }
            // Every survivor's Installed report retires this term; short of that the window's end cancels.
            if (!controls.empty() && planned.installed_from.size() == controls.size()) {
                FinishRetire(hub, now);
            } else if (now >= planned.started + HandOverWindowMs) {
                CancelPlanned(hub, now, "no Installed reports");
            }
            return;
        case HubHandOver::PlannedRetired:
            // The signed Retire precedes the removal proposal on every survivor's control.
            for (auto it = planned.pending_retire.begin(); it != planned.pending_retire.end();) {
                if (now >= planned.started + HandOverWindowMs || !controls.contains(it->first)) {
                    Fail(hub, "retire could not be queued before removal");
                    return;
                }
                if (SendRetire(it->first, it->second)) {
                    it = planned.pending_retire.erase(it);
                } else {
                    ++it;
                }
            }
            if (!planned.pending_retire.empty()) {
                return;
            }
            // Fenced; the joint removal, then the survivors' own lease and a staying survivor's report (EDAE 7).
            switch (hand_over.step) {
            case HubHandOver::Retired:
                ProposeRemoval(hub, now);
                break;
            case HubHandOver::Removing:
                FinishRemoval(hub, now);
                break;
            case HubHandOver::Removed:
                if (now >= hand_over.started + HandOverWindowMs) {
                    Stage(hub, HubHandOver::Failed, "no successor attached");
                }
                break;
            default:
                break;
            }
            return;
        default:
            break;
        }
#endif
        switch (stage) {
        case HubHandOver::Checking:
            StartHandOver(hub, now);
            break;
        case HubHandOver::Leasing:
            FinishLease(hub, now);
            break;
        case HubHandOver::Retired:
            ProposeRemoval(hub, now);
            break;
        case HubHandOver::Removing:
            FinishRemoval(hub, now);
            break;
        case HubHandOver::Removed:
            if (now >= hand_over.started + HandOverWindowMs) {
                Stage(hub, HubHandOver::Failed, "no successor attached");
            }
            break;
        default:
            break;
        }
    }

    void StartHandOver(CodeRoomHub& hub, std::uint64_t now) {
#ifdef EDEN_P2P_ROOM_CERTIFY
        // If creation failed to pin the chair, never turn the present guests
        // into a fresh electorate. Keep the live room and decline before freeze.
        if (!certifying) {
            Stage(hub, HubHandOver::Refused, "creator certification unavailable");
            return;
        }
#endif
        // A room that was taken over: whoever stayed is on its way back. Their votes are needed, so this waits for them
        // as for the electorate below; without them nothing freezes.
        if (!returning_members.empty()) {
            if (certified_wait_since == 0) {
                certified_wait_since = now;
            }
            if (now - certified_wait_since >= CertifiedWaitMs) {
                Stage(hub, HubHandOver::Refused, "somebody who stayed is not back yet");
            }
            return;
        }
        // Precheck, before anything freezes: every live seat is on the current roster with its map and has its
        // voting key. Routes between guests are proved guest to guest; the successor checks its own before it
        // asks for the next term.
        std::uint64_t generation = 0;
        if (link == nullptr || controls.empty() ||
            eden_room_m2_roster_generation(handle, &generation) != EDEN_DHT_OK) {
            Stage(hub, HubHandOver::Refused, "no guest");
            return;
        }
        const auto& first = controls.begin()->second.info;
        for (const auto& [seat, member] : controls) {
            if (!member.voter || !member.mapped) {
                Stage(hub, HubHandOver::Refused, "a seat has no voting key or map");
                return;
            }
            if (member.info.coordinator_generation != first.coordinator_generation ||
                !std::equal(std::begin(member.info.room), std::end(member.info.room), std::begin(first.room))) {
                Stage(hub, HubHandOver::Refused, "seats disagree on the room");
                return;
            }
            for (const auto& [other_seat, other] : controls) {
                if (other_seat != seat && !Introduced(IdOf(member.info), IdOf(other.info))) {
                    Stage(hub, HubHandOver::Refused, "two guests were never introduced");
                    return;
                }
            }
        }
        // A certifying room hands over its exact certified electorate, and only while that is the live one: a
        // change still being certified gets a short wait here (certification keeps running), then the request is
        // declined before anything freezes and the room carries on (the R738 fail-safe).
        eden_room_m3_roster* certified = nullptr;
        if (certifying) {
            certified = CertifiedLive();
            if (certified == nullptr) {
                if (certified_wait_since == 0) {
                    certified_wait_since = now;
                }
                if (now - certified_wait_since < CertifiedWaitMs) {
                    return; // still Checking
                }
                Stage(hub, HubHandOver::Refused, "electorate not certified");
                return;
            }
        }
        certified_wait_since = 0;
#ifdef EDEN_P2P_ROOM_PLANNED
        if (hub.planned_requested.load()) {
            if (certified == nullptr) {
                Stage(hub, HubHandOver::Refused, "planned flow needs the certified electorate");
                return;
            }
            StartPlanned(hub, now, certified, generation); // takes `certified`
            return;
        }
#endif
        frozen = true;
        auto& h = hand_over;
        h.started = now;
        std::copy(std::begin(first.room), std::end(first.room), h.room.begin());
        h.term = first.coordinator_generation;
        h.generation = generation;

        for (const auto& [seat, member] : controls) {
            h.guests.push_back(*member.voter);
        }
        std::sort(h.guests.begin(), h.guests.end(), Before);
        h.voters = h.guests.size() + 1;
        if (certified != nullptr) {
            // The chair's voter already holds this electorate: nothing to register.
            h.voter = chair;
            h.borrowed_voter = true;
            h.cohort = certified;
        } else {
            eden_room_m3_voter_info own{};
            if (eden_room_m3_voter_open(h.room.data(), creator_id.data(), &RoomAbi::OsEntropy, nullptr, &h.voter,
                                        &own) != EDEN_DHT_OK ||
                h.voter == nullptr) {
                h.voter = nullptr;
                Fail(hub, "no voter");
                return;
            }
            std::vector<eden_room_m3_voter_info> cohort{h.guests};
            cohort.push_back(own);
            std::sort(cohort.begin(), cohort.end(), Before);
            if (eden_room_m3_roster_open(h.room.data(), generation, cohort.data(), cohort.size(), &h.cohort) !=
                    EDEN_DHT_OK ||
                eden_room_m3_voter_register(h.voter, h.cohort) != EDEN_DHT_OK) {
                Fail(hub, "cohort not opened");
                return;
            }
        }
        std::uint8_t frame[EDEN_ROOM_M3_VOTER_ROSTER_LEN];
        for (auto& [seat, member] : controls) {
            if (eden_room_m3_seal_voter_roster(member.control, h.cohort, h.voter, frame) != EDEN_DHT_OK ||
                !Send(seat, frame, sizeof(frame))) {
                Fail(hub, "cohort not sent");
                return;
            }
        }
        Ballot ballot{};
        if (eden_room_m3_lease_begin(h.voter, h.cohort, h.term, 1, now, &RoomAbi::OsEntropy, nullptr, &h.attempt,
                                     h.request.data()) != EDEN_DHT_OK ||
            eden_room_m3_lease_reference(h.request.data(), h.request_digest.data()) != EDEN_DHT_OK ||
            eden_room_m3_lease_vote(h.voter, h.cohort, now, h.request.data(), ballot.data()) != EDEN_DHT_OK) {
            Fail(hub, "lease not begun");
            return;
        }
        h.lease_ballots[creator_id] = ballot;
        for (auto& [seat, member] : controls) {
            if (!SendAuthority(seat, member.control, EDEN_ROOM_M3_REQUEST, h.request)) {
                Fail(hub, "lease request not sent");
                return;
            }
        }
        h.deadline = now + LeaseWaitMs;
        Stage(hub, HubHandOver::Leasing);
    }

    void FinishLease(CodeRoomHub& hub, std::uint64_t now) {
        auto& h = hand_over;
        const bool all = h.lease_ballots.size() == h.voters;
        if (!all && !(now >= h.deadline && h.lease_ballots.size() >= h.voters / 2 + 1)) {
            if (now >= h.deadline) {
                Fail(hub, "lease ballots missing");
            }
            return;
        }
        std::vector<Ballot> ballots;
        for (const auto& [id, ballot] : h.lease_ballots) {
            ballots.push_back(ballot);
        }
        using Ballots = const std::uint8_t (*)[EDEN_ROOM_M3_BALLOT_LEN];
        eden_room_m3_lease* lease = nullptr;
        if (eden_room_m3_lease_finish(&h.attempt, h.cohort, now, reinterpret_cast<Ballots>(ballots.data()),
                                      ballots.size(), &lease) != EDEN_DHT_OK ||
            lease == nullptr) {
            Fail(hub, "lease refused");
            return;
        }
        const auto installed = eden_room_m3_room_lease(handle, &lease, now);
        eden_room_m3_lease_stop(lease); // null once the room took it
        if (installed != EDEN_DHT_OK) {
            Fail(hub, "lease not installed");
            return;
        }
        // The live snapshot on every member's control, while this term is leased; then the term retires.
        const auto utc_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                           std::chrono::system_clock::now().time_since_epoch())
                                                           .count());
        std::uint8_t frame[EDEN_ROOM_M3_SNAPSHOT_LEN];
        for (auto& [seat, member] : controls) {
            const bool sent = eden_room_m3_seal_snapshot(handle, member.control, utc_ms, now, frame) == EDEN_DHT_OK &&
                              Send(seat, frame, sizeof(frame));
            crypto_wipe(frame, sizeof(frame));
            if (!sent) {
                Fail(hub, "snapshot not sent");
                return;
            }
        }
        if (eden_room_m3_retire(handle, h.term, now) != EDEN_DHT_OK) {
            Fail(hub, "term not retired");
            return;
        }
        h.deadline = now + RemovalWaitMs;
        Stage(hub, HubHandOver::Retired);
    }

    void ProposeRemoval(CodeRoomHub& hub, std::uint64_t now) {
        auto& h = hand_over;
        if (h.next == nullptr && eden_room_m3_roster_open(h.room.data(), h.generation + 1, h.guests.data(),
                                                          h.guests.size(), &h.next) != EDEN_DHT_OK) {
            Fail(hub, "next cohort not opened");
            return;
        }
        Ballot ballot{};
        if (eden_room_m3_transition_vote(h.voter, h.cohort, h.next, now, ballot.data()) != EDEN_DHT_OK) {
            if (now >= h.deadline) {
                Fail(hub, "removal not signed");
            }
            return; // the lease vote is still held
        }
        if (eden_room_m3_transition_reference(h.cohort, h.next, h.transition_digest.data()) != EDEN_DHT_OK) {
            Fail(hub, "removal has no reference");
            return;
        }
        h.transition_ballots[creator_id] = ballot;
        // EDAE 4: the prior generation (BE64), the count, then member[16] and key[32] per guest, ascending.
        std::vector<std::uint8_t> body(9 + h.guests.size() * 48);
        for (int i = 0; i < 8; ++i) {
            body[i] = static_cast<std::uint8_t>(h.generation >> (56 - 8 * i));
        }
        body[8] = static_cast<std::uint8_t>(h.guests.size());
        for (std::size_t i = 0; i < h.guests.size(); ++i) {
            std::copy(std::begin(h.guests[i].member), std::end(h.guests[i].member), body.begin() + 9 + 48 * i);
            std::copy(std::begin(h.guests[i].verification_key), std::end(h.guests[i].verification_key),
                      body.begin() + 9 + 48 * i + 16);
        }
        for (auto& [seat, member] : controls) {
#ifdef EDEN_P2P_PLANNED_FIXTURES
            if (h.planned && options.allow_loopback && options.test_removal_proposal) {
                auto malformed = body;
                options.test_removal_proposal(malformed);
                SendAuthority(seat, member.control, EDEN_ROOM_M3_TRANSITION_PROPOSAL, malformed);
            }
#endif
            if (!SendAuthority(seat, member.control, EDEN_ROOM_M3_TRANSITION_PROPOSAL, body)) {
                Fail(hub, "removal not proposed");
                return;
            }
        }
        h.deadline = now + RemovalWaitMs;
        Step(hub, HubHandOver::Removing);
    }

    void FinishRemoval(CodeRoomHub& hub, std::uint64_t now) {
        auto& h = hand_over;
        const std::size_t old_quorum = h.voters / 2 + 1;
        const std::size_t new_quorum = h.guests.size() / 2 + 1;
        const std::size_t from_guests = h.transition_ballots.size() - (h.transition_ballots.contains(creator_id) ? 1 : 0);
        const bool all = h.transition_ballots.size() == h.voters;
        if (!all && !(now >= h.deadline && h.transition_ballots.size() >= old_quorum && from_guests >= new_quorum)) {
            if (now >= h.deadline) {
                Fail(hub, "removal ballots missing");
            }
            return;
        }
        // EDAE 6: digest, cohort (0 old, 1 new), count, then that many ballots in member order: a majority each.
        const auto half = [&](std::uint8_t which, std::size_t quorum) {
            std::vector<std::uint8_t> body(h.transition_digest.begin(), h.transition_digest.end());
            body.push_back(which);
            body.push_back(static_cast<std::uint8_t>(quorum));
            std::size_t taken = 0;
            for (const auto& [id, ballot] : h.transition_ballots) {
                if (taken == quorum) {
                    break;
                }
                if (which == 1 && id == creator_id) {
                    continue;
                }
                body.insert(body.end(), ballot.begin(), ballot.end());
                ++taken;
            }
            return body;
        };
        const auto old_half = half(0, old_quorum);
        const auto new_half = half(1, new_quorum);
        for (auto& [seat, member] : controls) {
            if (!SendAuthority(seat, member.control, EDEN_ROOM_M3_TRANSITION_CERTIFICATE, old_half) ||
                !SendAuthority(seat, member.control, EDEN_ROOM_M3_TRANSITION_CERTIFICATE, new_half)) {
                Fail(hub, "removal certificate not sent");
                return;
            }
        }
        Step(hub, HubHandOver::Removed);
    }

    /// A guest's EDAE message on its own control: a ballot counts only from the member that signed it, for the
    /// open request or transition, and once.
    void OnAuthority(CodeRoomHub& hub, MemberControl& member, std::span<const std::uint8_t> frame) {
#ifdef EDEN_P2P_ROOM_RELAY
        if (OnRelayReach(hub, member, frame)) {
            return; // a member's answer to the open relay collection
        }
#endif
#ifdef EDEN_P2P_ROOM_PLANNED
        // A survivor's reachability report (EDAE 10) goes to the collector before the generic opener.
        if (hub.hand_over.load() == HubHandOver::Collecting && planned.reports != nullptr &&
            eden_room_m3b_collection_accept(planned.reports, member.control, frame.data(), frame.size()) ==
                EDEN_DHT_OK) {
            planned.reported.insert(IdOf(member.info));
            Trace("reachability report accepted count=" + std::to_string(planned.reported.size()));
            return;
        }
        // A survivor's old-control Installed report (EDAE 13) goes to planned_survivors' collector, once each.
        if (hub.hand_over.load() == HubHandOver::Prepared && planned.installed != nullptr &&
            !planned.installed_from.contains(IdOf(member.info)) &&
            eden_room_m3b_installed_accept(planned.installed, member.control, frame.data(), frame.size()) ==
                EDEN_DHT_OK) {
            planned.installed_from.insert(IdOf(member.info));
            Trace("installed report accepted count=" + std::to_string(planned.installed_from.size()));
            return;
        }
#endif
        std::uint8_t plain[EDEN_ROOM_M3_AUTHORITY_MAX];
        std::size_t length = 0;
        if (eden_room_m3_control_open(member.control, frame.data(), frame.size(), plain, &length) != EDEN_DHT_OK ||
            length < EDEN_ROOM_M3_AUTHORITY_HEADER) {
            Trace("authority frame refused");
            return;
        }
        const auto kind = eden_room_m3_authority_kind(plain, length);
        const std::span<const std::uint8_t> body{plain + EDEN_ROOM_M3_AUTHORITY_HEADER,
                                                 length - EDEN_ROOM_M3_AUTHORITY_HEADER};
        const auto id = IdOf(member.info);
        const bool signed_by_sender = body.size() == 32 + EDEN_ROOM_M3_BALLOT_LEN &&
                                      std::equal(id.begin(), id.end(), body.begin() + 32);
        auto stage = hub.hand_over.load();
        const bool planned_removal = stage == HubHandOver::PlannedRetired && hand_over.planned;
        if (planned_removal) {
            stage = hand_over.step; // the planned joint removal runs on M3a's messages while the hub stays fenced
        }
        const auto take = [&](const std::array<std::uint8_t, 32>& digest, std::map<MemberId, Ballot>& into) {
            if (!signed_by_sender || !std::equal(digest.begin(), digest.end(), body.begin()) || into.contains(id)) {
                return false;
            }
            std::copy(body.begin() + 32, body.end(), into[id].begin());
            return true;
        };
        bool taken = false;
        if (kind == EDEN_ROOM_M3_LEASE_VOTE && stage == HubHandOver::Leasing) {
            taken = take(hand_over.request_digest, hand_over.lease_ballots);
        } else if (kind == EDEN_ROOM_M3_TRANSITION_VOTE && stage == HubHandOver::Removing) {
            taken = take(hand_over.transition_digest, hand_over.transition_ballots);
        } else if (kind == EDEN_ROOM_M3_SUCCESSOR_ATTACHED && stage == HubHandOver::Removed && body.size() == 32 &&
                   std::any_of(hand_over.guests.begin(), hand_over.guests.end(), [&](const auto& guest) {
                       return std::equal(id.begin(), id.end(), std::begin(guest.member));
                   })) {
            // Only a member that stays reports it: the next term's request digest, which grants nothing here.
            std::copy(body.begin(), body.end(), hand_over.successor_digest.begin());
            taken = true;
#ifdef EDEN_P2P_ROOM_PLANNED
            if (planned_removal) {
                // The successor activated and a survivor followed it: this worker's retired control may end.
                const auto finished = eden_room_m3b_finish_retired_control(handle);
                Trace("planned retired control finished rc=" + std::to_string(finished));
            }
#endif
            Stage(hub, HubHandOver::Attached);
        }
        if (!taken) {
            Trace("authority message ignored kind=" + std::to_string(kind));
        }
        crypto_wipe(plain, sizeof(plain));
    }

    // --- a successor's room: the staying guests come back --------------------------------------------------------
    //
    // The adapter restored a seat per staying guest at its proved tuple, with a control rekeyed for the new term and
    // the guest's snapshot address. On a connection from that tuple the room greets it right behind the challenge
    // (EDMI 1, then EDMI 4, sealed for that seat only); the guest answers with its voting key and EDAE 7 naming the
    // lease request it followed (ControlBefore), and only then may it join, at its kept address and no other. Its
    // seat is already active in the adapter, so the commit takes the restored control instead of a granted one. A
    // seat nobody returns to within 20 s is released and the others get the corrected roster.

    struct ReturningMember {
        eden_room_m2_control* control = nullptr;
        eden_room_m2_member_info info{};
        std::array<std::uint8_t, 4> address{};
        Endpoint peer;
        std::optional<eden_room_m3_voter_info> voter;
        std::optional<Network::CodeRoomChallenge> key_connection;
        bool reported = false;
    };
    bool restored = false;
    std::shared_ptr<void> recovery_owner; ///< The predecessor guest's recovery owner for this socket (kept only).
    std::map<std::uint64_t, ReturningMember> returning_members;
    std::set<std::uint64_t> returned; ///< Committed back, its Joined not yet seen.
    std::array<std::uint8_t, 4> creator_address{};
    std::array<std::uint8_t, 32> followed_digest{};
    std::uint64_t return_deadline = 0;

    std::pair<std::uint64_t, ReturningMember*> ReturningAt(const Endpoint& peer) {
        for (auto& [seat, member] : returning_members) {
            if (member.peer == peer) {
                return {seat, &member};
            }
        }
        return {0, nullptr};
    }

    /// The roster and map for one returning member, sealed on its restored control (empty when either fails).
    std::vector<std::vector<std::uint8_t>> Greet(ReturningMember& member) {
        eden_room_m2_roster_info roster{};
        eden_room_m2_roster_addresses map{};
        bool mapped = false;
        if (BuildRoster(roster, map, mapped) == 0 || !mapped) {
            Trace("returning member not greeted: no complete roster");
            return {};
        }
#ifdef EDEN_P2P_ROOM_RELAY
        RelayRoster(roster); // a successor's members open this roster: its pool goes with it
#endif
        std::vector<std::vector<std::uint8_t>> frames;
        std::uint8_t frame[512];
        const auto n = eden_room_m2_seal_roster(member.control, &roster, frame, sizeof(frame));
        if (n != 0) {
            frames.emplace_back(frame, frame + n);
            const auto m = eden_room_m2_seal_addresses(member.control, &map, frame, sizeof(frame));
            if (m != 0) {
                frames.emplace_back(frame, frame + m);
                return frames;
            }
        }
        Trace("returning member not greeted: not sealed");
        return {};
    }

    void OnReturningControl(ReturningMember& member, const Network::CodeRoomChallenge& challenge, std::span<const std::uint8_t> frame) {
        if (frame.size() == EDEN_ROOM_M3_VOTER_KEY_LEN && frame[5] == VoterKeyKind) {
            eden_room_m3_voter_info info{};
            if (!member.voter && eden_room_m3_open_voter_key(member.control, frame.data(), &info) == EDEN_DHT_OK &&
                std::equal(std::begin(info.member), std::end(info.member), std::begin(member.info.member))) {
                member.voter = info;
                member.key_connection = challenge;
            }
            return;
        }
        if (frame[5] != AuthorityKind || member.reported || member.key_connection != challenge) {
            return;
        }
        std::uint8_t plain[EDEN_ROOM_M3_AUTHORITY_MAX];
        std::size_t length = 0;
        if (eden_room_m3_control_open(member.control, frame.data(), frame.size(), plain, &length) == EDEN_DHT_OK &&
            length == EDEN_ROOM_M3_AUTHORITY_HEADER + followed_digest.size() &&
            eden_room_m3_authority_kind(plain, length) == EDEN_ROOM_M3_SUCCESSOR_ATTACHED &&
            std::equal(followed_digest.begin(), followed_digest.end(), plain + EDEN_ROOM_M3_AUTHORITY_HEADER)) {
            member.reported = true;
            Trace("a staying guest reported the lease it followed");
        } else {
            Trace("returning report refused");
        }
        crypto_wipe(plain, sizeof(plain));
    }

    /// The preferred room address in a Join's authenticated fields (nickname length and bytes, address, version).
    static std::optional<std::array<std::uint8_t, 4>> JoinAddress(std::span<const std::uint8_t> fields) {
        if (fields.size() < 4) {
            return std::nullopt;
        }
        const std::size_t name = (std::size_t{fields[0]} << 24) | (std::size_t{fields[1]} << 16) |
                                 (std::size_t{fields[2]} << 8) | fields[3];
        if (fields.size() != 4 + name + 4 + 4) {
            return std::nullopt;
        }
        return std::array<std::uint8_t, 4>{fields[4 + name], fields[5 + name], fields[6 + name], fields[7 + name]};
    }

    void SweepReturning(CodeRoomHub& hub, std::uint64_t now) {
        if (returning_members.empty() || now < return_deadline) {
            return;
        }
        for (auto& [seat, member] : returning_members) {
            (void)eden_room_m1_seat(handle, seat, SeatRelease, now);
            seats.erase(seat);
            eden_room_m2_control_stop(member.control);
        }
        Trace("staying guests not back within 20 s: " + std::to_string(returning_members.size()) + " released");
        returning_members.clear();
        hub.returning.store(0);
        SendRosters();
    }

    void StopReturning() {
        for (auto& [seat, member] : returning_members) {
            eden_room_m2_control_stop(member.control);
        }
        returning_members.clear();
    }
#endif

    std::thread helper;
    bool work_running = false;
    std::atomic<bool> work_done{false};
    eden_room_m1_completed_work* completed = nullptr; ///< Written by the helper before work_done.
};

CodeRoomHub::CodeRoomHub(std::unique_ptr<Impl> impl_) : impl{std::move(impl_)} {}

CodeRoomHub::~CodeRoomHub() = default;

std::optional<CodeRoomHub::Opened> CodeRoomHub::Open(const SessionOptions& options,
                                                     std::shared_ptr<StepTimeline> timeline,
                                                     Failure& failure) {
    auto impl = std::make_unique<Impl>(options, timeline);
    auto password = MakeCreatorPassword();
    if (!password) {
        failure = Failure::NoRandomness;
        return std::nullopt;
    }
#ifdef EDEN_P2P_ROOM_M2
    if (!OsRandomBytes(impl->creator_id.data(), impl->creator_id.size()) ||
        impl->creator_id == std::array<std::uint8_t, 16>{}) {
        failure = Failure::NoRandomness;
        return std::nullopt;
    }
#endif

    eden_room_m1_host_config config{};
    config.version = EDEN_ROOM_M1;
    config.size = sizeof(config);
    config.common.version = EDEN_ROOM_V3;
    config.common.size = sizeof(config.common);
    config.common.host = 1;
    config.common.entropy = &RoomAbi::OsEntropy;
    config.common.entropy_context = nullptr;
    const std::uint16_t port = RoomAbi::ConfigureLan(config.common, options, true);
    impl->lan_follow = RoomAbi::FollowLan(config.common, options);
    std::uint32_t room_capacity = HubCapacity;
#ifdef EDEN_P2P_PLANNED_FIXTURES
    if (options.test_room_capacity != 0) {
        room_capacity = options.test_room_capacity; // test builds only
    }
#endif
    config.capacity = room_capacity;
    config.send = &Impl::Send;
    config.send_context = impl.get();

    // Eden binds the socket and keeps it for the room; the adapter only sends on it and is fed what arrives.
    const std::uint32_t bind_ip = options.allow_loopback ? LoopbackIpv4 : 0u;
    std::uint16_t bound = 0;
    impl->native = BindUdp(bind_ip, port, bound);
    const char* const port_class = port == 0 ? "os" : "set";
    if (impl->native == InvalidNative) {
        failure = Failure::SocketError;
        return std::nullopt;
    }
    Network::AdoptedSocket socket{static_cast<Network::AdoptedSocket::Native>(impl->native)};
    config.common.bind = ToAbi(Endpoint{bind_ip, bound});

    impl->resolver.Start(options.bootstrap_nodes, options.bootstrap_dns_timeout_ms);
    impl->open_offset = timeline->Elapsed();
    const auto rc = eden_room_m1_open_host(&config, nullptr, 0, UtcSeconds(), impl->clock(), &impl->handle);
    if (rc != EDEN_DHT_OK || impl->handle == nullptr) {
        impl->Trace("open rc=" + std::to_string(rc));
        impl->handle = nullptr;
        impl->native = InvalidNative; // closed once by `socket`
        failure = Failure::SocketError;
        return std::nullopt;
    }
#ifdef EDEN_P2P_ROOM_ROUTING
    // 0.3.2 (R1224): the creator's host offers in-room routing too, before the first tick; without it bit 2 is never
    // agreed and no seat's control is routing-capable (reports stay v1, nothing is granted).
    if (const auto not_offered = RoomAbi::OfferRoomRouting(impl->handle, options); !not_offered.empty()) {
        impl->Trace(not_offered);
        impl->options.member_admission = false; // a refused offer: this room runs the exact 0.3.1 calls
        impl->options.outside_admission = false;
    }
#ifdef EDEN_P2P_VOLUNTEER
    // 0.3.2: a standby ticket with one volunteer and outside seats (needs member admission; counted when refused, and
    // then the room runs member admission alone, exactly as without it).
    if (const auto not_outside = RoomAbi::OfferOutsideAdmission(impl->handle, impl->options); !not_outside.empty()) {
        impl->Trace(not_outside);
        impl->options.outside_admission = false;
    }
#endif
#endif
#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
    impl->local_reports_enabled = RoomAbi::LocalPairReportsEnabled && options.same_nat_path &&
                                 !options.allow_loopback &&
                                 eden_room_enable_local_reports(impl->handle) == EDEN_DHT_OK;
#endif
    timeline->MarkAt("open", impl->open_offset, "caller");
    timeline->MarkAt(std::string{"port_"} + port_class, impl->open_offset, "caller");
    impl->DrainMarks();
    impl->routing.Begin(impl->handle, UtcSeconds()); // before the first tick
    impl->Trace(std::string{"open capacity="} + std::to_string(room_capacity) +
                " lan=" + std::to_string(config.common.use_lan) + " port=" + port_class);
#ifdef EDEN_P2P_ROOM_M3
    impl->CertifyGenesis(); // before the room can reserve its first seat
#endif

    std::shared_ptr<CodeRoomHub> hub{new CodeRoomHub(std::move(impl))};
    hub->creator_password = std::move(*password);
    hub->capacity = room_capacity;
    hub->local_port = bound;
    {
        std::lock_guard lock{hub->snapshot_mutex};
        hub->display.state = CodeDisplay::State::Refreshing;
        hub->seats.capacity = room_capacity;
    }
    Opened opened;
    opened.hub = std::move(hub);
    opened.socket = std::move(socket);
    opened.local_port = bound;
    return opened;
}

Network::RawIntercept CodeRoomHub::MakeIntercept() {
    Network::RawIntercept hook;
    hook.on_datagram = &CodeRoomHub::OnDatagram;
    hook.on_idle = &CodeRoomHub::OnIdle;
    hook.on_spare = &CodeRoomHub::OnSpare;
#ifdef EDEN_P2P_MEMBER_ADMISSION
    hook.on_tunnel = &CodeRoomHub::OnTunnel;
#endif
    hook.context = shared_from_this();
    return hook;
}

CodeDisplay CodeRoomHub::Display() const {
    std::lock_guard lock{snapshot_mutex};
    if (display.HasCode() && reopen_requested.load()) {
        return {.state = CodeDisplay::State::Refreshing};
    }
    return display;
}

/// The core gives no new code on request for 10 s after one appeared (it shows each for 300 s).
static bool MayReplace(const CodeDisplay& shown) {
    return shown.HasCode() && shown.remaining_seconds.value_or(0) <= 290;
}

bool CodeRoomHub::CanRequestCode() const {
    return !successor_room && (Admission() == HubAdmission::Ended || MayReplace(Display()));
}

HubSeats CodeRoomHub::Seats() const {
    std::lock_guard lock{snapshot_mutex};
    return seats;
}

bool CodeRoomHub::OnDatagram(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                             std::size_t size, const std::uint8_t** /*reply*/,
                             std::size_t* /*reply_size*/) noexcept {
    auto* self = static_cast<CodeRoomHub*>(context);
    auto& impl = *self->impl;
    const Endpoint from{ip, port};
#ifdef EDEN_P2P_PLANNED_FIXTURES
    if (impl.options.allow_loopback && impl.options.test_drop_peer && impl.options.test_drop_peer(from)) {
        impl.Trace("test drop: the room's socket received " + std::to_string(size) + " B " + Impl::Head(data, size));
        return true; // test builds: this peer reaches the room only through a member
    }
#endif
    // Every datagram goes to the adapter first: rendezvous, DHT and Grant traffic never reach ENet, and a full
    // inbox reports CONSUMED, never NOT_MINE.
    std::uint32_t disposition = EDEN_ROOM_M1_NOT_MINE;
    if (eden_room_m1_ingest(impl.handle, ToAbi(from), data, size, &disposition) != EDEN_DHT_OK ||
        disposition != EDEN_ROOM_M1_NOT_MINE) {
        return true;
    }
#ifdef EDEN_P2P_CREATOR_LINKS
    // R1250 A: probes and pair frames of the creator's own pairs share the seat's exact tuple (never an ENet header).
    if (impl.creator_pairs && impl.creator_pairs->OnRoomDatagram(from, std::span<const std::uint8_t>{data, size})) {
        impl.FlushCreatorDatagrams(); // its answers (probe replies, acknowledgements), outside its lock
        return true;
    }
#endif
    // Transport traffic: only an attaching or active seat's exact tuple, or the creator over loopback (its exact
    // tuple is registered before CONNECT).
    if (impl.FindRoute(from) != nullptr || impl.CarrierRoute(from)) {
        return false;
    }
    if (ip == LoopbackIpv4) {
        const std::uint64_t bound = self->creator_tuple.load();
        return bound == 0 || bound != CreatorKey(ip, port);
    }
    return true;
}

bool CodeRoomHub::CarriedSeats() {
#ifdef EDEN_P2P_MEMBER_ADMISSION
    // R1284 2: while member admission is on, so a forgotten carried seat's ENet still meets the swallow.
    return impl->options.member_admission || !impl->carried.empty();
#else
    return false;
#endif
}

int CodeRoomHub::CarriedSend(std::uintptr_t socket_native, std::uint32_t ip, std::uint16_t port,
                             const std::uint8_t* data, std::size_t size) {
#ifdef EDEN_P2P_MEMBER_ADMISSION
    return impl->CarriedSend(socket_native, ip, port, data, size);
#else
    (void)socket_native;
    (void)ip;
    (void)port;
    (void)data;
    (void)size;
    return -2;
#endif
}

bool CodeRoomHub::AdmitGameCopy(const Network::CodeRoomTuple& to, std::size_t bytes) {
#ifdef EDEN_P2P_MEMBER_ADMISSION
    return impl->AdmitGameCopy(to.ipv4, to.port, bytes);
#else
    (void)to;
    (void)bytes;
    return true;
#endif
}

CodeRoomHub::MemberAdmissionCounts CodeRoomHub::MemberAdmission() const {
    MemberAdmissionCounts c;
#ifdef EDEN_P2P_MEMBER_ADMISSION
    const auto& a = impl->admission_counts;
    c.game_admitted = a.game_admitted.load();
    c.game_dropped = a.game_dropped.load();
    c.game_dropped_bytes = a.game_dropped_bytes.load();
    c.nominations = a.nominations.load();
    c.nominations_refused = a.nominations_refused.load();
    c.flights = a.flights.load();
    c.flights_refused = a.flights_refused.load();
    c.submitted = a.submitted.load();
    c.submit_refused = a.submit_refused.load();
    c.carried_attachments = a.carried_attachments.load();
    c.carried_committed = a.carried_committed.load();
    c.carried_refused = a.carried_refused.load();
    c.sealed = a.sealed.load();
    c.seal_refused = a.seal_refused.load();
    c.sent_bytes = a.sent_bytes.load();
    c.opened = a.opened.load();
    c.open_unmatched = a.open_unmatched.load();
    c.received_bytes = a.received_bytes.load();
    c.synthetic_swallowed = a.synthetic_swallowed.load();
    c.open_consumed = a.open_consumed.load();
    c.nomination_resent = a.nomination_resent.load();
    c.nomination_held_over = a.nomination_held_over.load();
    c.service_refused = a.service_refused.load();
    c.outside_attachments = a.outside_attachments.load();
    c.outside_committed = a.outside_committed.load();
    c.outside_refused = a.outside_refused.load();
    c.outside_sealed = a.outside_sealed.load();
    c.outside_seal_refused = a.outside_seal_refused.load();
    c.outside_opened = a.outside_opened.load();
    c.outside_open_refused = a.outside_open_refused.load();
    c.outside_renewals_sent = a.outside_renewals_sent.load();
    c.outside_renewal_refused = a.outside_renewal_refused.load();
    c.outside_renewal_acks = a.outside_renewal_acks.load();
    c.outside_service_refused = a.outside_service_refused.load();
#endif
    return c;
}

int CodeRoomHub::OnTunnel(void* context, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                          std::size_t size, std::uint8_t* out, std::size_t out_capacity, std::size_t* written,
                          std::uint32_t* from_ip, std::uint16_t* from_port) noexcept {
#ifdef EDEN_P2P_MEMBER_ADMISSION
    auto* self = static_cast<CodeRoomHub*>(context);
#ifdef EDEN_P2P_PLANNED_FIXTURES
    // Test builds: a dropped peer reaches nothing in the room, this tunnel step included (OnDatagram has the same
    // check, but runs after it). Without it the dead tuple's seat-path frames (the seat's own direct proof and its
    // resends) still reached the core, which then counted the seat as heard and turned its resume proofs away.
    if (auto& impl = *self->impl; impl.options.allow_loopback && impl.options.test_drop_peer &&
                                  impl.options.test_drop_peer(Endpoint{ip, port})) {
        impl.Trace("test drop: the room's tunnel step received " + std::to_string(size) + " B " +
                   Impl::Head(data, size));
        return 0;
    }
#endif
    return self->impl->CarriedOpen(ip, port, data, size, out, out_capacity, written, from_ip, from_port);
#else
    (void)context, (void)ip, (void)port, (void)data, (void)size, (void)out, (void)out_capacity, (void)written;
    (void)from_ip, (void)from_port;
    return -1;
#endif
}
void CodeRoomHub::CreatorBound(const Network::CodeRoomTuple& tuple) {
    creator_tuple.store(CreatorKey(tuple.ipv4, tuple.port));
}

std::shared_ptr<CodeRoomPairs> CodeRoomHub::CreatorEngine() const {
#ifdef EDEN_P2P_CREATOR_LINKS
    std::lock_guard lock{impl->creator_mutex};
    return impl->creator_pairs;
#else
    return nullptr;
#endif
}

void CodeRoomHub::AttachCreatorMember(
    std::function<bool(std::span<const std::uint8_t>)> deliver,
    std::function<bool(std::span<const std::vector<std::uint8_t>>, std::size_t)> room) {
#ifdef EDEN_P2P_CREATOR_LINKS
    std::lock_guard lock{impl->creator_mutex};
    impl->creator_deliver = std::move(deliver);
    impl->creator_room = std::move(room);
#else
    (void)deliver;
    (void)room;
#endif
}

void CodeRoomHub::OnSpare(void* context, Network::RawIntercept::Spare& out) noexcept {
#ifdef EDEN_P2P_CREATOR_LINKS
    auto* self = static_cast<CodeRoomHub*>(context);
    std::shared_ptr<CreatorPairs> engine;
    {
        std::lock_guard lock{self->impl->creator_mutex};
        engine = self->impl->creator_pairs;
    }
    if (engine) {
        engine->OnHubSpare(out); // fills `out` under the engine's lock; the room sends it after this returns
    }
#ifdef EDEN_P2P_PLANNED_FIXTURES
    auto& d = *self->impl;
    if (out.size != 0 && out.size <= out.bytes.size() && d.options.allow_loopback && d.options.test_creator_datagram) {
        // Test builds: the fixture's wire carries the creator's datagrams in place of the room socket.
        d.CreatorDatagram(Endpoint{out.ip, out.port},
                          std::vector<std::uint8_t>(out.bytes.begin(), out.bytes.begin() + out.size));
        out.size = 0;
    }
#endif
#else
    (void)context;
    (void)out;
#endif
}

void CodeRoomHub::FlushCreatorDatagrams() {
#ifdef EDEN_P2P_CREATOR_LINKS
    impl->FlushCreatorDatagrams();
#endif
}

void CodeRoomHub::CreatorDatagram(const Endpoint& from, std::span<const std::uint8_t> data) {
#if defined(EDEN_P2P_CREATOR_LINKS) && defined(EDEN_P2P_PLANNED_FIXTURES)
    std::shared_ptr<CreatorPairs> engine;
    {
        std::lock_guard lock{impl->creator_mutex};
        engine = impl->creator_pairs;
    }
    if (engine && impl->options.allow_loopback && impl->options.test_creator_datagram) {
        (void)engine->OnRoomDatagram(from, data); // test builds only: the fixture's wire in place of the socket
        impl->FlushCreatorDatagrams();
    }
#else
    (void)from;
    (void)data;
#endif
}

void CodeRoomHub::OnIdle(void* context) noexcept {
    auto* self = static_cast<CodeRoomHub*>(context);
    auto& impl = *self->impl;
    const std::uint64_t now = impl.clock();
    const std::uint64_t utc = UtcSeconds();

    impl.SeedFromResolver();
    // Only while somebody can join by the code (the pass before this one says so).
    if (RoomAbi::LookAtLan(impl.handle, impl.lan_follow, impl.admission_open)) {
        impl.Trace("lan address changed"); // never the address
    }
    eden_room_v3_poll polled{};
    const auto rc = eden_room_v3_tick(impl.handle, utc, now, &polled);
    impl.DrainMarks();
    // FULL decisions are copied out here and logged at the end of the pass, once the snapshot lock is released.
    std::vector<eden_room_v3_room_full> full;
    RoomAbi::DrainRoomFull(impl.handle, full);
    (void)impl.routing.ObserveProgressFlags(polled.progress_flags);

    // Granted seats on their way in.
    eden_room_m1_attachment attachment{};
    while (eden_room_m1_next_attachment(impl.handle, &attachment) == EDEN_DHT_OK) {
        if (self->successor_room && !impl.seats.contains(attachment.seat)) {
            // A handed-over room admits nobody new (Ruling 710): an inherited invite may still be answered while
            // the taker's lease holds, but its grant gets no route here and lapses at its attach deadline.
            impl.Trace("successor: a new player's attachment refused");
            continue;
        }
        impl.seats[attachment.seat] = Impl::Seat{FromAbi(attachment.peer), false};
    }
#ifdef EDEN_P2P_MEMBER_ADMISSION
    if (impl.options.member_admission && !self->successor_room && impl.link != nullptr) {
        // 0.3.2: nominations (none once a transfer started, Rulings 1285 4 B / 1289 C6), carriers' service, carried
        // seats on their way in.
        impl.ServiceAdmission(utc, now, NominatesDuring(self->hand_over.load()));
#ifdef EDEN_P2P_VOLUNTEER
        if (impl.options.outside_admission) {
            impl.ServiceOutside(now); // 0.3.2: the volunteer ticket's refresh, outside seats and their leases
        }
#endif
    }
#endif
#ifdef EDEN_P2P_MEMBER_ADMISSION
    // Row 8: a seat whose path came back resends its pending reliable data at once.
    if (impl.options.member_admission && impl.link != nullptr) {
        std::uint64_t restored = 0;
        while (eden_room_m3c_take_path_restored(impl.handle, &restored) == EDEN_DHT_OK) {
            impl.link->ResendNow(restored);
        }
    }
#endif
    // A grant whose attach deadline passed is gone; the room then disconnects its connection.
    for (auto it = impl.seats.begin(); it != impl.seats.end();) {
        if (!it->second.member && eden_room_m1_seat(impl.handle, it->first, SeatCheck, now) != EDEN_DHT_OK) {
#ifdef EDEN_P2P_MEMBER_ADMISSION
            impl.ForgetCarried(it->first);
#endif
            it = impl.seats.erase(it);
        } else {
            ++it;
        }
    }

    // Admission ends with the code's lifetime or a close; the room and its members carry on.
    // Full (including reservations) is transient. Only actual expiry permits a new code.
    // The leased flow's successor never shows a code, publishes, rotates or reopens (Ruling 710); a planned
    // successor admits as any coordinator (Ruling 851).
    const bool open = !self->successor_room && rc == EDEN_DHT_OK && polled.availability <= 1;
    if (open != impl.admission_open) {
        impl.admission_open = open;
        impl.Trace(std::string{"admission "} + (open ? "open" : "ended") +
                   " availability=" + std::to_string(polled.availability));
        self->admission = open ? HubAdmission::Open : HubAdmission::Ended;
    }
    const bool asked = self->reopen_requested.load();
    bool reopen = asked && rc == EDEN_DHT_OK && polled.availability == 2;
#ifdef EDEN_P2P_ROOM_M2
    reopen = reopen && !impl.frozen;
#endif
    if (!self->successor_room) {
        impl.ServiceHostWork(reopen, utc, now);
    }
#ifdef EDEN_P2P_ROOM_M3
    impl.ServiceCertification(*self, now);
    impl.ServiceHandsOn(*self);
    impl.ServiceHandOver(*self, now);
    impl.SweepReturning(*self, now);
#endif
#ifdef EDEN_P2P_ROOM_RELAY
    impl.ServiceRelay(*self, now);
#endif
#ifdef EDEN_P2P_CREATOR_LINKS
    // R1250 A: the creator's own pairs' timers, then what they put on the hub path (on this, the room's thread).
    if (impl.creator_pairs) {
        const auto stage = self->hand_over.load();
        impl.creator_pairs->SetHandOver(!(stage == HubHandOver::None || stage == HubHandOver::Refused ||
                                          stage == HubHandOver::Cancelled)); // contract 4.8
        impl.creator_pairs->OnHubIdle();
        impl.SendCreatorRelays(*self);
        impl.ServiceCreatorReleases(*self, now); // the routes it gave up in that pass
        impl.FlushCreatorDatagrams();
    }
#endif

    CodeDisplay shown_now;
    if (open) {
        eden_room_v3_display_state shown{};
        if (eden_room_v3_display(impl.handle, &shown) == EDEN_DHT_OK) {
            shown_now = CodeDisplayFromWorker(shown.state, shown.remaining_seconds,
                                              std::span<const std::uint8_t, 8>{shown.code});
            crypto_wipe(shown.code, sizeof(shown.code));
        }
    }
    // The code is still valid: the core brings its timed renewal forward, or refuses while somebody is joining with
    // the code; then it is asked again on the next pass.
    bool waiting = false;
    if (asked && MayReplace(shown_now)) {
        waiting = eden_room_v3_request_new_code(impl.handle) != EDEN_DHT_OK;
        shown_now = {.state = CodeDisplay::State::Refreshing};
    }
    eden_room_m1_seats counted{};
    const bool have_seats = eden_room_m1_occupancy(impl.handle, now, &counted) == EDEN_DHT_OK;
    {
        std::lock_guard lock{self->snapshot_mutex};
        self->display = std::move(shown_now);
        if (asked && !waiting) {
            self->reopen_requested = false;
        }
        if (have_seats) {
            self->seats = HubSeats{counted.capacity, counted.reserved, counted.attaching, counted.members};
#ifdef EDEN_P2P_ROOM_M3
            // The adapter reserves restored routes as active. They do not count as Joined on this transport yet.
            const auto pending = static_cast<std::uint32_t>(impl.returning_members.size());
            if (pending < self->seats.members) {
                self->seats.members -= pending;
                self->seats.attaching += pending;
            }
#endif
        }
    }
    RoomAbi::LogRoomFull(full);
}

bool CodeRoomHub::RouteAllowed(const Network::CodeRoomTuple& tuple) {
    return impl->FindRoute(Endpoint{tuple.ipv4, tuple.port}) != nullptr;
}

std::optional<std::uint64_t> CodeRoomHub::VerifyJoin(const Network::CodeRoomTuple& tuple,
                                                     const Network::CodeRoomChallenge& challenge,
                                                     std::span<const std::uint8_t> join_fields,
                                                     const Network::CodeRoomProof& proof) {
    return VerifyJoinWithReport(tuple, challenge, join_fields, proof, 0);
}

std::optional<std::uint64_t> CodeRoomHub::VerifyJoinWithReport(const Network::CodeRoomTuple& tuple,
                                                               const Network::CodeRoomChallenge& challenge,
                                                               std::span<const std::uint8_t> join_fields,
                                                               const Network::CodeRoomProof& proof,
                                                               std::size_t report_size) {
#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
    if (report_size != 0 && !impl->local_reports_enabled) {
        return std::nullopt;
    }
#else
    if (report_size != 0) {
        return std::nullopt;
    }
#endif
    const Endpoint peer{tuple.ipv4, tuple.port};
#ifdef EDEN_P2P_ROOM_M3
    // A staying guest back from the predecessor: its seat is the adapter's restored one, proved by its report on
    // that seat's own control (the room's proof field carries nothing it needs), and it keeps its address.
    if (const auto [seat, back] = impl->ReturningAt(peer); back != nullptr) {
        const auto address = Impl::JoinAddress(join_fields);
        if (report_size != 0 || !back->reported || back->key_connection != challenge || !address ||
            *address != back->address) {
            impl->Trace(back->reported ? "returning join refused: not its address"
                                       : "returning join refused: no report");
            return std::nullopt;
        }
        return seat;
    }
#endif
    if (successor_room) {
        impl->Trace("successor: join refused, returning members only");
        return std::nullopt;
    }
#ifdef EDEN_P2P_ROOM_M2
    if (impl->frozen) {
        return std::nullopt; // a hand-over has begun
    }
#endif
    for (auto& [seat, entry] : impl->seats) {
        if (entry.member || !(entry.peer == peer)) {
            continue;
        }
        using Challenge = const std::uint8_t[16];
        using Proof = const std::uint8_t[32];
#ifdef EDEN_ROOM_LOCAL_REPORT_BYTES
        if (report_size != 0) {
            eden_dht_endpoint report{};
            if (eden_room_verify_attach_with_local_report(
                    impl->handle, seat, ToAbi(peer), impl->clock(), challenge.data(), join_fields.data(),
                    join_fields.size(), report_size, proof.data(), &report) == EDEN_DHT_OK) {
                entry.local_report = report; // Introduce only reads committed seats.
                return seat;
            }
            continue;
        }
#endif
#ifdef EDEN_P2P_MEMBER_ADMISSION
#ifdef EDEN_P2P_VOLUNTEER
        if (impl->outside.contains(seat)) {
            // An outside seat: its Join came through a volunteer's tunnel; the same proof, on the outside seat.
            if (report_size == 0 &&
                eden_room_m3b_verify_outside_attach(impl->handle, seat, impl->clock(), challenge.data(),
                                                    join_fields.data(), join_fields.size(), proof.data()) ==
                    EDEN_DHT_OK) {
                return seat;
            }
            ++impl->admission_counts.outside_refused;
            impl->Trace("admission: an outside attach refused");
            return std::nullopt;
        }
#endif
        if (impl->carried.contains(seat)) {
            // A carried seat: its Join came through a member's tunnel; the proof is checked on the carried seat.
            if (report_size == 0 &&
                eden_room_m3b_verify_carried_attach(impl->handle, seat, impl->clock(), challenge.data(), join_fields.data(),
                                                    join_fields.size(), proof.data()) == EDEN_DHT_OK) {
                return seat;
            }
            ++impl->admission_counts.carried_refused;
            impl->Trace("admission: a carried attach refused");
            return std::nullopt;
        }
#endif
        const auto rc = eden_room_m1_verify_attach(
            impl->handle, seat, ToAbi(peer), impl->clock(), reinterpret_cast<Challenge*>(challenge.data()),
            join_fields.data(), join_fields.size(), reinterpret_cast<Proof*>(proof.data()));
        if (rc == EDEN_DHT_OK) {
            return seat;
        }
        impl->Trace("attach refused rc=" + std::to_string(rc));
        return std::nullopt;
    }
    return std::nullopt;
}

bool CodeRoomHub::Commit(std::uint64_t seat) {
#ifdef EDEN_P2P_ROOM_M3
    if (const auto back = impl->returning_members.find(seat); back != impl->returning_members.end()) {
        // Active in the adapter since the restore: the member takes its restored control, already greeted with
        // this generation's roster and map.
        Impl::MemberControl member;
        member.control = back->second.control;
        member.info = back->second.info;
        member.mapped = true;
        member.voter = back->second.voter;
        if (member.voter) {
            voter_keys.fetch_add(1);
        }
        impl->controls.emplace(seat, member);
        impl->seats[seat].member = true;
        impl->returning_members.erase(back);
        impl->returned.insert(seat);
        returning.fetch_sub(1);
        impl->Trace("a staying guest is back");
        return true;
    }
#endif
    if (successor_room) {
        return false; // returning members only (Ruling 710)
    }
#ifdef EDEN_P2P_ROOM_M2
    if (impl->frozen) {
        return false; // a hand-over has begun: the live cohort is fixed
    }
#endif
    const auto it = impl->seats.find(seat);
    bool committed = false;
#ifdef EDEN_P2P_VOLUNTEER
    if (impl->outside.contains(seat)) {
        committed = it != impl->seats.end() &&
                    eden_room_m3b_commit_outside(impl->handle, seat, impl->clock()) == EDEN_DHT_OK;
        if (committed) {
            ++impl->admission_counts.outside_committed;
        } else {
            ++impl->admission_counts.outside_refused;
        }
    } else
#endif
#ifdef EDEN_P2P_MEMBER_ADMISSION
    if (impl->carried.contains(seat)) {
        committed = it != impl->seats.end() &&
                    eden_room_m3b_commit_carried(impl->handle, seat, impl->clock()) == EDEN_DHT_OK;
        if (committed) {
            ++impl->admission_counts.carried_committed;
        }
    } else
#endif
    {
        committed = it != impl->seats.end() &&
                    eden_room_m1_seat(impl->handle, seat, SeatCommit, impl->clock()) == EDEN_DHT_OK;
    }
    if (!committed) {
        return false;
    }
    it->second.member = true;
#ifdef EDEN_P2P_ROOM_M2
    // Still inside the room's commit transaction. Failure removes this unannounced member and
    // calls Release before the next service event, even if no control could be extracted.
    Impl::MemberControl member;
    const auto rc = eden_room_m2_take_control(impl->handle, seat, impl->clock(), &member.control, &member.info);
    if (rc != EDEN_DHT_OK || member.control == nullptr) {
        impl->Trace("control not taken; rejecting join");
        return false;
    }
    impl->controls.emplace(seat, member);
#endif
    return true;
}

void CodeRoomHub::Release(std::uint64_t seat) {
    if (impl->EndCarrier(seat)) {
#ifdef EDEN_P2P_MEMBER_ADMISSION
        // Its connection is gone now: until here a carried seat's ENet datagrams still went to its tunnel entry
        // (sealed or dropped), never to the synthetic address.
        impl->ForgetCarried(seat);
        impl->ForgetNomination(seat);
#endif
        return; // the seat was freed at the leave notice; only its vote carrier ended now
    }
#ifdef EDEN_P2P_ROOM_M2
    const auto entry = impl->seats.find(seat);
    bool committed = entry != impl->seats.end() && entry->second.member;
#endif
#ifdef EDEN_P2P_ROOM_M3
    impl->returned.erase(seat);
    if (const auto back = impl->returning_members.find(seat); back != impl->returning_members.end()) {
        // Verified but gone before its commit: the seat was on the roster all along, so the others learn it left.
        eden_room_m2_control_stop(back->second.control);
        impl->returning_members.erase(back);
        returning.fetch_sub(1);
        committed = true;
    }
#endif
    (void)eden_room_m1_seat(impl->handle, seat, SeatRelease, impl->clock());
    impl->seats.erase(seat);
#ifdef EDEN_P2P_MEMBER_ADMISSION
    impl->ForgetCarried(seat);
    impl->ForgetNomination(seat);
#endif
#ifdef EDEN_P2P_ROOM_M2
    // The adapter has committed the release: the remaining guests get the new roster, which revokes their pairs
    // with the departed member. Pairs between the others stay.
    if (const auto it = impl->controls.find(seat); it != impl->controls.end()) {
#ifdef EDEN_P2P_ROOM_M3
        if (it->second.voter) {
            voter_keys.fetch_sub(1);
        }
#endif
        const auto departed = Impl::IdOf(it->second.info);
        std::erase_if(impl->introduced,
                      [&](const auto& pair) { return pair.first == departed || pair.second == departed; });
#ifdef EDEN_P2P_CREATOR_LINKS
        impl->own_introduced.erase(departed); // its pair with the creator goes with the next roster (SetRoom)
#endif
#if defined(EDEN_P2P_ROOM_RELAY) || defined(EDEN_P2P_ROOM_PLANNED)
        impl->ForgetObserved(departed);
#endif
#ifdef EDEN_P2P_ROOM_RELAY
        impl->ForgetRelayMember(departed);
#endif
        eden_room_m2_control_stop(it->second.control);
        impl->controls.erase(it);
    }
    if (committed) {
        impl->SendRosters();
    }
#endif
}

void CodeRoomHub::Linked(Network::CodeRoomLink* link) {
    impl->link = link;
    // Called before the service thread starts or after it joins. A staged Create
    // can detach and retry on the same hub, with the same admission state.
    const auto effective = impl->admission_open ? HubAdmission::Open : HubAdmission::Ended;
    admission.store(link ? effective : HubAdmission::Stopped);
}

void CodeRoomHub::Joined(std::uint64_t seat) {
#ifdef EDEN_P2P_ROOM_M2
    if (impl->link == nullptr || !impl->controls.contains(seat)) {
        return;
    }
#ifdef EDEN_P2P_ROOM_M3
    if (impl->returned.erase(seat) != 0) {
        // The roster did not change (it listed this member all along) and its greeting carried it: only its pairs
        // with the members already back are introduced again, under the new term.
        impl->Introduce(seat);
        return;
    }
#endif
    impl->SendRosters();
    impl->Introduce(seat);
#else
    (void)seat;
#endif
}

bool CodeRoomHub::RelayToCreator(std::uint64_t from_seat, std::span<const std::uint8_t, 16> to,
                                 std::span<const std::uint8_t> frame) {
#ifdef EDEN_P2P_CREATOR_LINKS
    // R1250 A: a hub-path frame of a creator pair: the creator opens it itself (contract 4.4), as a guest's engine
    // opens the room's forwarded frame (sender word || frame).
    auto& d = *impl;
    const auto sender = d.controls.find(from_seat);
    if (!d.creator_pairs || sender == d.controls.end() ||
        !std::equal(to.begin(), to.end(), d.creator_id.begin())) {
        return false;
    }
    std::vector<std::uint8_t> body(16 + frame.size());
    const auto from = Impl::IdOf(sender->second.info);
    std::copy(from.begin(), from.end(), body.begin());
    std::copy(frame.begin(), frame.end(), body.begin() + 16);
    constexpr std::uint8_t CodeRoomRelayType = 0x1b; // the room's pair envelope (room.ixx IdCodeRoomRelay)
    d.creator_pairs->OnFrame(CodeRoomRelayType, body);
    d.FlushCreatorDatagrams();
    return true;
#else
    (void)from_seat;
    (void)to;
    (void)frame;
    return false;
#endif
}

std::optional<std::uint64_t> CodeRoomHub::RelayTarget(std::uint64_t from_seat, std::span<const std::uint8_t, 16> to,
                                                      std::array<std::uint8_t, 16>& from) {
#ifdef EDEN_P2P_ROOM_M2
    // Only between two guests that both hold a control channel (both are on the current roster).
    const auto sender = impl->controls.find(from_seat);
    if (sender == impl->controls.end()) {
        return std::nullopt;
    }
    for (const auto& [seat, member] : impl->controls) {
        if (seat != from_seat && std::equal(to.begin(), to.end(), std::begin(member.info.member))) {
            from = Impl::IdOf(sender->second.info);
            return seat;
        }
    }
#else
    (void)from_seat;
    (void)to;
    (void)from;
#endif
    return std::nullopt;
}

bool CodeRoomHub::Departing(std::uint64_t seat) {
#ifdef EDEN_P2P_ROOM_CERTIFY
    auto& d = *impl;
    const auto stage = hand_over.load();
    const auto it = d.controls.find(seat);
    const auto entry = d.seats.find(seat);
    // Only on the active, certifying hub with no hand-over in progress (no such notice during retirement).
    if (!d.certifying || d.frozen || successor_room || it == d.controls.end() || entry == d.seats.end() ||
        !entry->second.member ||
        !(stage == HubHandOver::None || stage == HubHandOver::Refused || stage == HubHandOver::Checking)) {
        return false;
    }
    eden_room_m3b_cert_departure* token = nullptr;
    const auto rc = eden_room_m3b_certify_depart(d.handle, it->second.control, seat, d.clock(), &token);
    if (rc != EDEN_DHT_OK || token == nullptr) {
        eden_room_m3b_certify_depart_stop(token);
        d.Trace("departure without a carrier rc=" + std::to_string(rc));
        return false; // the ordinary loss path: the room disconnects, Release follows
    }
    // The adapter released the seat: the others get the roster without it. The old control stays only as the
    // carrier of the departed member's old-half vote.
    if (it->second.voter) {
        voter_keys.fetch_sub(1);
    }
    const auto departed = Impl::IdOf(it->second.info);
    std::erase_if(d.introduced, [&](const auto& pair) { return pair.first == departed || pair.second == departed; });
#if defined(EDEN_P2P_ROOM_RELAY) || defined(EDEN_P2P_ROOM_PLANNED)
    d.ForgetObserved(departed);
#endif
#ifdef EDEN_P2P_ROOM_RELAY
    d.ForgetRelayMember(departed);
#endif
    d.carriers.emplace(seat, Impl::Carrier{entry->second.peer, it->second.control, token});
    d.controls.erase(it);
    d.seats.erase(entry);
    ++d.departures_carried;
    d.Trace("departure carrier open");
    d.SendRosters();
    return true;
#else
    (void)seat;
    return false;
#endif
}

void CodeRoomHub::ControlFrom(std::uint64_t seat, std::span<const std::uint8_t> frame) {
#ifdef EDEN_P2P_ROOM_CERTIFY
    if (impl->carriers.contains(seat)) {
        impl->OnCarrierFrame(seat, frame, impl->clock());
        return;
    }
#endif
#ifdef EDEN_P2P_ROOM_M3
    const auto it = impl->controls.find(seat);
    if (it == impl->controls.end() || frame.size() < 6) {
        return;
    }
    if (frame[5] == Impl::AuthorityKind) {
        impl->OnAuthority(*this, it->second, frame); // a ballot for the hand-over in progress, if any
        return;
    }
    if (frame[5] == Impl::CertificationKind) {
        impl->OnCertification(it->second, frame, impl->clock()); // typed: spends no other reader's sequence
        return;
    }
#ifdef EDEN_P2P_MEMBER_ADMISSION
    if (frame[5] == EDEN_ROOM_WIRE_MEMBER_ADMISSION_FLIGHT) {
        impl->OnAdmissionFlight(seat, it->second, frame); // a carried handshake flight from this member
        return;
    }
#endif
#ifdef EDEN_P2P_ROOM_RELAY
    if (frame[5] == Impl::RelayIntentKind || frame[5] == EDEN_ROOM_M3B_ROUTE_REPORT_KIND ||
        frame[5] == EDEN_ROOM_M3B_RELAY_RELEASE_KIND) {
        impl->OnRelayControl(*this, it->second, frame);
        return;
    }
#endif
    if (frame.size() != EDEN_ROOM_M3_VOTER_KEY_LEN || frame[5] != Impl::VoterKeyKind) {
        return; // otherwise only a live member's own key, by size and kind
    }
    if (it->second.voter) {
        impl->Trace("voting key refused: this seat has one");
        return;
    }
    eden_room_m3_voter_info info{};
    if (eden_room_m3_open_voter_key(it->second.control, frame.data(), &info) != EDEN_DHT_OK ||
        !std::equal(std::begin(info.member), std::end(info.member), std::begin(it->second.info.member))) {
        impl->Trace("voting key refused");
        return;
    }
    it->second.voter = info;
    voter_keys.fetch_add(1);
#else
    (void)seat;
    (void)frame;
#endif
}

std::vector<std::vector<std::uint8_t>> CodeRoomHub::Greeting(const Network::CodeRoomTuple& tuple) {
#ifdef EDEN_P2P_ROOM_M3
    if (!impl->restored) {
        return {};
    }
    // Once per connection (the room asks right behind its challenge); matched: a restored seat is at its tuple.
    const auto [seat, returning_member] = impl->ReturningAt(Endpoint{tuple.ipv4, tuple.port});
    impl->Trace(std::string("successor connection seen matched=") + (returning_member != nullptr ? "1" : "0"));
    if (returning_member != nullptr && !returning_member->reported) {
        auto frames = impl->Greet(*returning_member);
        if (!frames.empty()) {
            impl->Trace("returning greeting sent");
        }
        return frames;
    }
#else
    (void)tuple;
#endif
    return {};
}

std::optional<std::array<std::uint8_t, 4>> CodeRoomHub::RestoredCreatorAddress() const {
#ifdef EDEN_P2P_ROOM_M3
    if (impl->restored) {
        return impl->creator_address;
    }
#endif
    return std::nullopt;
}

void CodeRoomHub::ControlBefore(const Network::CodeRoomTuple& tuple, const Network::CodeRoomChallenge& challenge, std::span<const std::uint8_t> frame) {
#ifdef EDEN_P2P_ROOM_M3
    if (frame.size() < 6) {
        return;
    }
    if (const auto [seat, returning_member] = impl->ReturningAt(Endpoint{tuple.ipv4, tuple.port});
        returning_member != nullptr) {
        impl->OnReturningControl(*returning_member, challenge, frame);
    }
#else
    (void)tuple;
    (void)challenge;
    (void)frame;
#endif
}

bool CodeRoomHub::AddressReserved(const std::array<std::uint8_t, 4>& address, const Network::CodeRoomTuple& joining) {
#ifdef EDEN_P2P_ROOM_M3
    const Endpoint asking{joining.ipv4, joining.port};
    return std::any_of(impl->returning_members.begin(), impl->returning_members.end(), [&](const auto& entry) {
        return entry.second.address == address && !(entry.second.peer == asking);
    });
#else
    (void)address;
    (void)joining;
    return false;
#endif
}

std::shared_ptr<CodeRoomHub> CodeRoomHub::Restore(const SessionOptions& options,
                                                  std::shared_ptr<StepTimeline> timeline, SuccessorSeed& seed,
                                                  Failure& failure) {
#ifdef EDEN_P2P_ROOM_M3
    // 0.3.2 host change (Rulings 1285 4 B, 1289 C6): a successor offers no member and no outside admission.
    auto impl = std::make_unique<Impl>(SuccessorOptions(options), timeline);
    auto password = MakeCreatorPassword();
    if (!password) {
        failure = Failure::NoRandomness;
        return nullptr;
    }
    const auto native = static_cast<Native>(seed.socket);
    const auto bound = seed.socket == AdoptedSocket::Invalid ? std::nullopt : BoundEndpoint(native);
    if (!bound || seed.lease == nullptr || *seed.lease == nullptr || seed.snapshot == nullptr ||
        seed.voter == nullptr || seed.roster == nullptr) {
        failure = Failure::SocketError;
        return nullptr;
    }
    impl->restored = true;
    impl->recovery_owner = seed.recovery;
    impl->creator_id = seed.self;
    impl->creator_address = seed.self_address;
    impl->followed_digest = seed.request_digest;

    eden_room_m1_host_config config{};
    config.version = EDEN_ROOM_M1;
    config.size = sizeof(config);
    config.common.version = EDEN_ROOM_V3;
    config.common.size = sizeof(config.common);
    config.common.host = 1;
    config.common.entropy = &RoomAbi::OsEntropy;
    config.common.entropy_context = nullptr;
    (void)RoomAbi::ConfigureLan(config.common, options, true); // the socket is bound already: its port stays
    impl->lan_follow = RoomAbi::FollowLan(config.common, options);
    config.common.bind = ToAbi(*bound);
    config.capacity = seed.capacity;
    config.send = &Impl::Send;
    config.send_context = impl.get();
    // Lent: the adapter sends on the guest's socket; the room adopts it later and closes it with the room.
    impl->native = native;

    impl->resolver.Start(impl->options.bootstrap_nodes, impl->options.bootstrap_dns_timeout_ms);
    impl->open_offset = timeline->Elapsed();
    const auto now = impl->clock();
    const auto utc_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
    std::array<eden_room_m3_restored_route, 7> routes{};
    std::uint32_t rc = EDEN_DHT_INVALID;
    const bool planned = seed.plan != nullptr;
    if (!planned) {
        rc = eden_room_m3_open_successor(&config, nullptr, 0, seed.snapshot, seed.voter, seed.roster, seed.lease,
                                         seed.term, utc_ms, now, seed.pairs.data(), seed.pairs.size(), routes.data(),
                                         &impl->handle);
    }
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
    // Part 5 (E-P1): the planned successor authorizes on its staged legs (a sole survivor has none, and the core
    // has a separate call for it); the receipts bind the room to the retired term.
    else if (seed.prepared == nullptr || seed.retired == nullptr || seed.shadows.size() > routes.size()) {
        rc = EDEN_DHT_INVALID;
    } else if (seed.shadows.empty()) {
        rc = eden_room_m3b_open_successor(&config, nullptr, 0, seed.snapshot, seed.voter, seed.plan, seed.prepared,
                                          seed.retired, seed.lease, seed.term, utc_ms, now, nullptr, 0,
                                          routes.data(), &impl->handle);
    } else {
        rc = eden_room_m3b_open_staged_successor(&config, nullptr, 0, seed.snapshot, seed.voter, seed.plan,
                                                 seed.prepared, seed.retired, seed.lease, seed.term, utc_ms, now,
                                                 seed.shadows.data(), seed.shadows.size(), routes.data(),
                                                 &impl->handle);
    }
#endif
    if (rc != EDEN_DHT_OK || impl->handle == nullptr) {
        impl->Trace("successor not restored rc=" + std::to_string(rc));
        impl->handle = nullptr;
        impl->native = InvalidNative; // still the guest's
        failure = Failure::SocketError;
        return nullptr;
    }
#ifdef EDEN_P2P_ROOM_ROUTING
    // 0.3.2: the successor's host offers in-room routing as the creator's did (SSC's taken room does the same), before
    // its first tick. It applies to whoever the successor admits from here on.
    // impl->options: SuccessorOptions, so member admission (bit 4) is never enabled at a successor.
    if (const auto not_offered = RoomAbi::OfferRoomRouting(impl->handle, impl->options); !not_offered.empty()) {
        impl->Trace(not_offered);
        impl->options.member_admission = false; // a refused offer: this room runs the exact 0.3.1 calls
    }
#endif
    // Returning members only (Ruling 710, as SSC's pause_admission): before the first tick, the adapter drops the
    // installed lease and pauses admission, which disables publication and cancels provisional seats. The restored
    // routes and their controls stay. The hub's own checks below refuse any new seat as well. A planned successor
    // has no live lease to drop: it is activated below on its restored seats, and the core admits nobody until a
    // fresh waiting observation, which this room never gives (Ruling 710 still holds for it).
    if (!planned) {
        if (const auto paused = eden_room_m3_suspend(impl->handle, now); paused != EDEN_DHT_OK) {
            impl->Trace("successor: admission not paused rc=" + std::to_string(paused));
        }
    }
    std::uint64_t generation = 0;
    (void)eden_room_m2_roster_generation(impl->handle, &generation);
    std::size_t count = 0;
    for (const auto& route : routes) {
        if (route.seat == 0) {
            continue;
        }
        Impl::ReturningMember member;
        member.control = route.control;
        std::copy(seed.room.begin(), seed.room.end(), member.info.room);
        std::copy(std::begin(route.member), std::end(route.member), member.info.member);
        member.info.coordinator_generation = seed.term;
        member.info.roster_generation = generation;
        member.info.capacity = seed.capacity;
        std::copy(std::begin(route.virtual_ip), std::end(route.virtual_ip), member.address.begin());
        member.peer = FromAbi(route.peer);
        if (options.allow_loopback && options.test_room_tuple) {
            member.peer = options.test_room_tuple(member.peer); // a fixture's test endpoint names a loopback socket
        }
        impl->seats[route.seat] = Impl::Seat{member.peer, false};
        impl->returning_members.emplace(route.seat, member);
        ++count;
    }
#ifdef EDEN_P2P_ROOM_PLANNED_VERIFY
    if (planned) {
        // The old chair is fenced since its Retire. The staged room becomes the authority on exactly the seats its
        // staged legs restored (the core fixture's activate_planned order).
        std::vector<std::uint64_t> installed;
        for (const auto& route : routes) {
            if (route.seat != 0) {
                installed.push_back(route.seat);
            }
        }
        const auto activated = eden_room_m3b_activate(impl->handle, seed.plan->manifest,
                                                      installed.empty() ? nullptr : installed.data(),
                                                      installed.size(), now);
        if (activated != EDEN_DHT_OK) {
            impl->Trace("planned successor not activated rc=" + std::to_string(activated));
            impl->native = InvalidNative; // still the guest's; the impl closes the handle and restored controls
            failure = Failure::SocketError;
            return nullptr;
        }
        impl->Trace("planned successor activated seats=" + std::to_string(installed.size()));
        // Ruling 851: the successor admits under the same rule as any coordinator, through its own waiting-room
        // observation. Eden has no scene gate: a room by code is always in its waiting room, as the ordinary room's
        // permit is from its creation (and is restored after a cancelled attempt). Activation cleared it; this is
        // the fresh waiting edge the core asks for. From here the room shows the inherited code while it is live and
        // otherwise reopens on the host's request, as any coordinator's.
        const auto waiting = eden_room_m3b_waiting(impl->handle, 1, now);
        impl->Trace("planned successor waiting room observed rc=" + std::to_string(waiting));
        impl->CertifySuccessor(std::exchange(seed.voter, nullptr), seed.roster);
    }
#endif
    impl->return_deadline = now + Impl::HandOverWindowMs;
    timeline->MarkAt("successor_open", impl->open_offset, "caller");
    impl->DrainMarks();
    impl->routing.Begin(impl->handle, UtcSeconds()); // before the first tick
    impl->Trace("successor restored term=" + std::to_string(seed.term) + " returning=" + std::to_string(count));

    std::shared_ptr<CodeRoomHub> hub{new CodeRoomHub(std::move(impl))};
    hub->creator_password = std::move(*password);
    hub->capacity = seed.capacity;
    hub->local_port = bound->port;
    // The leased flow's successor (tests only) admits returning members only (Ruling 710). A planned successor is an
    // ordinary coordinator once activated (Ruling 851): its admission opens with the service pass's availability.
    hub->successor_room = !planned;
    // A planned successor hands its room on like any host, once the first pass found that everybody can move again.
    hub->hands_on.store(false);
    // Admission is closed from the start either way; the first pass opens a planned successor's.
    hub->impl->admission_open = false;
    hub->admission.store(HubAdmission::Ended);
    hub->returning.store(count);
    {
        std::lock_guard lock{hub->snapshot_mutex};
        hub->display.state = CodeDisplay::State::Inactive;
        hub->seats.capacity = seed.capacity;
    }
    return hub;
#else
    (void)options;
    (void)timeline;
    (void)seed;
    failure = Failure::BackendUnavailable;
    return nullptr;
#endif
}

bool CodeRoomHub::BeginHandOver(bool planned) {
#ifdef EDEN_P2P_ROOM_M3
#ifndef EDEN_P2P_ROOM_PLANNED
    if (planned) {
        return false;
    }
#endif
    std::lock_guard request_lock{hand_over_request_mutex};
    auto stage = hand_over.load();
    if (!hands_on.load() ||
        !(stage == HubHandOver::None || stage == HubHandOver::Refused || stage == HubHandOver::Cancelled)) {
        return false;
    }
    planned_deadline_ms.store(0);
    planned_requested.store(planned); // read by the service thread only after the exchange below
    cancel_requested.store(false);
    nobody_fits.store(false);
    return hand_over.compare_exchange_strong(stage, HubHandOver::Checking);
#else
    (void)planned;
    return false;
#endif
}

void CodeRoomHub::RelayFailed(std::uint64_t seat) {
    (void)seat;
    ++impl->relay_failures;
    impl->Trace("relay not queued; disconnecting its destination (count=" + std::to_string(impl->relay_failures) + ")");
}

void CodeRoomHub::RelayCarried(std::uint64_t from_seat, std::uint64_t to_seat, std::span<const std::uint8_t> frame) {
#if defined(EDEN_P2P_ROOM_RELAY) || defined(EDEN_P2P_ROOM_PLANNED)
    impl->OnCarried(*this, from_seat, to_seat, frame);
#else
    (void)from_seat;
    (void)to_seat;
    (void)frame;
#endif
}

bool CodeRoomHub::RelayAdmit(std::uint64_t from_seat, std::uint64_t to_seat,
                             const std::array<std::uint8_t, 16>& from_word, std::span<const std::uint8_t> frame) {
    // A pair STREAM frame (EDMT v2 kind 9) never rode the hub carrier before 0.3.2 (the stream is direct-only and the
    // hub copy is a plain message). On it, the original is never queued: the core checks the current chair
    // allocation and both admitted controls, charges the creator's forwarding allowance and submits the authorized
    // copy, which the hub sends; or it refuses. Anything else as before.
    const bool stream = frame.size() > 5 && std::memcmp(frame.data(), "EDMT\x02", 5) == 0 && frame[5] == 9;
    if (!stream) {
        return true;
    }
#ifdef EDEN_P2P_ROOM_CHAIR_STREAM
    impl->ChairStreamAdmit(*this, from_seat, to_seat, from_word, frame);
#else
    (void)from_seat;
    (void)to_seat;
    (void)from_word;
#endif
    return false;
}

std::optional<Connection> Session::RunHub(Failure& failure) {
    Progress progress;
    progress.phase = Phase::DerivingKey;
    if (on_progress) {
        on_progress(progress);
    }
    auto opened = CodeRoomHub::Open(options, timeline, failure);
    if (!opened) {
        progress.phase = Phase::Failed;
        if (on_progress) {
            on_progress(progress);
        }
        return std::nullopt;
    }
    Connection connection;
    connection.role = Role::Host;
    connection.local_port = opened->local_port;
    connection.socket = std::move(opened->socket);
    connection.room_password = opened->hub->CreatorPassword();
    connection.timeline = timeline;
    connection.capacity = opened->hub->Capacity();
    connection.hub = std::move(opened->hub);
    progress.phase = Phase::Connected;
    if (on_progress) {
        on_progress(progress);
    }
    return connection;
}

} // namespace Network::P2P

#endif // EDEN_P2P_ROOM_M1
