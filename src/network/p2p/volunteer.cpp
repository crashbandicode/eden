// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/volunteer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

#include "network/p2p/hub.h"
#include "network/p2p/pair_engine.h"

#ifdef EDEN_P2P_VOLUNTEER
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
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "network/p2p/bootstrap_dns.h"
#include "network/p2p/dht_node.h"
#include "network/p2p/os_random.h"
#include "network/p2p/relay_peaks.h"
#include "network/p2p/room_v3_abi.h"
#endif

namespace Network::P2P {

namespace {

/// Process-wide volunteering state. `mutex` orders worker start and stop; the worker never takes it.
struct Global {
    std::mutex mutex;
    Volunteering::Setting setting;
    std::atomic<bool> program_open{true};
    VolunteerOptions options;
    std::mutex share_mutex;
    std::weak_ptr<CodeRoomPairs> share;
    std::mutex counts_mutex;
    VolunteerCounts counts;
};

Global& G() {
    static Global global;
    return global;
}

/// Unused in builds without the volunteer calls (no worker there).
[[maybe_unused]] std::shared_ptr<CodeRoomPairs> Share() {
    auto& g = G();
    std::lock_guard lock{g.share_mutex};
    return g.share.lock();
}

[[maybe_unused]] void Publish(const VolunteerCounts& counts) {
    auto& g = G();
    std::lock_guard lock{g.counts_mutex};
    g.counts = counts;
}

} // namespace

namespace {
std::atomic<std::uint64_t> g_member_enable_refused{0};
std::atomic<std::uint64_t> g_outside_enable_refused{0};
std::atomic<std::uint64_t> g_session_enable_refused{0};
} // namespace

void CountRefusedEnable(RefusedEnable which) {
    switch (which) {
    case RefusedEnable::MemberAdmission:
        g_member_enable_refused.fetch_add(1);
        break;
    case RefusedEnable::OutsideAdmission:
        g_outside_enable_refused.fetch_add(1);
        break;
    case RefusedEnable::SessionPaths:
        g_session_enable_refused.fetch_add(1);
        break;
    }
}

RefusedEnableCounts RefusedEnables() {
    return {g_member_enable_refused.load(), g_outside_enable_refused.load(), g_session_enable_refused.load()};
}

void SetVolunteerShare(const std::shared_ptr<CodeRoomPairs>& pairs) {
    auto& g = G();
    std::lock_guard lock{g.share_mutex};
    g.share = pairs;
}

VolunteerCounts VolunteerCount() {
    auto& g = G();
    std::lock_guard lock{g.counts_mutex};
    return g.counts;
}

bool VolunteeringOn() {
    return G().setting.On();
}

void SetVolunteerOptions(VolunteerOptions options) {
    auto& g = G();
    std::lock_guard lock{g.mutex};
    g.options = std::move(options);
}

#ifndef EDEN_P2P_VOLUNTEER

// Built with an adapter without the volunteer calls: the setting is kept (and shown), nothing runs.
bool VolunteeringAvailable() {
    return false;
}

void SetVolunteering(bool on) {
    G().setting.Set(on);
}

void StopVolunteering() {
    G().program_open.store(false);
}

void ReopenVolunteering() {
    G().program_open.store(true);
}

void ResetVolunteeringForTests() {
    ReopenVolunteering();
}

#else

static_assert(Volunteering::OptedIn == EDEN_ROOM_M3B_VOLUNTEER_OPTED_IN &&
              Volunteering::AllowNew == EDEN_ROOM_M3B_VOLUNTEER_ALLOW_NEW &&
              Volunteering::Reclaim == EDEN_ROOM_M3B_VOLUNTEER_RECLAIM &&
              Volunteering::Refresh == EDEN_ROOM_M3B_VOLUNTEER_REFRESH);
static_assert(Volunteering::CoreOk == EDEN_DHT_OK);

namespace {

using RoomAbi::FromAbi;
using RoomAbi::SteadyMs;
using RoomAbi::ToAbi;
using RoomAbi::UtcSeconds;

constexpr std::uint32_t LoopbackIpv4 = 0x7F000001u;
/// Datagrams read per pass at most (the rest wait for the next pass; the socket's own buffer bounds them).
constexpr std::size_t ReadsPerPass = 64;
/// After a failed open the next try waits this long (no tight retry loop).
constexpr std::uint32_t OpenRetryMs = 1'000;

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

/// A nonblocking UDP socket bound to ip with an OS-chosen port, or InvalidNative.
Native BindUdp(std::uint32_t ip, std::uint16_t& bound) {
    const Native s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == InvalidNative) {
        return InvalidNative;
    }
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(ip);
    sin.sin_port = 0;
    if (bind(s, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin)) != 0) {
        CloseNative(s);
        return InvalidNative;
    }
#ifdef _WIN32
    u_long nonblocking = 1;
    const bool ok = ioctlsocket(s, FIONBIO, &nonblocking) == 0;
    int length = sizeof(sin);
#else
    const int flags = fcntl(s, F_GETFL, 0);
    const bool ok = flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
    socklen_t length = sizeof(sin);
#endif
    if (!ok || getsockname(s, reinterpret_cast<sockaddr*>(&sin), &length) != 0 || sin.sin_port == 0) {
        CloseNative(s);
        return InvalidNative;
    }
    bound = ntohs(sin.sin_port);
    return s;
}

