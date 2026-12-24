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
bool CodeRoomHub::Commit(std::uint64_t) {
    return false;
}
void CodeRoomHub::Release(std::uint64_t) {}
bool CodeRoomHub::OnDatagram(void*, std::uint32_t, std::uint16_t, const std::uint8_t*, std::size_t,
                             const std::uint8_t**, std::size_t*) noexcept {
    return false;
}
void CodeRoomHub::OnIdle(void*) noexcept {}

} // namespace Network::P2P

#else

#include <algorithm>
#include <functional>
#include <map>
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
#include "network/p2p/room_v3.h"
#include "network/p2p/room_v3_abi.h"
#include "network/p2p/routing_cache.h"

static_assert(EDEN_ROOM_M1_NOT_MINE == 0 && EDEN_ROOM_M1_QUEUED == 1 && EDEN_ROOM_M1_CONSUMED == 2);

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
    };

    Impl(const SessionOptions& options_, std::shared_ptr<StepTimeline> timeline_)
        : options{options_}, timeline{std::move(timeline_)},
          clock{options.clock_ms ? options.clock_ms : std::function<std::uint64_t()>{SteadyMs}},
          routing{options.routing_store, options.routing_adapter, options.routing_cold,
                  [this](const std::string& note) { Trace(note); }} {}

    ~Impl() {
        // The room has stopped servicing (it held the last references), and Room::Destroy has closed the socket:
        // nothing may be sent from here on.
        socket_closed = true;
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

    std::map<std::uint64_t, Seat> seats;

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

    eden_room_m1_host_config config{};
    config.version = EDEN_ROOM_M1;
    config.size = sizeof(config);
    config.common.version = EDEN_ROOM_V3;
    config.common.size = sizeof(config.common);
    config.common.host = 1;
    config.common.entropy = &RoomAbi::OsEntropy;
    config.common.entropy_context = nullptr;
    const std::uint16_t preferred = RoomAbi::ConfigureLan(config.common, options, true);
    config.capacity = HubCapacity;
    config.send = &Impl::Send;
    config.send_context = impl.get();

    // Eden binds the socket and keeps it for the room; the adapter only sends on it and is fed what arrives.
    const std::uint32_t bind_ip = options.allow_loopback ? LoopbackIpv4 : 0u;
    std::uint16_t bound = 0;
    impl->native = BindUdp(bind_ip, preferred, bound);
    const char* port_class = preferred == 0 ? "os" : (options.local_port != 0 ? "set" : "lan");
    if (impl->native == InvalidNative && preferred != 0 && options.local_port == 0) {
        impl->native = BindUdp(bind_ip, 0, bound); // the LAN port is taken
        port_class = "os";
    }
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
    timeline->MarkAt("open", impl->open_offset, "caller");
    timeline->MarkAt(std::string{"port_"} + port_class, impl->open_offset, "caller");
    impl->DrainMarks();
    impl->routing.Begin(impl->handle, UtcSeconds()); // before the first tick
    impl->Trace(std::string{"open capacity="} + std::to_string(HubCapacity) +
                " lan=" + std::to_string(config.common.use_lan) + " port=" + port_class);

    std::shared_ptr<CodeRoomHub> hub{new CodeRoomHub(std::move(impl))};
    hub->creator_password = std::move(*password);
    hub->capacity = HubCapacity;
    {
        std::lock_guard lock{hub->snapshot_mutex};
        hub->display.state = CodeDisplay::State::Refreshing;
        hub->seats.capacity = HubCapacity;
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
    hook.context = shared_from_this();
    return hook;
}

CodeDisplay CodeRoomHub::Display() const {
    std::lock_guard lock{snapshot_mutex};
    return display;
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
    // Every datagram goes to the adapter first: rendezvous, DHT and Grant traffic never reach ENet, and a full
    // inbox reports CONSUMED, never NOT_MINE.
    std::uint32_t disposition = EDEN_ROOM_M1_NOT_MINE;
    if (eden_room_m1_ingest(impl.handle, ToAbi(from), data, size, &disposition) != EDEN_DHT_OK ||
        disposition != EDEN_ROOM_M1_NOT_MINE) {
        return true;
    }
    // Transport traffic: only an attaching or active seat's exact tuple, or the creator over loopback (its exact
    // tuple is registered before CONNECT).
    if (impl.FindRoute(from) != nullptr) {
        return false;
    }
    if (ip == LoopbackIpv4) {
        const std::uint64_t bound = self->creator_tuple.load();
        return bound == 0 || bound != CreatorKey(ip, port);
    }
    return true;
}

void CodeRoomHub::CreatorBound(const Network::CodeRoomTuple& tuple) {
    creator_tuple.store(CreatorKey(tuple.ipv4, tuple.port));
}

void CodeRoomHub::OnIdle(void* context) noexcept {
    auto* self = static_cast<CodeRoomHub*>(context);
    auto& impl = *self->impl;
    const std::uint64_t now = impl.clock();
    const std::uint64_t utc = UtcSeconds();

    impl.SeedFromResolver();
    eden_room_v3_poll polled{};
    const auto rc = eden_room_v3_tick(impl.handle, utc, now, &polled);
    impl.DrainMarks();
    (void)impl.routing.ObserveProgressFlags(polled.progress_flags);

    // Granted seats on their way in.
    eden_room_m1_attachment attachment{};
    while (eden_room_m1_next_attachment(impl.handle, &attachment) == EDEN_DHT_OK) {
        impl.seats[attachment.seat] = Impl::Seat{FromAbi(attachment.peer), false};
    }
    // A grant whose attach deadline passed is gone; the room then disconnects its connection.
    for (auto it = impl.seats.begin(); it != impl.seats.end();) {
        if (!it->second.member && eden_room_m1_seat(impl.handle, it->first, SeatCheck, now) != EDEN_DHT_OK) {
            it = impl.seats.erase(it);
        } else {
            ++it;
        }
    }

    // Admission ends with the code's lifetime or a close; the room and its members carry on.
    // Full (including reservations) is transient. Only actual expiry permits a new code.
    const bool open = rc == EDEN_DHT_OK && polled.availability <= 1;
    if (open != impl.admission_open) {
        impl.admission_open = open;
        impl.Trace(std::string{"admission "} + (open ? "open" : "ended") +
                   " availability=" + std::to_string(polled.availability));
        self->admission = open ? HubAdmission::Open : HubAdmission::Ended;
    }
    const bool reopen = self->reopen_requested.exchange(false) && rc == EDEN_DHT_OK &&
                        polled.availability == 2;
    impl.ServiceHostWork(reopen, utc, now);

    CodeDisplay shown_now;
    if (open) {
        eden_room_v3_display_state shown{};
        if (eden_room_v3_display(impl.handle, &shown) == EDEN_DHT_OK) {
            shown_now = CodeDisplayFromWorker(shown.state, shown.remaining_seconds,
                                              std::span<const std::uint8_t, 8>{shown.code});
            crypto_wipe(shown.code, sizeof(shown.code));
        }
    }
    eden_room_m1_seats counted{};
    const bool have_seats = eden_room_m1_occupancy(impl.handle, now, &counted) == EDEN_DHT_OK;
    std::lock_guard lock{self->snapshot_mutex};
    self->display = std::move(shown_now);
    if (have_seats) {
        self->seats = HubSeats{counted.capacity, counted.reserved, counted.attaching, counted.members};
    }
}

bool CodeRoomHub::RouteAllowed(const Network::CodeRoomTuple& tuple) {
    return impl->FindRoute(Endpoint{tuple.ipv4, tuple.port}) != nullptr;
}

std::optional<std::uint64_t> CodeRoomHub::VerifyJoin(const Network::CodeRoomTuple& tuple,
                                                     const Network::CodeRoomChallenge& challenge,
                                                     std::span<const std::uint8_t> join_fields,
                                                     const Network::CodeRoomProof& proof) {
    const Endpoint peer{tuple.ipv4, tuple.port};
    for (const auto& [seat, entry] : impl->seats) {
        if (entry.member || !(entry.peer == peer)) {
            continue;
        }
        using Challenge = const std::uint8_t[16];
        using Proof = const std::uint8_t[32];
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
    const auto it = impl->seats.find(seat);
    if (it == impl->seats.end() ||
        eden_room_m1_seat(impl->handle, seat, SeatCommit, impl->clock()) != EDEN_DHT_OK) {
        return false;
    }
    it->second.member = true;
    return true;
}

void CodeRoomHub::Release(std::uint64_t seat) {
    (void)eden_room_m1_seat(impl->handle, seat, SeatRelease, impl->clock());
    impl->seats.erase(seat);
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
