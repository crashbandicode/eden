// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "monocypher.h"
#include "network/ldn_session_hook.h"
#include "network/p2p/auth.h"
#include "network/p2p/bootstrap_dns.h"
#include "network/p2p/dht_backend.h"
#include "network/p2p/dht_node.h"
#include "network/p2p/lan.h"
#include "network/p2p/os_random.h"
#include "network/p2p/room_v3.h"
#include "network/p2p/session.h"
#include "network/p2p/sha1.h"

namespace Network::P2P {

namespace {

std::uint64_t NowMs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

AnnounceKind KindFor(NatClass nat) {
    // Only clear evidence of endpoint-dependent mapping counts as symmetric. Mixed (Inconsistent) samples, which
    // a single odd or lying node can cause, are treated like Unknown: punchable, never a reason to refuse.
    return nat == NatClass::EndpointDependent ? AnnounceKind::Symmetric : AnnounceKind::Punchable;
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
    if (RoutingColdFromEnvironment()) {
        routing_cold = true;
    }
#ifdef EDEN_P2P_TEST_TOOL
    if (!allow_legacy_for_tests) {
        return;
    }
    if (const char* mode = std::getenv("EDEN_P2P_MODE"); mode && std::string_view{mode} == "b0") {
        baseline_b0 = true;
    }
    if (const char* handoff = std::getenv("EDEN_P2P_HANDOFF")) {
        const std::string_view mode{handoff};
        if (mode == "event") {
            punch.handoff_on_complete = true;
        } else if (mode == "linger") { // recovery switch: the earlier linger hand-off
            punch.handoff_on_complete = false;
        }
    }
    if (const char* v2 = std::getenv("EDEN_P2P_V2"); v2 && std::string_view{v2} == "0") {
        punch.v2 = false;
    }
    if (const char* drop = std::getenv("EDEN_P2P_TEST_DROP_FINAL_ACK"); drop && std::string_view{drop} == "1") {
        test_drop_final_ack = true;
    }
    if (const char* dht = std::getenv("EDEN_P2P_DHT")) {
        const std::string_view name{dht};
        if (name == "jech" || name == "mainline") {
            dht_backend = std::string{name};
        } // anything else keeps the default
    }
#endif
}

Failure DiscoveryTimeout(Role role, std::size_t punchable_values, std::size_t symmetric_values) {
    if (role == Role::Host) {
        return Failure::CodeExpired;
    }
    return punchable_values || symmetric_values ? Failure::NoDirectRoute : Failure::CodeNotFound;
}

bool LanWordsAdmitted(std::optional<std::uint32_t> own_main_acks) {
    return !own_main_acks || *own_main_acks > 0;
}

const char* Describe(Failure failure) {
    switch (failure) {
    case Failure::None:
        return "No error.";
    case Failure::Busy:
        return "Another direct connection is already in progress.";
    case Failure::NoRandomness:
        return "The system random number generator is unavailable.";
    case Failure::NoMemory:
        return "Not enough memory to set up the connection.";
    // The guest endings below are SSC's texts, word for word (SSC's wording is canonical; it must fit the game
    // panel). Outcomes SSC has no counterpart for keep Eden's own text.
    case Failure::InvalidCode:
        return "Enter the 8-character room code";
    case Failure::SocketError:
        return "Could not open a UDP socket.";
    case Failure::DhtUnreachable:
        return "Could not reach the DHT";
    case Failure::CodeNotFound:
        return "Room not found. Check code and version.";
    case Failure::NoDirectRoute:
        return "No direct path to a player";
    case Failure::CodeExpired:
        return "The room expired.";
    case Failure::BothSymmetric:
        return "Both networks use symmetric NAT, so a direct connection is not possible.";
    case Failure::PunchTimeout:
        return "No direct path to a player";
    case Failure::Cancelled:
        return "Cancelled.";
    case Failure::BackendUnavailable:
        return "This build does not include the mainline DHT backend that was requested.";
    case Failure::CodeInvalidOrExpired:
        return "Room not found. Check code and version.";
    case Failure::NoSecureAnswer:
        return "Could not connect. Check code, version and network.";
    case Failure::IncompatibleVersion:
        return "Update required";
    case Failure::RoomFull:
        return "Room full";
    }
    return "Unknown error.";
}

StepTimeline::StepTimeline(Sink sink_, Clock clock_)
    : sink{std::move(sink_)}, clock{clock_ ? std::move(clock_) : Clock{NowMs}}, origin{clock()} {}

std::uint64_t StepTimeline::Now() const {
    return clock();
}

std::uint64_t StepTimeline::Elapsed() const {
    const auto now = clock();
    return now > origin ? now - origin : 0;
}

void StepTimeline::Mark(std::string_view step, std::string_view source) {
    MarkAt(step, Elapsed(), source);
}

void StepTimeline::MarkAt(std::string_view step, std::uint64_t ms, std::string_view source) {
    if (sink) {
        sink(step, ms, source);
    }
}

void StepTimeline::MarkOnce(std::string_view step, std::string_view source) {
    const auto ms = Elapsed();
    {
        std::scoped_lock lock{mutex};
        if (std::find(once.begin(), once.end(), step) != once.end()) {
            return;
        }
        once.emplace_back(step);
    }
    MarkAt(step, ms, source);
}

namespace {
// First gameplay frame: Idle -> (room admitted) AwaitingLdn -> (the game's LDN session in the room connects)
// AwaitingFrame -> (next presented frame) Idle. The frame path reads one atomic; only the frame that wins the
// AwaitingFrame -> Idle exchange takes the mutex, once.
enum : int { GameplayIdle, GameplayAwaitingLdn, GameplayAwaitingFrame };
std::mutex g_gameplay_mutex;
std::shared_ptr<StepTimeline> g_gameplay_timeline;
std::atomic<int> g_gameplay_state{GameplayIdle};

void OnLdnSessionConnected() noexcept {
    int expected = GameplayAwaitingLdn;
    g_gameplay_state.compare_exchange_strong(expected, GameplayAwaitingFrame);
}
} // namespace

void Connection::WipeRoomPassword() noexcept {
    crypto_wipe(room_password.data(), room_password.size());
    room_password.clear();
}

void SetGameplayTimeline(std::shared_ptr<StepTimeline> timeline) {
    std::shared_ptr<StepTimeline> old;
    {
        std::scoped_lock lock{g_gameplay_mutex};
        const bool armed = timeline != nullptr;
        old = std::exchange(g_gameplay_timeline, std::move(timeline));
        g_gameplay_state = armed ? GameplayAwaitingLdn : GameplayIdle;
        Network::LdnSessionHook::Set(armed ? &OnLdnSessionConnected : nullptr);
    }
}

void NoteLdnSessionConnected() {
    OnLdnSessionConnected();
}

void MarkFirstGameplayFrame() {
    if (g_gameplay_state.load(std::memory_order_relaxed) != GameplayAwaitingFrame) {
        return; // the common case every frame: one atomic load
    }
    int expected = GameplayAwaitingFrame;
    if (!g_gameplay_state.compare_exchange_strong(expected, GameplayIdle)) {
        return;
    }
    Network::LdnSessionHook::Set(nullptr);
    std::shared_ptr<StepTimeline> timeline;
    {
        std::scoped_lock lock{g_gameplay_mutex};
        timeline = std::move(g_gameplay_timeline);
    }
    if (timeline) {
        timeline->MarkOnce("first_gameplay_frame", "core");
    }
}

namespace {
/// The secure room runs whenever the session resolves to the mainline backend in a build that links it. The
/// legacy EDP2 path stays for the explicit jech and B0 test switches and adapter-less builds.
bool UsesSecureRoom(const SessionOptions& options) {
    return RoomV3Available() && !options.baseline_b0 && ResolveDhtBackend(options.dht_backend) == "mainline";
}

bool AllowsLegacyRoom([[maybe_unused]] const SessionOptions& options) {
#ifdef EDEN_P2P_TEST_TOOL
    return options.allow_legacy_for_tests;
#else
    return false;
#endif
}
} // namespace

std::uint32_t CeilSeconds(std::uint64_t remaining_ms) {
    const std::uint64_t seconds = remaining_ms / 1000 + (remaining_ms % 1000 != 0 ? 1 : 0);
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(seconds, UINT32_MAX));
}

std::string CountdownText(std::uint32_t seconds) {
    const std::uint32_t ss = seconds % 60;
    return std::to_string(seconds / 60) + (ss < 10 ? ":0" : ":") + std::to_string(ss);
}

CodeDisplay CodeDisplayFromWorker(std::uint32_t state, std::uint32_t remaining_seconds,
                                  std::span<const std::uint8_t, 8> code) {
    CodeDisplay out;
    if (state == static_cast<std::uint32_t>(CodeDisplay::State::Refreshing)) {
        out.state = CodeDisplay::State::Refreshing;
        return out;
    }
    if (state != static_cast<std::uint32_t>(CodeDisplay::State::Current)) {
        return out; // Inactive, or a state this build does not know
    }
    // Show only a code the adapter's own grammar holds canonical; anything else stays Refreshing.
    const std::string_view raw{reinterpret_cast<const char*>(code.data()), code.size()};
    auto canonical = NormalizeRoomCode(raw);
    auto shown = canonical && *canonical == raw ? DisplayRoomCode(*canonical) : std::nullopt;
    if (!shown) {
        out.state = CodeDisplay::State::Refreshing;
        return out;
    }
    out.state = CodeDisplay::State::Current;
    out.code = std::move(*canonical);
    out.shown = std::move(*shown);
    out.remaining_seconds = std::max<std::uint32_t>(remaining_seconds, 1);
    return out;
}

CodeDisplay Session::CodeDisplaySnapshot() const {
    std::scoped_lock lock{display_mutex};
    return display;
}

void Session::PublishCodeDisplay(CodeDisplay snapshot) {
    std::scoped_lock lock{display_mutex};
    display = std::move(snapshot);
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
    case Phase::LookingForVolunteer:
        return "Looking for a volunteer\xE2\x80\xA6";
    case Phase::Connected:
        return "Direct path verified. Joining the room...";
    case Phase::Failed:
        return "Failed";
    }
    return "";
}