/// One datagram: true when the socket took it whole.
bool SendTo(Native s, const Endpoint& to, const std::uint8_t* data, std::size_t size) {
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(to.ip);
    sin.sin_port = htons(to.port);
#ifdef _WIN32
    const int sent = sendto(s, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
                            reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
#else
    const auto sent = sendto(s, data, size, 0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
#endif
    return sent >= 0 && static_cast<std::size_t>(sent) == size;
}

/// Waits at most `ms` for the socket to become readable.
void WaitReadable(Native s, std::uint32_t ms) {
    fd_set read{};
    FD_ZERO(&read);
    FD_SET(s, &read);
    timeval timeout{};
    timeout.tv_sec = static_cast<long>(ms / 1000);
    timeout.tv_usec = static_cast<long>((ms % 1000) * 1000);
#ifdef _WIN32
    (void)select(0, &read, nullptr, nullptr, &timeout);
#else
    (void)select(s + 1, &read, nullptr, nullptr, &timeout); // a wake-up only: the reads below tell what arrived
#endif
}

/// Tests only (allow_loopback): the core's view of a loopback endpoint (TestLoopbackPublicIpv4, same port), and back.
/// Every other endpoint, and every endpoint when `loopback` is false, passes unchanged.
Endpoint ToCoreView(bool loopback, const Endpoint& e) {
    return loopback && e.ip == LoopbackIpv4 ? Endpoint{TestLoopbackPublicIpv4, e.port} : e;
}
Endpoint ToWire(bool loopback, const Endpoint& e) {
    return loopback && e.ip == TestLoopbackPublicIpv4 ? Endpoint{LoopbackIpv4, e.port} : e;
}

/// The tunnel's framing (EDRA v1): only such frames can be an outside route's.
bool IsTunnelFrame(const std::uint8_t* data, std::size_t size) {
    return size >= 5 && std::memcmp(data, "EDRA\x01", 5) == 0;
}

/// The code-free worker: its own socket, the core's handle and, outside a room, its own forwarder. Heap state, so the
/// send context the core holds stays put while the runner moves the wrapper.
class Core {
public:
    struct State {
        Native native = InvalidNative;
        eden_room_v3_handle* handle = nullptr;
        eden_room_m3b_relay_forwarder* own_forwarder = nullptr;
        BootstrapResolver resolver;
        int seeded = 0;
        bool loopback = false;
        VolunteerCounts* counts = nullptr;
        std::function<void(const std::string&)> trace;
    };

    Core(Core&&) noexcept = default;
    Core& operator=(Core&&) noexcept = default;
    Core(const Core&) = delete;
    Core& operator=(const Core&) = delete;
    /// Normally stopped by the runner's opt-out already; a worker never outlives its wrapper.
    ~Core() {
        Stop();
    }

    static std::optional<Core> Open(const VolunteerOptions& options, VolunteerCounts& counts) {
        auto state = std::make_unique<State>();
        state->loopback = options.allow_loopback;
        state->counts = &counts;
        state->trace = options.trace;
        // Bound like the product (any address), also in tests: the vendored mainline treats a loopback-bound socket
        // as offline and lets it send to loopback only (socket.rs eden_destination), while this lan=0 worker keeps
        // only public seeds (room.rs allowed_seed). On loopback the worker therefore sees 127.0.0.1 as the public view
        // TestLoopbackPublicIpv4 and maps it back on every send (ToCoreView / ToWire, allow_loopback only).
        const std::uint32_t bind_ip = 0u;
        std::uint16_t bound = 0;
        state->native = BindUdp(bind_ip, bound);
        if (state->native == InvalidNative) {
            return std::nullopt;
        }
        eden_room_v3_config config{};
        config.version = EDEN_ROOM_V3;
        config.size = sizeof(config);
        config.bind = ToAbi(Endpoint{bind_ip, bound});
        config.host = 0;    // code-free: never a room
        config.use_lan = 0; // public directory only
        config.entropy = &RoomAbi::OsEntropy;
        config.entropy_context = nullptr;
        // Seeds at open, as the core's own rig builds a volunteer (with_ingress takes them at construction): the
        // first bootstrap answers, waited for within the existing DNS timeout. Later answers go to eden_room_v3_seed.
        auto nodes = options.bootstrap_nodes.empty() ? DefaultBootstrapNodes() : options.bootstrap_nodes;
        state->resolver.Start(nodes, options.bootstrap_dns_timeout_ms);
        std::vector<eden_dht_endpoint> seeds;
        const std::uint64_t until = SteadyMs() + options.bootstrap_dns_timeout_ms;
        while (seeds.empty() && SteadyMs() < until) {
            // Opt-out or exit during this wait: nothing is opened, so the stop returns within one 20 ms step instead
            // of after the DNS timeout (the caller joins this thread).
            if (!G().setting.On() || !G().program_open.load()) {
                CloseNative(state->native);
                return std::nullopt;
            }
            for (const auto& answer : state->resolver.Take()) {
                for (const auto& address : answer.addresses) {
                    if (answer.ok && seeds.size() < EDEN_DHT_MAX_CONTACTS) {
                        seeds.push_back(ToAbi(ToCoreView(state->loopback, address)));
                    }
                }
            }
            if (seeds.empty()) {
                if (state->resolver.Done()) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        counts.open_seeds = seeds.size();
        state->seeded = static_cast<int>(seeds.size());
        const auto rc = eden_room_m3b_volunteer_open(&config, seeds.empty() ? nullptr : seeds.data(),
                                                     static_cast<std::uint32_t>(seeds.size()), &Core::Send,
                                                     state.get(), UtcSeconds(), SteadyMs(), &state->handle);
        if (rc != EDEN_DHT_OK || state->handle == nullptr) {
            state->handle = nullptr;
            CloseNative(state->native);
            if (state->trace) {
                state->trace("volunteer: worker not opened rc=" + std::to_string(rc));
            }
            return std::nullopt;
        }
        std::array<std::uint8_t, 16> id{};
        if (OsRandomBytes(id.data(), id.size())) {
            state->own_forwarder = eden_room_m3b_relay_forwarder_new(id.data());
        }
        if (state->own_forwarder == nullptr) {
            // Without a forwarder of its own the worker could carry nothing outside a room: not opened.
            eden_room_v3_stop(&state->handle);
            CloseNative(state->native);
            return std::nullopt;
        }
        // FFI-CHANGES-batch1.md row 3a: the application's peaks (relay_peaks.h); a refusal leaves 0 = unknown.
        if (const auto peaks = GetRelayPeaks();
            eden_room_m3b_relay_forwarder_set_peaks(state->own_forwarder, peaks.pair_bytes,
                                                    peaks.tunnel_bytes_per_member) != EDEN_DHT_OK &&
            state->trace) {
            state->trace("volunteer: forwarder peaks refused");
        }
        Core core;
        core.state = std::move(state);
        return core;
    }

    /// The core's activity for this pass (eden_room_m3b_volunteer_service); its result is the runner's to count.
    std::uint32_t Service(std::uint64_t now, std::uint32_t activity) {
        return eden_room_m3b_volunteer_service(state->handle, now, activity);
    }

    /// After the opt-out: the handle, the forwarder and the socket go; nothing is answered from here on.
    void Stop() {
        if (!state) {
            return;
        }
        if (state->handle != nullptr) {
            eden_room_v3_stop(&state->handle);
        }
        eden_room_m3b_relay_forwarder_stop(state->own_forwarder);
        state->own_forwarder = nullptr;
        if (state->native != InvalidNative) {
            CloseNative(state->native);
            state->native = InvalidNative;
        }
        state.reset();
    }

    /// One pass after the service: seeds, what arrived (an outside route's frames first to the route, the rest to the
    /// core's ingress), the tick, the core's counts, then the wait for the next pass.
    void Pass(std::uint64_t now, std::uint32_t pass_ms) {
        auto& counts = *state->counts;
        Seed();
        std::array<std::uint8_t, 2048> buffer;
        for (std::size_t read = 0; read < ReadsPerPass; ++read) {
            sockaddr_in from{};
#ifdef _WIN32
            int length = sizeof(from);
            const int got = recvfrom(state->native, reinterpret_cast<char*>(buffer.data()),
                                     static_cast<int>(buffer.size()), 0, reinterpret_cast<sockaddr*>(&from), &length);
#else
            socklen_t length = sizeof(from);
            const auto got = recvfrom(state->native, buffer.data(), buffer.size(), 0,
                                      reinterpret_cast<sockaddr*>(&from), &length);
#endif
            if (got <= 0 || from.sin_family != AF_INET) {
                break; // nothing more now (or a datagram that is not IPv4: not ours)
            }
            ++counts.received;
            // Tests only: a loopback source is seen as the public view (before the route and the core's ingress).
            const Endpoint source =
                ToCoreView(state->loopback, Endpoint{ntohl(from.sin_addr.s_addr), ntohs(from.sin_port)});
            const auto size = static_cast<std::size_t>(got);
            if (IsTunnelFrame(buffer.data(), size)) {
                if (Forward(now, source, buffer.data(), size)) {
                    continue;
                }
                // R1311 B: no live outside route took it (a join's handshake before the route exists, or a frame
                // for a route that has ended): counted, so a route that stops carrying shows here.
                ++counts.tunnel_unrouted;
            }
            std::uint32_t disposition = EDEN_ROOM_M1_NOT_MINE;
            const auto rc = eden_room_m1_ingest(state->handle, ToAbi(source), buffer.data(), size, &disposition);
            if (rc != EDEN_DHT_OK) {
                ++counts.ingest_refused;
            } else if (disposition == EDEN_ROOM_M1_NOT_MINE) {
                ++counts.ingest_not_mine; // nothing else reads this socket: dropped
            } else if (disposition == EDEN_ROOM_M1_QUEUED) {
                ++counts.ingested;
            } else {
                ++counts.ingest_dropped; // consumed at once: malformed, a full queue or no memory (never queued)
            }
        }
        eden_room_v3_poll poll{};
        if (eden_room_v3_tick(state->handle, UtcSeconds(), now, &poll) == EDEN_DHT_OK) {
            ++counts.ticks;
            counts.tick_published = poll.published; // the core's own figures, read only on OK
            counts.tick_acks = poll.acks;
        } else {
            ++counts.tick_refused;
        }
        eden_room_v3_mark mark{};
        while (eden_room_v3_next_mark(state->handle, &mark) == EDEN_DHT_OK) {
            // A code-free worker keeps no timing row; the marks are only drained.
        }
        std::uint64_t busy = 0;
        std::uint64_t unused = 0;
        if (eden_room_m3b_volunteer_counts(state->handle, &busy, &unused) == EDEN_DHT_OK) {
            counts.busy = busy;
            counts.unused_tickets = unused;
        } else {
            ++counts.counts_refused;
        }
        WaitReadable(state->native, pass_ms);
    }

private:
    Core() = default;

    /// The core's send callback for the worker's own traffic (DHT, cookies, tickets, carried flights), on the worker
    /// thread with no Eden lock held. 0 sent, 1 would block, 2 hard error.
    static std::uint32_t Send(void* context, eden_dht_endpoint to, const std::uint8_t* data, std::size_t size) {
        auto* state = static_cast<State*>(context);
        if (state == nullptr || state->native == InvalidNative) {
            return 2;
        }
        if (SendTo(state->native, ToWire(state->loopback, FromAbi(to)), data, size)) {
            ++state->counts->sent;
            return 0;
        }
        if (WouldBlock()) {
            ++state->counts->send_would_block;
            return 1;
        }
        ++state->counts->send_failed;
        return 2;
    }

    void Seed() {
        if (state->resolver.Done() && state->seeded > 0) {
            return;
        }
        for (const auto& answer : state->resolver.Take()) {
            if (!answer.ok || answer.addresses.empty()) {
                continue;
            }
            std::vector<eden_dht_endpoint> seeds;
            for (const auto& address : answer.addresses) {
                if (seeds.size() < EDEN_DHT_MAX_CONTACTS) {
                    seeds.push_back(ToAbi(ToCoreView(state->loopback, address)));
                }
            }
            if (eden_room_v3_seed(state->handle, seeds.data(), static_cast<std::uint32_t>(seeds.size())) ==
                EDEN_DHT_OK) {
                state->seeded += static_cast<int>(seeds.size());
            } else {
                ++state->counts->seed_refused; // the answer's seeds are dropped; the next answer may still seed
            }
        }
    }

    /// What the core hands on for one route frame (Volunteering::RouteSends).
    using Collect = Volunteering::RouteSends<Endpoint, EDEN_ROOM_M3B_ADMISSION_WIRE_MAX>;

    static std::uint32_t CollectSend(void* context, eden_dht_endpoint to, const std::uint8_t* data,
                                     std::size_t size) {
        // Not taken: the core keeps its window and counts nothing as carried.
        return static_cast<Collect*>(context)->Take(FromAbi(to), data, size) ? 0 : 1;
    }

    /// An EDRA frame that may be the live outside route's (data or a lease renewal). True when the route took it
    /// (carried on, consumed, or refused by the pass's share); false hands it to the core's ingress.
    bool Forward(std::uint64_t now, const Endpoint& source, const std::uint8_t* data, std::size_t size) {
        auto& counts = *state->counts;
        Collect collect;
        std::uint32_t rc = EDEN_ROOM_V3_NO_RESULT;
        const auto call = [&](eden_room_m3b_relay_forwarder* forwarder, bool allow) {
            collect.allow = allow;
            // Ruling 1318 3: the time is read here, under the lock that orders the calls on this forwarder (the
            // member engine's, when shared). The member's own grants spend the same byte window at their own reads, and
            // the window refuses a time that goes back (core relay.rs Bytes::spend) without any count.
            const std::uint64_t at = (std::max)(now, SteadyMs()); // never earlier than the pass's own reads
            rc = eden_room_m3b_volunteer_forward(state->handle, forwarder, at, ToAbi(source), data, size,
                                                  &Core::CollectSend, &collect);
            return rc == EDEN_DHT_OK && collect.count != 0;
        };
        int shared = -1;
        if (const auto pairs = Share()) {
            shared = pairs->VolunteerForward(call); // under the engine's lock; nothing is sent there
        }
        if (shared >= 0) {
            ++counts.forward_shared;
        } else {
            (void)call(state->own_forwarder, true); // outside a room: the worker's own forwarder and window
        }
        if (rc == EDEN_DHT_OK) {
            counts.forward_declined += collect.declined; // the core kept their window; none is lost uncounted
            if (collect.count == 0) {
                ++counts.forward_consumed; // a renewal answered nothing more, or consumed as typed control
                return true;
            }
            for (std::size_t i = 0; i < collect.count; ++i) { // a completing renewal: both ends' acks, in order
                const auto& datagram = collect.taken[i];
                if (SendTo(state->native, ToWire(state->loopback, datagram.to), datagram.bytes.data(), datagram.size)) {
                    ++counts.forwarded;
                    counts.forwarded_bytes += datagram.size;
                } else {
                    ++counts.send_failed;
                }
            }
            return true;
        }
        if (collect.declined != 0) {
            ++counts.forward_refused; // an authenticated route frame the share had no room for: dropped, not sent
            return true;
        }
        return false; // not the route's (NO_RESULT, or a size the route never takes): the ingress decides
    }

    std::unique_ptr<State> state;
};

/// The worker thread: one pass per `pass_ms`, while the setting is on and the program is open.
class Worker {
public:
    explicit Worker(VolunteerOptions options_) : options{std::move(options_)} {
        thread = std::thread([this] { Run(); });
    }
    ~Worker() {
        leaving.store(true);
        if (thread.joinable()) {
            thread.join();
        }
    }
    bool Finished() const {
        return finished.load();
    }

private:
    bool OwnMatch() const {
        if (options.test_own_match) {
            return options.test_own_match();
        }
        if (ActiveHub()) {
            return true; // this program hosts a room
        }
        const auto pairs = Share();
        return pairs && pairs->InRoom();
    }

    void Trace(const std::string& line) const {
        if (options.trace) {
            options.trace("volunteer: " + line);
        }
    }

    void Run() {
        auto& g = G();
        VolunteerCounts counts; // before the runner: a worker's state points at it until it stops
        Volunteering::Runner<Core> runner;
        bool traced_running = false;
        for (;;) {
            const std::uint64_t now = SteadyMs();
            const bool stop = leaving.load();
            const auto share = Share();
            Volunteering::Inputs inputs;
            inputs.setting = g.setting.On() && !stop;
            inputs.program_open = g.program_open.load() && !stop;
            inputs.own_match = OwnMatch();
            inputs.reclaim = share && share->TakeVolunteerReclaim();
            if (inputs.reclaim) {
                ++counts.reclaims; // this pass releases the outside route (the core's close path)
            }
            inputs.refresh = false; // the volunteer side has no refresh input; the core spaces its own renewals
            const bool running = runner.Turn(inputs, now, [&] { return Core::Open(options, counts); });
            const auto runner_counts = runner.Counts();
            counts.running = running ? 1 : 0;
            counts.opened = runner_counts.opened;
            counts.open_failed = runner_counts.open_failed;
            counts.stopped = runner_counts.stopped;
            counts.service_refused = runner_counts.service_refused;
            counts.optout_refused = runner_counts.optout_refused;
            ++counts.passes;
            if (running && !traced_running) {
                traced_running = true;
                Trace("worker running");
            }
            if (!running) {
                Publish(counts);
                if (!inputs.setting || !inputs.program_open) {
                    Trace("worker stopped stopped=" + std::to_string(counts.stopped) +
                          " refused=" + std::to_string(counts.service_refused));
                    break; // opt-out or exit: stopped in this pass
                }
                // Open failed: try later, still answering an opt-out or exit within one pass.
                const std::uint32_t step = options.pass_ms == 0 ? 1 : options.pass_ms;
                for (std::uint32_t waited = 0; waited < OpenRetryMs && !leaving.load() && g.setting.On();
                     waited += step) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(step));
                }
                continue;
            }
            runner.Worker()->Pass(now, options.pass_ms);
            Publish(counts);
        }
        counts.running = 0;
        Publish(counts);
        finished.store(true);
    }

    VolunteerOptions options;
    std::atomic<bool> leaving{false};
    std::atomic<bool> finished{false};
    std::thread thread;
};

/// The running worker. Guarded by G().mutex: read and written only in SetVolunteering and StopVolunteering under that
/// lock; the worker thread itself never touches it (it reads only atomics and the share and counts under their own
/// mutexes), and a stopping worker is joined after the lock is released.
std::unique_ptr<Worker> g_worker;

} // namespace

bool VolunteeringAvailable() {
    return true;
}

void SetVolunteering(bool on) {
    auto& g = G();
    std::unique_ptr<Worker> ending;
    {
        std::lock_guard lock{g.mutex};
        g.setting.Set(on);
        if (g_worker && (!on || g_worker->Finished())) {
            ending = std::move(g_worker); // off: its stop pass runs below, outside the lock
        }
        if (on && !g_worker && g.program_open.load()) {
            try {
                g_worker = std::make_unique<Worker>(g.options);
            } catch (const std::system_error&) {
                auto counts = VolunteerCount();
                ++counts.open_failed; // no thread: the setting stays on, nothing runs
                Publish(counts);
            }
        }
    }
    ending.reset(); // joins: returns after the worker's stop pass
}

void StopVolunteering() {
    auto& g = G();
    std::unique_ptr<Worker> ending;
    {
        std::lock_guard lock{g.mutex};
        g.program_open.store(false);
        ending = std::move(g_worker);
    }
    ending.reset();
}

void ReopenVolunteering() {
    auto& g = G();
    std::lock_guard lock{g.mutex};
    g.program_open.store(true);
}

void ResetVolunteeringForTests() {
    ReopenVolunteering();
}

#endif // EDEN_P2P_VOLUNTEER

} // namespace Network::P2P