std::unique_ptr<Session> Session::Host(SessionOptions options, ProgressFn on_progress,
                                       DoneFn on_done) {
    // The secure room's adapter draws its own (rotating) codes; only the legacy path has one fixed code.
    std::optional<std::string> code;
    if (!UsesSecureRoom(options) && AllowsLegacyRoom(options)) {
        code = GenerateRoomCode();
    }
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
    secure = UsesSecureRoom(options);
    // The product accepted Create/Join now; every mark counts from here.
    timeline = std::make_shared<StepTimeline>(
        [on_mark = options.on_mark, trace = options.trace](std::string_view step, std::uint64_t ms,
                                                           std::string_view source) {
            if (on_mark) {
                on_mark(step, ms, source);
            } else if (trace) {
                trace("mark step=" + std::string{step} + " ms=" + std::to_string(ms) + " src=" +
                      std::string{source});
            }
        },
        options.clock_ms);
    timeline->MarkAt("accepted", 0, "caller");
    if (role == Role::Host && secure) {
        // No code until the adapter's first one is acknowledged by a close DHT node.
        display.state = CodeDisplay::State::Refreshing;
    } else if (role == Role::Host && code.size() == RoomCodeLength) {
        // Legacy path: the host's one code, shown at once and without a countdown until the session ends.
        if (auto shown = DisplayRoomCode(code)) {
            display.state = CodeDisplay::State::Current;
            display.code = code;
            display.shown = std::move(*shown);
        }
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
    std::optional<Connection> connection;
    if (secure) {
        connection = RunSecure(failure);
    } else if (AllowsLegacyRoom(options)) {
        connection = RunInner(failure);
    } else {
        failure = Failure::BackendUnavailable;
    }
    // The code stops before the caller hears the result: admitted, failed or cancelled, nothing is shown or copied.
    PublishCodeDisplay(CodeDisplay{});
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

#ifndef EDEN_P2P_ROOM_V3
    // The code grammar is the adapter's only; a build without it can neither make nor read a code.
    return fail(Failure::BackendUnavailable);
#else
    if (code.empty()) {
        return fail(role == Role::Host ? Failure::NoRandomness : Failure::InvalidCode);
    }
#endif

    // Bootstrap DNS runs alongside the key derivation, never on the packet loop.
    BootstrapResolver resolver;
    resolver.Start(options.bootstrap_nodes, options.bootstrap_dns_timeout_ms);

    set_phase(Phase::DerivingKey);
    const bool b0 = options.baseline_b0;
    if (b0) {
        options.same_nat_path = false; // B0 has no LAN path
    }
    // B0: the lookup target is computed apart from the handshake keys (timed separately in the trace).
    const std::uint64_t target_start = NowMs();
    const Id20 b0_target = b0 ? B0Target(code) : Id20{};
    const std::uint64_t target_ms = NowMs() - target_start;
    const std::uint64_t kdf_start = NowMs();
    RoomKeys keys;
    try {
        keys = DeriveRoomKeys(code, options.kdf);
    } catch (const std::bad_alloc&) {
        return fail(Failure::NoMemory);
    }
    const std::uint64_t kdf_ms = NowMs() - kdf_start;
    if (cancelled) {
        return fail(Failure::Cancelled);
    }

    Nonce16 nonce{};
    if (!OsRandomBytes(nonce.data(), nonce.size())) {
        return fail(Failure::NoRandomness);
    }

    set_phase(Phase::JoiningDht);
    std::string backend_name;
    if (ResolveDhtBackend(options.dht_backend).empty()) {
        return fail(Failure::BackendUnavailable);
    }
    const std::unique_ptr<DhtBackend> dht_owned = MakeDhtBackend(options.dht_backend, backend_name);
    if (!dht_owned) {
        return fail(Failure::NoMemory);
    }
    DhtBackend& dht = *dht_owned;
    if (options.trace) {
        DhtBackend::TraceConfig config;
        config.sink = options.trace;
        const std::string_view tag_label = "trace tag";
        KeyedHash(keys.secret, tag_label, nullptr, 0, config.tag_key.data(), config.tag_key.size());
        // Role-absolute labels, so the host's and guest's traces name the same id the same way.
        const char* kind_names[2] = {"p", "s"};
        if (b0) {
            config.labels.emplace_back(b0_target, "b0");
        }
        for (int k = 0; k < 2; ++k) {
            config.labels.emplace_back(keys.host_ids[k], std::string{"host-"} + kind_names[k]);
            config.labels.emplace_back(keys.guest_ids[k], std::string{"guest-"} + kind_names[k]);
        }
        for (int r = 0; r < 2; ++r) {
            for (int w = 0; w < RoomKeys::LanWords; ++w) {
                config.labels.emplace_back(keys.lan_ids[r][w],
                                           std::string{r == 0 ? "host-lan" : "guest-lan"} + std::to_string(w));
            }
        }
        dht.SetTrace(std::move(config));
    }
    std::string error;
    // Prefer our role's code-derived port, so a peer on the same LAN knows where to send its broadcast PROBE;
    // fall back to an OS-chosen port if it is taken. A fixed test port (EDEN_P2P_LOCAL_PORT) wins.
    const Role peer_role = Other(role);
    const std::uint16_t preferred_port =
        options.local_port != 0 ? options.local_port : (options.same_nat_path ? keys.LanPortFor(role) : 0);
    dht.SetLanMode(options.same_nat_path);
    bool opened = dht.Open(preferred_port, options.allow_loopback, error);
    if (!opened && !error.starts_with("another") && options.local_port == 0 && preferred_port != 0) {
        opened = dht.Open(0, options.allow_loopback, error);
    }
    if (!opened) {
        return fail(error.starts_with("another") ? Failure::Busy : Failure::SocketError);
    }
    const std::uint16_t local_port = dht.LocalPort();
    // B0: one report makes a candidate (a hint only; the handshake still gates the hand-off).
    // Rolling back to the old puncher must also restore its reporter floor.
    // It lacks V2's first-send and retry budgets for single-source hints.
    const auto reporter_floor = options.punch.v2 ? options.min_value_reporters
                                                 : std::max<std::size_t>(2, options.min_value_reporters);
    dht.SetMinReporters(b0 ? 1 : reporter_floor);
    // Re-reports re-arm an expired V2 hint. B0 and the pre-V2 machine keep one delivery per value.
    dht.SetRereportMs(options.punch.v2 && !b0 ? options.rereport_ms : 0);

    // The handshake starts with an unknown NAT class; the class is filled in once it settles.
    Handshake handshake{keys, role, NatClass::Unknown, nonce};
    PunchConfig punch_config = options.punch;
    punch_config.accept_private = options.same_nat_path;
    punch_config.accept_loopback = options.allow_loopback;
    PunchMachine punch{handshake, punch_config};

    std::uint32_t send_failures = 0;
    const auto send_all = [&](const std::vector<Outgoing>& out) {
        for (const auto& o : out) {
            if (!dht.SendTo(o.to, o.data)) {
                ++send_failures;
            }
        }
    };
    const auto on_datagram = [&](const Endpoint& from, std::span<const std::uint8_t> data) {
        const bool was_complete = handshake.Complete();
        auto out = punch.OnDatagram(from, data, NowMs());
        if (options.test_drop_final_ack && !was_complete && handshake.Complete() && !out.empty()) {
            if (options.trace) {
                options.trace("session test drop-final-ack n=" + std::to_string(out.size()));
            }
            return; // the peer must complete through a later PROBE
        }
        // The ACK that completes our side is sent here, on the DHT socket, before any hand-off closes it.
        send_all(out);
    };

    // Our LAN endpoint: the interface the OS routes to the internet through, or, when a tunnel owns that route, the
    // one physical LAN it still routes (PickLanSource, R1152). Route lookups only, nothing sent.
    const std::uint32_t internet_source = LocalAddressTowards(Endpoint{0xC6336401u /* TEST-NET-2 */, 9});
    std::uint32_t route_source = internet_source;
    std::optional<std::uint32_t> broadcast;
    std::vector<InterfaceInfo> interfaces;
    if (options.same_nat_path) {
        interfaces = ListInterfaces(true);
        if (const auto lan_source = SystemLanSource(interfaces, internet_source); lan_source != 0) {
            route_source = lan_source;
        }
        broadcast = PickBroadcast(interfaces, route_source);
    }
    progress.lan_broadcast = broadcast.has_value();
    const Endpoint own_lan{route_source, local_port};
    const auto own_lan_words = options.same_nat_path && own_lan.IsValid() ? EncodeLanEndpoint(keys, role, own_lan)
                                                                          : std::optional<std::array<std::uint16_t, 3>>{};
    std::array<std::uint16_t, 3> peer_lan_words{};
    const Id20& peer_punchable = keys.IdFor(peer_role, AnnounceKind::Punchable);
    const Id20& peer_symmetric = keys.IdFor(peer_role, AnnounceKind::Symmetric);

    const auto strace = [&](const std::string& line) {
        if (options.trace) {
            options.trace("session " + line);
        }
    };
    const std::uint64_t start = NowMs();
    strace(std::string{"start role="} + (role == Role::Host ? "host" : "guest") +
           " broadcast=" + (broadcast ? "1" : "0") + " lan_words=" + (own_lan_words ? "1" : "0") +
           " mode=" + (b0 ? "b0" : "head") + " dht=" + backend_name + " target_ms=" + std::to_string(target_ms) +
           " kdf_ms=" + std::to_string(kdf_ms));
    auto last_state = PunchMachine::State::Waiting;
    const std::uint64_t wait_limit =
        role == Role::Host ? options.host_lifetime_ms : options.guest_find_timeout_ms;
    // The guest keeps searching for its whole find window; punching a first, unworkable path must not cut it
    // short. (The host's window is the code lifetime; its punching stays bounded by the deadline and cap.)
    if (role == Role::Guest) {
        punch.SetDiscoveryOpenUntil(start + wait_limit);
    } else {
        // An unverified entry under the guest's ids (stale, forged, or from before the guest started) must not
        // end the room: when its punch deadline passes without any authentic datagram, wait again.
        punch.SetHintRetryUntil(start + wait_limit);
    }
    // V2: the room deadline alone ends punching, independent of any candidate.
    punch.SetRoomDeadline(start + wait_limit);

    int bootstrap_pinged = 0;
    std::uint64_t first_node_ms = 0;
    bool nat_settled = false;
    NatClass local_nat = NatClass::Unknown;
    std::optional<AnnounceKind> announced_kind;
    std::uint64_t next_broadcast = 0;
    std::uint64_t next_announce = 0;
    std::uint64_t next_search = 0;
    bool found_symmetric_peer = false;
    std::uint64_t symmetric_found_ms = 0;
    bool lan_admitted = false;  // LAN-word ids may start (after the main id's first acknowledged copy)
    bool lan_announced = false; // LAN words announced at least once since admission
    bool lan_looked_up = false; // LAN-word lookups started at least once since admission
    std::uint32_t traced_published = 0;

    while (true) {
        if (cancelled) {
            return fail(Failure::Cancelled);
        }
        const auto now = NowMs();
        const auto state = punch.GetState();
        if (state != last_state) {
            strace("punch state=" + std::to_string(static_cast<int>(state)) +
                   " expired_hints=" + std::to_string(punch.ExpiredHints()));
            last_state = state;
        }
        if (state == PunchMachine::State::Connected) {
            break;
        }
        if (state == PunchMachine::State::TimedOut) {
            return fail(Failure::PunchTimeout);
        }
        const int good = dht.GoodNodes();

        // Bootstrap answers as they arrive (non-blocking); each is pinged at once.
        if (!resolver.Done()) {
            for (const auto& answer : resolver.Take()) {
                const int pinged = answer.ok ? dht.PingNodes(answer.addresses) : 0;
                bootstrap_pinged += pinged;
                strace("dns index=" + std::to_string(answer.index) + " ms=" + std::to_string(answer.ms) +
                       (answer.ok ? " addrs=" + std::to_string(answer.addresses.size()) : std::string{" failed"}) +
                       " pinged=" + std::to_string(pinged));
            }
            if (resolver.Done() && bootstrap_pinged == 0 && !broadcast) {
                return fail(Failure::DhtUnreachable);
            }
        }
        if (good > 0 && first_node_ms == 0) {
            first_node_ms = now;
        }
        // NAT class (BEP 42), alongside everything else. Until it settles we count as punchable.
        if (!nat_settled) {
            const NatClass c = dht.Nat().Classify();
            if (c != NatClass::Unknown || (first_node_ms != 0 && now >= first_node_ms + options.nat_wait_ms)) {
                nat_settled = true;
                local_nat = c;
                handshake.SetLocalNat(c);
                progress.local_nat = c;
                strace("nat class=" + std::to_string(static_cast<int>(c)));
            }
        }
        const AnnounceKind own_kind = KindFor(nat_settled ? local_nat : dht.Nat().Classify());

        const bool discovering =
            state == PunchMachine::State::Waiting || state == PunchMachine::State::Punching;
        // Local discovery: an authenticated PROBE to the LAN broadcast address, at the peer's derived port.
        if (discovering && broadcast && now >= next_broadcast) {
            dht.SendBroadcast(*broadcast, keys.LanPortFor(peer_role), handshake.MakeProbe());
            next_broadcast = now + options.broadcast_interval_ms;
        }
        // Keep announcing and searching while punching: another path (a same-LAN hint, the peer's other
        // entry) may arrive after the first candidate.
        const bool search_ready = dht.SearchReady();
        if (discovering && search_ready && b0) {
            // B0: ONE traversal of the one target, announcing (implied_port) and collecting values. Search()
            // never restarts a running lookup, so this only starts the next one after the last has finished.
            if (now >= next_search) {
                dht.Search(b0_target, true);
                next_search = now + options.search_interval_ms;
            }
        } else if (discovering && search_ready) {
            // The LAN-word ids (three announces, three lookups) share the adapter's send and announce budgets
            // with the main ids. They wait for the main id's first acknowledged copy, so they never delay it
            // (with them racing, the main record reached its close nodes up to 15 s late). A backend that
            // does not report acknowledgements admits them at once. The LAN broadcast is not affected.
            if (!lan_admitted && options.same_nat_path) {
                const auto own = dht.Publication(keys.IdFor(role, own_kind));
                if (LanWordsAdmitted(own ? std::optional<std::uint32_t>{own->acks} : std::nullopt)) {
                    lan_admitted = true;
                    strace("lan-words admitted");
                }
            }
            const bool announce_lan = own_lan_words && lan_admitted; // empty when the same-NAT path is off
            if (now >= next_announce || announced_kind != own_kind || (announce_lan && !lan_announced)) {
                // Announcing (with implied_port) publishes the NAT mapping of this very socket. The LAN words
                // publish the masked LAN endpoint, for a peer behind the same NAT.
                dht.Search(keys.IdFor(role, own_kind), true);
                if (announce_lan) {
                    for (int w = 0; w < RoomKeys::LanWords; ++w) {
                        dht.Search(keys.LanIdFor(role, w), true, false, (*own_lan_words)[w]);
                    }
                    lan_announced = true;
                }
                if (now >= next_announce || announced_kind != own_kind) {
                    strace(std::string{"announce kind="} + (own_kind == AnnounceKind::Punchable ? "p" : "s"));
                    announced_kind = own_kind;
                    next_announce = now + options.announce_interval_ms;
                }
            }
            const bool lookup_lan = options.same_nat_path && lan_admitted;
            if (now >= next_search || (lookup_lan && !lan_looked_up)) {
                // Search() never restarts a running lookup, so this only restarts finished ones.
                dht.Search(peer_punchable, false);
                dht.Search(peer_symmetric, false);
                for (int w = 0; w < RoomKeys::LanWords && lookup_lan; ++w) {
                    dht.Search(keys.LanIdFor(peer_role, w), false);
                }
                lan_looked_up = lookup_lan;
                if (now >= next_search) {
                    next_search = now + options.search_interval_ms;
                }
            }
        }
        {
            Phase shown = Phase::WaitingForPeer;
            if (state != PunchMachine::State::Waiting) {
                shown = Phase::Punching;
            } else if (good == 0) {
                shown = Phase::JoiningDht;
            } else if (!nat_settled) {
                shown = Phase::DetectingNat;
            }
            if (shown != progress.phase) {
                set_phase(shown);
            }
        }

        std::vector<Endpoint> punchable;
        std::vector<Endpoint> symmetric;
        std::vector<DhtBackend::PeerHint> punchable_hints;
        std::vector<DhtBackend::PeerHint> symmetric_hints;
        if (b0) {
            punchable = dht.TakePeers(b0_target);
            // Our own entry comes back under the shared target: drop it by the exact mapped address AND port
            // (never by address alone: two seats can share one public address). Unknown mapping: kept as a hint
            // and counted, since the handshake rejects a self-probe anyway.
            const auto self = dht.Nat().PublicEndpoint();
            for (auto it = punchable.begin(); it != punchable.end();) {
                if (self && *it == *self) {
                    strace("b0 self-drop node=" + dht.Tag(*it));
                    it = punchable.erase(it);
                } else {
                    if (!self) {
                        strace("b0 self-unknown node=" + dht.Tag(*it));
                    }
                    ++it;
                }
            }
        } else if (punch_config.v2) {
            punchable_hints = dht.TakeHints(peer_punchable);
            symmetric_hints = dht.TakeHints(peer_symmetric);
        } else {
            punchable = dht.TakePeers(peer_punchable);
            symmetric = dht.TakePeers(peer_symmetric);
        }
        const bool local_hopeless = nat_settled && KindFor(local_nat) == AnnounceKind::Symmetric;
        if (punch_config.v2) {
            // V2: the symmetric class is telemetry only. Both-symmetric pairs are still probed (a classification
            // can be wrong); only the room deadline ends the attempt.
            if (!symmetric_hints.empty() && local_hopeless && !found_symmetric_peer) {
                found_symmetric_peer = true;
                symmetric_found_ms = now;
                strace("symmetric both=1 (telemetry only)");
            }
        } else if (!symmetric.empty() && local_hopeless) {
            // Two symmetric NATs cannot be punched. Refuse soon, unless another path (a punchable entry or a
            // local discovery) shows up within the grace time.
            if (!found_symmetric_peer) {
                found_symmetric_peer = true;
                symmetric_found_ms = now;
            }
            symmetric.clear();
        }
        if (!punch_config.v2 && found_symmetric_peer && punch.GetState() == PunchMachine::State::Waiting &&
            now >= symmetric_found_ms + options.symmetric_grace_ms) {
            return fail(Failure::BothSymmetric);
        }
        // Same-NAT path over the DHT (a fallback when broadcasts are blocked): the peer's three LAN words, taken
        // only from entries published from our own public address.
        for (int w = 0; w < RoomKeys::LanWords; ++w) {
            for (const auto& entry : dht.TakePeers(keys.LanIdFor(peer_role, w))) {
                if (dht.Nat().SawPublicIp(entry.ip)) {
                    peer_lan_words[w] = entry.port;
                }
            }
        }
        const auto report_candidates = [&](const char* source, std::span<const Endpoint> list) {
            if (options.on_candidate || options.trace) {
                for (const auto& ep : list) {
                    if (std::find(punch.Candidates().begin(), punch.Candidates().end(), ep) ==
                        punch.Candidates().end()) {
                        if (options.on_candidate) {
                            options.on_candidate(source, ep);
                        }
                        strace(std::string{"candidate source="} + source + " node=" + dht.Tag(ep) +
                               " scope=" + std::to_string(static_cast<int>(ScopeOf(ep.ip))));
                    }
                }
            }
            punch.AddCandidates(list, now);
        };
        if (options.same_nat_path &&
            std::all_of(peer_lan_words.begin(), peer_lan_words.end(),
                        [](std::uint16_t v) { return v != 0; })) {
            const Endpoint lan[] = {DecodeLanEndpoint(keys, peer_role, peer_lan_words)};
            // The same-NAT path only ever targets another host on our own directly connected LAN subnet.
            if (lan[0].IsValid() && ScopeOf(lan[0].ip) == AddressScope::Private &&
                OnLanSubnet(interfaces, route_source, lan[0].ip)) {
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
        report_candidates(b0 ? "b0" : "public-punchable", punchable);
        report_candidates("public-symmetric", symmetric);
        if (punch_config.v2) {
            // Explicit insert results: a value counts as delivered only once the punch machine took it. A hint
            // evicted before its first probe is released, so a later report delivers it again.
            const auto offer = [&](const char* source, const std::vector<DhtBackend::PeerHint>& hints) {
                for (const auto& hint : hints) {
                    const auto scope = ScopeOf(hint.ep.ip);
                    if (!(scope == AddressScope::PublicUnicast ||
                          (scope == AddressScope::Loopback && options.allow_loopback))) {
                        continue;
                    }
                    // A re-report (the running lookup still finds the record) re-arms a hint whose window expired.
                    const auto result = punch.AddHint(hint.ep, hint.reporters, now, hint.rereport);
                    if (result != PunchMachine::InsertResult::Inserted &&
                        result != PunchMachine::InsertResult::Upgraded &&
                        result != PunchMachine::InsertResult::Rearmed) {
                        continue;
                    }
                    const bool inserted = result == PunchMachine::InsertResult::Inserted;
                    if (inserted && options.on_candidate) {
                        options.on_candidate(source, hint.ep);
                    }
                    const char* suffix = inserted                                           ? ""
                                         : result == PunchMachine::InsertResult::Upgraded ? " upgraded=1"
                                                                                          : " rearmed=1";
                    strace(std::string{"candidate source="} + source + " node=" + dht.Tag(hint.ep) +
                           " scope=" + std::to_string(static_cast<int>(scope)) +
                           " reporters=" + std::to_string(hint.reporters) + suffix);
                }
            };
            offer("public-punchable", punchable_hints);
            offer("public-symmetric", symmetric_hints);
            for (const auto& ep : punch.TakeEvicted()) {
                dht.Release(peer_punchable, ep);
                dht.Release(peer_symmetric, ep);
            }
        }
        progress.candidates = static_cast<int>(punch.Candidates().size());

        // Give-up rules, only after this pass's alternatives (a late entry, a LAN hint) have been added.
        if (punch.GetState() == PunchMachine::State::Waiting) {
            const bool no_dht = good == 0 && now >= start + options.dht_join_timeout_ms;
            if (no_dht && !broadcast) {
                return fail(Failure::DhtUnreachable);
            }
            if (now >= start + wait_limit) {
                if (found_symmetric_peer) {
                    return fail(Failure::BothSymmetric);
                }
                if (good == 0) {
                    return fail(Failure::DhtUnreachable);
                }
                // V2 can retire every hint before the deadline. Check both peer IDs, not the
                // current candidate list or the shared B0 target (which can include ourselves).
                return fail(DiscoveryTimeout(role, dht.RawValueStats(peer_punchable).first,
                                             dht.RawValueStats(peer_symmetric).first));
            }
        }

        send_all(punch.Tick(now));
        dht.Poll(20, on_datagram);
        if (options.trace) {
            // Counts only: how many DHT nodes hold a fresh acknowledged copy of our main record.
            const auto pub = dht.Publication(keys.IdFor(role, own_kind));
            if (pub && pub->published > traced_published) {
                traced_published = pub->published;
                strace("published n=" + std::to_string(pub->published) + " acks=" + std::to_string(pub->acks));
            }
        }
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
    connection.send_failures = send_failures;
    if (punch_config.handoff_on_complete) {
        try {
            auto frozen = handshake.Freeze();
            if (!frozen) {
                return fail(Failure::PunchTimeout);
            }
            connection.responder = std::make_shared<DirectPathResponder>(*frozen, *peer);
        } catch (const std::bad_alloc&) {
            return fail(Failure::NoMemory);
        }
    }
    if (options.trace) {
        options.trace(std::string{"session handoff mode="} + (punch_config.handoff_on_complete ? "event" : "linger") +
                      " responder=" + (connection.responder ? "1" : "0") +
                      " send_failures=" + std::to_string(send_failures));
        if (punch_config.v2) {
            const auto s = punch.GetV2Stats();
            options.trace("session v2 probes=" + std::to_string(s.probes_sent) +
                          " first=" + std::to_string(s.first_probes) + " retries=" + std::to_string(s.retries) +
                          " verified=" + std::to_string(s.verified_probes) +
                          " preempted=" + std::to_string(s.preempted) +
                          " drops=" + std::to_string(s.overload_drops) + " expired=" + std::to_string(s.expired) +
                          " rearms=" + std::to_string(s.rearms) +
                          " replies=" + std::to_string(s.replies) +
                          " replies_dropped=" + std::to_string(s.replies_dropped));
        }
    }

    strace("connected peer=" + dht.Tag(*peer) + " punch_ms=" + std::to_string(connection.punch_ms));
    // Free the port for Eden's room transport; the NAT mapping to the peer stays open for a while.
    dht.Close();
    progress.peer_nat = connection.peer_nat;
    set_phase(Phase::Connected);
    return connection;
}

} // namespace Network::P2P
