// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// JNI for decentralized rooms by code (src/network/p2p). The Kotlin side starts a session, polls the status text,
// and cancels. On success the ordinary room takes over here. With the multi-member hub the creator hosts the room on
// the hub's socket and stays on its code panel while players join; otherwise the creator hosts a two-member room
// on the punched port. A joiner joins from the adapter's socket. Logs carry no code or address.

#include <jni.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include "jni/control/android_control.h" // standard headers + nlohmann: before any module import
#include "common/logging.h"
#include "network/p2p/dht_backend.h"
#include "network/p2p/hand_over_swap.h"
#include "network/p2p/hub.h"
#include "network/p2p/pair_engine.h"
#include "network/p2p/session.h"
#include "network/p2p/relay_peaks.h"
#include "network/p2p/volunteer.h"

import common.android;
import common.settings;
import network;

namespace P2P = Network::P2P;

namespace {

/// Hosting: this process hosts a multi-member room by code and is in it; the code panel stays up.
enum class P2PState : jint { Idle = 0, Running = 1, Connected = 2, Failed = 3, Hosting = 4 };

struct P2PContext {
    std::mutex mutex;
    std::unique_ptr<P2P::Session> session;
    std::string status;
    P2PState state = P2PState::Idle;
    /// Bumped on every start and cancel; callbacks of an older attempt change nothing.
    std::uint64_t generation = 0;
    /// The running attempt creates a room (true) or joins one (false); room.status's creating/joining.
    bool host = false;
};

P2PContext& Context() {
    static P2PContext context;
    return context;
}

/// The DHT backend a session with these options uses, for the log ("unavailable" when it is not built in).
std::string_view BackendLabel(const P2P::SessionOptions& options) {
    const auto name = P2P::ResolveDhtBackend(options.dht_backend);
    return name.empty() ? std::string_view{"unavailable"} : name;
}

// Cancelled sessions still being joined on a helper thread; a new attempt waits for zero, since only one DHT
// socket may be open.
std::atomic<int> g_closing{0};

void Reap(std::unique_ptr<P2P::Session> old) {
    if (!old) {
        return;
    }
    old->Cancel();
    ++g_closing;
    try {
        std::thread([s = std::move(old)]() mutable {
            s.reset();
            --g_closing;
        }).detach();
    } catch (const std::system_error&) {
        --g_closing; // the failed constructor destroyed the lambda, which joined the worker here
    }
}

/// Opt-in timing trace (`adb shell setprop debug.eden.p2p.trace 1`), the same lines as the desktop tool's
/// --trace: no codes or addresses, endpoints only as tags keyed by the room secret. t is ms since the tap, wall
/// is Unix ms (to align with the other seat's trace).
void EnableTrace(P2P::SessionOptions& options) {
    char value[PROP_VALUE_MAX] = {};
    // Test switch, the Android form of EDEN_P2P_NO_LAN=1 (setprop debug.eden.p2p.nolan 1).
    if (__system_property_get("debug.eden.p2p.nolan", value) > 0 && std::string_view{value} == "1") {
        options.same_nat_path = false;
    }
    value[0] = '\0';
    if (__system_property_get("debug.eden.p2p.trace", value) <= 0 || std::string_view{value} != "1") {
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    options.trace = [t0](const std::string& line) {
        const auto t = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t0)
                           .count();
        const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
        LOG_INFO(Network, "P2P trace t={} wall={} {}", t, wall, line);
    };
}

bool IsCurrent(std::uint64_t gen) {
    auto& c = Context();
    std::scoped_lock lock{c.mutex};
    return c.generation == gen;
}

std::string DottedIp(std::uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 0xff) + "." +
           std::to_string((ip >> 8) & 0xff) + "." + std::to_string(ip & 0xff);
}

// --- planned hand-over (Ruling 704) ---------------------------------------------------------------------------------

/// The latest hand-over text (SSC's wording) and until when it applies (texts 4 and 6 for three seconds).
std::mutex g_hand_over_mutex;
std::string g_hand_over_text;
std::optional<std::chrono::steady_clock::time_point> g_hand_over_until;
/// A creator's hand-over runs on a helper thread (the control or a leave); the control is offered once.
std::atomic<bool> g_handing_over{false};
std::atomic<bool> g_room_closing{false};
/// The last hand-over cancelled before Retire (CreatorHandOver::Cancelled): the room and its creator stay.
std::atomic<bool> g_hand_over_kept{false};

void HandOverLogLine(const std::string& line) {
    LOG_INFO(Network, "{}", line);
}

void ShowHandOverText(P2P::HandOverText text) {
    std::scoped_lock lock{g_hand_over_mutex};
    g_hand_over_text = P2P::HandOverTextOf(text);
    g_hand_over_until.reset();
    if (text == P2P::HandOverText::NotReady || text == P2P::HandOverText::NewHost ||
        text == P2P::HandOverText::NobodyFits) {
        g_hand_over_until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    }
}

void ClearHandOverText() {
    std::scoped_lock lock{g_hand_over_mutex};
    g_hand_over_text.clear();
    g_hand_over_until.reset();
}

void SetStatus(std::uint64_t gen, P2PState state, std::string text);

/// A guest of a room by code: takes the room over, or follows whoever does, for the member's whole stay.
void FollowRoomHandOver(std::uint64_t gen, std::shared_ptr<P2P::CodeRoomPairs> pairs, P2P::SessionOptions options,
                        std::shared_ptr<P2P::StepTimeline> timeline, std::string nickname) {
    try {
        std::thread([gen, engine = std::move(pairs), follow = std::move(options), marks = std::move(timeline),
                     name = std::move(nickname)] {
            auto room = Network::GetRoom().lock();
            auto member = Network::GetRoomMember().lock();
            if (!room || !member) {
                return;
            }
            P2P::FollowHandOvers(*room, member, engine, follow, marks, name, HandOverLogLine,
                                 [gen](P2P::HandOverText text) {
                                     ShowHandOverText(text);
                                     if (text == P2P::HandOverText::YouHost) {
                                         SetStatus(gen, P2PState::Hosting, ""); // its code panel, as a creator's
                                     }
                                 });
        }).detach();
    } catch (const std::system_error&) {
        LOG_WARNING(Network, "P2P: no thread to follow a hand-over");
    }
}

void SetStatus(std::uint64_t gen, P2PState state, std::string text) {
    auto& c = Context();
    std::scoped_lock lock{c.mutex};
    if (c.generation != gen) {
        return; // a cancelled or replaced attempt
    }
    c.state = state;
    c.status = std::move(text);
}

void OnProgress(std::uint64_t gen, const P2P::Progress& p) {
    std::string text = P2P::Describe(p.phase);
    if (p.phase == P2P::Phase::WaitingForPeer || p.phase == P2P::Phase::Punching) {
        text += std::string{"\nYour network: "} + P2P::ToString(p.local_nat);
    }
    SetStatus(gen, P2PState::Running, std::move(text));
}

// Runs on the session's worker thread; never resets the session itself.
void OnDone(std::uint64_t gen, std::optional<P2P::Connection> connection, P2P::Failure failure,
            const std::string& nickname) {
    if (!connection) {
        LOG_WARNING(Network, "P2P: failed: {}", P2P::Describe(failure));
        SetStatus(gen, P2PState::Failed, P2P::Describe(failure));
        return;
    }
    if (!IsCurrent(gen)) {
        LOG_INFO(Network, "P2P: connected after cancel; not joining");
        return;
    }
    // The room password is the session's own (the adapter's password exporter): never typed, shown or logged.
    // Eden passes it to Create and Join below, then wipes it.
    auto& c = *connection;
    LOG_INFO(Network, "P2P: connected as {} local_nat={} peer_nat={} punch_ms={}",
             c.role == P2P::Role::Host ? "host" : "guest", P2P::ToString(c.local_nat),
             P2P::ToString(c.peer_nat), c.punch_ms);
    auto member = Network::GetRoomMember().lock();
    if (!member) {
        SetStatus(gen, P2PState::Failed, "Network is not initialised.");
        return;
    }
    const bool hub_host = c.role == P2P::Role::Host && c.hub != nullptr;
    if (hub_host) {
        // The hub owns the socket's datagrams first and admits each member by its seat's proof; only this
        // creator joins by password, over loopback.
        auto room = Network::GetRoom().lock();
        bool created = room && room->SetCodeRoomGate(c.hub) && room->SetAllowedPeers({{"127.0.0.1", 0}});
        if (created) {
            room->SetRawIntercept(c.hub->MakeIntercept());
            created = room->Create("Room by code", "", "", c.local_port, c.room_password, c.capacity, nickname,
                                   {}, {}, std::move(c.socket));
            if (!created) {
                room->ClearRawIntercept();
            }
        }
        if (!created) {
            c.hub.reset(); // the last reference closes the hub
            c.WipeRoomPassword();
            SetStatus(gen, P2PState::Failed, "Could not create the room.");
            return;
        }
        P2P::SetActiveHub(c.hub);
        // R1250 A: the creator's own messages go to its pair engine first once a guest agreed creator links.
        P2P::AttachCreatorPairs(member, c.hub);
        member->Join(nickname, "127.0.0.1", c.local_port, 0, Network::NoPreferredIP, c.room_password,
                     "", {}, [hub = c.hub](std::uint16_t port) { return hub->BindCreator(port); });
    } else if (c.role == P2P::Role::Host) {
        auto room = Network::GetRoom().lock();
        // Event hand-off: answer the peer's late PROBEs on the punched port until admission.
        if (room && c.responder) {
            room->SetRawIntercept(P2P::DirectPathResponder::MakeIntercept(c.responder));
        }
        // Admit only the verified peer's punched tuple and our own local member, before the password. The room
        // adopts the adapter's socket (no close and rebind); a failed Create, or none, closes it once.
        if (!room || !room->SetAllowedPeers({{DottedIp(c.peer.ip), c.peer.port}, {"127.0.0.1", 0}}) ||
            !room->Create("Direct connection", "", "", c.local_port, c.room_password, 2, nickname, {}, {},
                          std::move(c.socket))) {
            if (room) {
                room->ClearRawIntercept();
            }
            c.WipeRoomPassword();
            SetStatus(gen, P2PState::Failed, "Could not create the room on the connected port.");
            return;
        }
        member->Join(nickname, "127.0.0.1", c.local_port, 0, Network::NoPreferredIP,
                     c.room_password);
    } else {
        const auto ip = DottedIp(c.peer.ip);
        if (c.prover) {
            // Multi-member room: answer the host's per-seat challenge; traffic from anyone but the host never
            // reaches ENet.
            member->SetCodeRoomProver(c.prover, c.local_report);
            member->SetCodeRoomCapacity(c.capacity); // the early control cap (R744)
            if (c.pairs) {
                // In-room forwarding is always offered; there is no setting for it (R1241).
                c.pairs->SetRelayConsentSource([] { return true; });
                // With pairs: the same demux, plus direct paths to the other guests.
                P2P::AttachCodeRoomPairs(member, c.pairs, c.peer);
            } else {
                member->SetRawIntercept(P2P::MakeGuestDemux(c.peer));
            }
        } else if (c.responder) {
            member->SetRawIntercept(P2P::DirectPathResponder::MakeIntercept(c.responder));
        }
        // From the adapter's own socket, adopted by the member's ENet host.
        member->Join(nickname, ip.c_str(), c.peer.port, c.local_port, Network::NoPreferredIP,
                     c.room_password, "", std::move(c.socket));
        if (c.pairs) {
            // A guest of a room by code takes the room over, or follows whoever does, if its creator hands it over.
            P2P::SessionOptions follow;
            follow.ApplyTestEnvironment();
            EnableTrace(follow);
            FollowRoomHandOver(gen, c.pairs, std::move(follow), c.timeline, nickname);
        }
    }
    c.WipeRoomPassword();
    // Join returns on ENet connect. Admission and room information arrive separately. A hub's creator is done once
    // it is in its own room; everyone else waits for a second member.
    const std::uint32_t wanted = hub_host ? 1 : 2;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    bool in_room = false;
    while (IsCurrent(gen) && std::chrono::steady_clock::now() < until) {
        const auto state = member->GetState();
        if ((state == Network::RoomMember::State::Joined ||
             state == Network::RoomMember::State::Moderator) &&
            member->GetMemberCount() >= wanted) {
            in_room = true;
            break;
        }
        if (!member->IsConnected()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // Admission, failure or cancellation ends the responder (host: on the real second member only).
    if (c.responder) {
        c.responder->Retire();
        if (c.role == P2P::Role::Host) {
            if (auto room = Network::GetRoom().lock()) {
                room->ClearRawIntercept();
            }
        } else {
            member->ClearRawIntercept();
        }
    }
    if (in_room && c.timeline) {
        c.timeline->MarkOnce("room_admitted", "room"); // timing mark
        P2P::SetGameplayTimeline(c.timeline);
    }
    if (in_room) {
        auto& context = Context();
        std::scoped_lock lock{context.mutex};
        if (context.generation == gen) {
            context.state = hub_host ? P2PState::Hosting : P2PState::Connected;
            context.status = hub_host ? "" : "Connected.";
            return;
        }
    }
    // A refusal (NameCollision, WrongVersion, ...) already ended the wait above (the state left Joining);
    // say which one instead of a generic failure.
    const auto refusal = member->GetJoinRefusal();
    if (member->IsConnected()) {
        member->Leave();
    }
    if (c.role == P2P::Role::Host) {
        if (auto room = Network::GetRoom().lock()) {
            room->Destroy();
        }
    }
    if (refusal) {
        LOG_WARNING(Network, "P2P: the room refused the join: {}", Network::GetErrorStr(*refusal));
        SetStatus(gen, P2PState::Failed,
                  std::string{"Direct path verified, but the room refused the join: "} +
                      Network::DescribeJoinRefusal(*refusal) + ".");
        return;
    }
    SetStatus(gen, P2PState::Failed, "Direct path verified, but room admission failed.");
}

// A finished session's worker has made its last call; joining it here (under the lock) is safe.
void ClearFinished(P2PContext& c) {
    if (c.session && c.state != P2PState::Running) {
        c.session.reset();
    }
}

/// Product-clock step marks in the log: a step name and elapsed ms only (always on; nothing sensitive).
void EnableMarks(P2P::SessionOptions& options) {
    options.on_mark = [](std::string_view step, std::uint64_t ms, std::string_view source) {
        LOG_INFO(Network, "P2P mark step={} ms={} src={}", step, ms, source);
    };
}

/// The app's private files directory (Context.filesDir: no external storage, outside the backup rules),
/// set by the Kotlin side before a room starts. Empty: persistence is unavailable.
std::mutex g_routing_mutex;
std::string g_routing_dir;

/// Persistent routing state is on whenever a private directory is known, unless `setprop debug.eden.p2p.routing_off 1`
/// (the Android form of the desktop setting set to false). `debug.eden.p2p.cold` 1 is the permanent cold switch and
/// always wins (EDEN_P2P_COLD=1 on desktop). Property names carry no data.
void EnableRoutingCache(P2P::SessionOptions& options) {
    char value[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.eden.p2p.cold", value) > 0 && std::string_view{value} == "1") {
        options.routing_cold = true;
    }
    value[0] = '\0';
    // On by default; `setprop debug.eden.p2p.routing_off 1` turns it off. The cold switch above
    // still wins over both: the session makes no storage call when it is set.
    if (__system_property_get("debug.eden.p2p.routing_off", value) > 0 && std::string_view{value} == "1") {
        return;
    }
    std::string dir;
    {
        std::scoped_lock lock{g_routing_mutex};
        dir = g_routing_dir;
    }
    if (!dir.empty()) {
        options.routing_store = P2P::ProcessRoutingStore(std::filesystem::path{dir} / std::string{P2P::RoutingFileName});
    }
}

bool CanStart() {
    if (g_closing.load() != 0) {
        return false; // the previous attempt is still releasing its socket; the UI may retry
    }
    auto member = Network::GetRoomMember().lock();
    return member && member->GetState() != Network::RoomMember::State::Joining &&
           !member->IsConnected();
}

void Wipe(std::string& text) {
    std::fill(text.begin(), text.end(), '\0');
}

/// The canonical code of the intact entry bytes (explicit length, so an embedded NUL reaches the adapter),
/// or nullopt. The temporary copy of the entry is wiped. Never logged.
std::optional<std::string> CanonicalFromBytes(JNIEnv* env, jbyteArray code) {
    if (code == nullptr) {
        return std::nullopt;
    }
    const jsize length = env->GetArrayLength(code);
    std::string raw(static_cast<std::size_t>(length), '\0');
    if (length > 0) {
        env->GetByteArrayRegion(code, 0, length, reinterpret_cast<jbyte*>(raw.data()));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            Wipe(raw);
            return std::nullopt;
        }
    }
    auto canonical = P2P::NormalizeRoomCode(std::string_view{raw.data(), raw.size()});
    Wipe(raw);
    return canonical;
}

} // namespace

namespace AndroidP2P {

/// Leave (AndroidMultiplayer::NetPlayLeaveRoom): when this device hosts a room by code with guests and has not handed
/// it over yet, hands it over first (Ruling 704) and then calls `close` (leave and destroy, as before) on a helper
/// thread; true when it took over the leave.
bool HandOverOnLeave(std::function<void()> close) {
    if (g_room_closing.load()) {
        return true;
    }
    const auto hub = P2P::ActiveHub();
    auto member = Network::GetRoomMember().lock();
    auto room = Network::GetRoom().lock();
    if (!member || !room || (!hub && !member->IsCodeRoomMember() && !member->CodeSwapRunning())) {
        return false;
    }
    if (g_room_closing.exchange(true)) {
        return true;
    }
    // Remember an in-flight request even if it finishes before the close worker runs.
    const bool joining = g_handing_over.load();
    const bool startable = !joining && hub && hub->CanHandOver() && member->GetMemberCount() >= 2;
    ++g_closing; // a new room waits until this one is closed
    try {
        std::thread([hub, member, startable, joining, finish = std::move(close)] {
            bool kept = false;
            if (startable && !g_handing_over.exchange(true)) {
                kept = P2P::LeaveKeepsRoom(
                    P2P::HandOverRoom(hub, member, HandOverLogLine, P2P::LeaveStatus(ShowHandOverText)));
                g_hand_over_kept.store(kept);
                g_handing_over.store(false);
            } else if (joining || startable || g_handing_over.load()) {
                // The control's hand-over is under way: the leave waits for it, at most the window.
                kept = P2P::KeepAfterConcurrentHandOver(hub, g_handing_over, g_hand_over_kept) &&
                       P2P::LeaveKeepsRoom(P2P::CreatorHandOver::Cancelled);
            }
            // R48: Leave leaves. Whatever the hand-over ended in (LeaveKeepsRoom), the room closes for everyone with the
            // normal notice; a cancelled hand-over keeps a room only from the hand-over control (R837 2(c)).
            if (kept) {
                LOG_INFO(Network, "Kept the room by code after a cancelled hand-over");
            } else {
                finish();
                ClearHandOverText();
            }
            --g_closing;
            g_room_closing.store(false);
        }).detach();
    } catch (const std::system_error&) {
        --g_closing;
        g_room_closing.store(false);
        return false;
    }
    return true;
}

Control::RoomSnapshot ControlSnapshot() {
    // The same reading as the desktop window's (P2PRoomWindow::ControlSnapshot); the code is only copied into the
    // snapshot, which room.code alone hands out.
    using Role = Control::RoomSnapshot::Role;
    Control::RoomSnapshot room;
    const auto take_code = [&room](const P2P::CodeDisplay& shown) {
        if (shown.HasCode()) {
            room.code = shown.shown;
            if (shown.remaining_seconds) {
                room.seconds_left = static_cast<int>(*shown.remaining_seconds);
            }
        }
    };
    auto& c = Context();
    const auto member = Network::GetRoomMember().lock();
    if (const auto hub = P2P::ActiveHub()) {
        room.role = Role::Creator;
        const auto seats = hub->Seats();
        room.members = static_cast<int>(seats.members);
        room.capacity = static_cast<int>(seats.capacity);
        room.attaching = static_cast<int>(seats.attaching);
        room.new_code = hub->CanRequestCode();
        if (!hub->AdmitsNewPlayers()) {
            room.admission = "closed";
        } else if (hub->Admission() == P2P::HubAdmission::Open) {
            room.admission = "open";
            take_code(hub->Display());
        } else {
            room.admission = hub->Admission() == P2P::HubAdmission::Ended ? "ended" : "stopped";
        }
        return room;
    }
    {
        std::scoped_lock lock{c.mutex};
        if (c.state == P2PState::Failed) {
            room.failure = c.status;
        }
        if (c.session && c.state == P2PState::Running) {
            room.progress = c.status;
            room.role = c.host ? Role::Creating : Role::Joining;
            if (c.host) {
                take_code(c.session->CodeDisplaySnapshot());
            }
            return room;
        }
    }
    if (member && member->IsConnected()) {
        room.role = member->IsCodeRoomMember() ? Role::Guest : Role::OtherRoom;
        room.members = static_cast<int>(member->GetMemberCount());
        room.capacity = static_cast<int>(member->GetRoomInformation().member_slots);
    } else if (member && member->GetState() == Network::RoomMember::State::Joining) {
        room.role = Role::Joining;
    }
    return room;
}

bool ControlCodeValid(const std::string& code) {
    if (code.find_first_not_of(" \t\r\n") == std::string::npos) {
        return false;
    }
    auto canonical = P2P::NormalizeRoomCode(std::string_view{code});
    if (!canonical) {
        return false;
    }
    Wipe(*canonical);
    return true;
}

} // namespace AndroidP2P

extern "C" {

/// The explicit "Hand over room" control: the creator of a room by code with guests, once. Never blocks.
JNIEXPORT jboolean JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PHandOver(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    const auto hub = P2P::ActiveHub();
    auto member = Network::GetRoomMember().lock();
    if (!hub || !member || g_room_closing.load() || !hub->CanHandOver() || g_handing_over.exchange(true)) {
        return JNI_FALSE;
    }
    try {
        std::thread([hub, member] {
            g_hand_over_kept.store(P2P::HandOverRoom(hub, member, HandOverLogLine, ShowHandOverText) ==
                                   P2P::CreatorHandOver::Cancelled);
            g_handing_over.store(false);
        }).detach();
    } catch (const std::system_error&) {
        g_handing_over.store(false);
        return JNI_FALSE;
    }
    return JNI_TRUE;
}

/// True while a leave taken over by a hand-over (netPlayLeaveRoom returned true) has not finished: it then either
/// left and closed the room or, after a cancelled hand-over, kept it (Ruling 851).
JNIEXPORT jboolean JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayLeavePending(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    return g_room_closing.load() ? JNI_TRUE : JNI_FALSE;
}

/// Whether the hosted room offers the "Hand over room" control now (creator with guests, not handed over yet).
JNIEXPORT jboolean JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PHandOverOffered(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    const auto hub = P2P::ActiveHub();
    if (!hub || g_room_closing.load() || g_handing_over.load() || hub->Seats().members < 2) {
        return JNI_FALSE;
    }
    return hub->CanHandOver() ? JNI_TRUE : JNI_FALSE;
}

/// The hand-over's line (SSC's wording), in place of the room-code line while it applies; "" when none.
JNIEXPORT jstring JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PHandOverText(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    std::string text;
    {
        std::scoped_lock lock{g_hand_over_mutex};
        if (g_hand_over_until && std::chrono::steady_clock::now() >= *g_hand_over_until) {
            g_hand_over_text.clear();
            g_hand_over_until.reset();
        }
        text = g_hand_over_text;
    }
    return Common::Android::ToJString(env, text);
}

/// Records the app's private files directory (Context.filesDir) for the routing cache file.
JNIEXPORT void JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PSetPrivateDir(
    JNIEnv* env, [[maybe_unused]] jobject obj, jstring directory) {
    const auto path = Common::Android::GetJString(env, directory);
    std::scoped_lock lock{g_routing_mutex};
    g_routing_dir = path;
}

/// Starts a room. The code (rotating, in the secure room) is read with netPlayP2PCodeDisplay; never returned here.
JNIEXPORT jboolean JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PCreate(
    JNIEnv* env, [[maybe_unused]] jobject obj, jstring username) {
    auto& c = Context();
    std::scoped_lock lock{c.mutex};
    ClearFinished(c);
    if (c.session || !CanStart()) {
        return JNI_FALSE;
    }
    const auto nickname = Common::Android::GetJString(env, username);
    P2P::SessionOptions options;
    options.ApplyTestEnvironment();
    EnableTrace(options);
    EnableMarks(options);
    EnableRoutingCache(options);
    options.OfferCodeRoomAdmission(); // 0.3.2 (Ruling 1289 C2): member and outside admission, creator side
    LOG_INFO(Network, "P2P: creating a room backend={}", BackendLabel(options));
    c.state = P2PState::Running;
    c.host = true;
    c.status = P2P::Describe(P2P::Phase::DerivingKey);
    const auto gen = ++c.generation;
    // The callbacks take the context lock themselves; the session starts its worker here, under our lock,
    // but the worker blocks on that lock at most until this function returns.
    c.session = P2P::Session::Host(
        options, [gen](const P2P::Progress& p) { OnProgress(gen, p); },
        [gen, nickname](std::optional<P2P::Connection> conn, P2P::Failure f) {
            OnDone(gen, std::move(conn), f, nickname);
        });
    return JNI_TRUE;
}

/// Whether the bytes are a room code in any accepted entry form, by the adapter's grammar. No network work;
/// the code is neither kept nor logged.
JNIEXPORT jboolean JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PCodeValid(
    JNIEnv* env, [[maybe_unused]] jobject obj, jbyteArray code) {
    auto canonical = CanonicalFromBytes(env, code);
    if (!canonical) {
        return JNI_FALSE;
    }
    Wipe(*canonical);
    return JNI_TRUE;
}

/// The display form "XXXX-XXXX" of the entry bytes when they are a complete valid code, else "".
JNIEXPORT jstring JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PCodeDisplayOf(
    JNIEnv* env, [[maybe_unused]] jobject obj, jbyteArray code) {
    auto canonical = CanonicalFromBytes(env, code);
    if (!canonical) {
        return Common::Android::ToJString(env, std::string{});
    }
    auto shown = P2P::DisplayRoomCode(*canonical);
    Wipe(*canonical);
    if (!shown) {
        return Common::Android::ToJString(env, std::string{});
    }
    jstring result = Common::Android::ToJString(env, *shown);
    Wipe(*shown);
    return result;
}

JNIEXPORT jboolean JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PJoin(
    JNIEnv* env, [[maybe_unused]] jobject obj, jbyteArray code, jstring username) {
    auto& c = Context();
    std::scoped_lock lock{c.mutex};
    ClearFinished(c);
    auto code_text = CanonicalFromBytes(env, code);
    if (!code_text) {
        return JNI_FALSE;
    }
    if (c.session || !CanStart()) {
        Wipe(*code_text);
        return JNI_FALSE;
    }
    const auto nickname = Common::Android::GetJString(env, username);
    P2P::SessionOptions options;
    options.ApplyTestEnvironment();
    EnableTrace(options);
    EnableMarks(options);
    EnableRoutingCache(options);
    options.OfferCodeRoomAdmission(); // 0.3.2 (Ruling 1289 C2): member and outside admission, guest side
    LOG_INFO(Network, "P2P: joining a room backend={}", BackendLabel(options));
    c.state = P2PState::Running;
    c.host = false;
    c.status = P2P::Describe(P2P::Phase::DerivingKey);
    const auto gen = ++c.generation;
    c.session = P2P::Session::Join(
        *code_text, options, [gen](const P2P::Progress& p) { OnProgress(gen, p); },
        [gen, nickname](std::optional<P2P::Connection> conn, P2P::Failure f) {
            OnDone(gen, std::move(conn), f, nickname);
        });
    Wipe(*code_text);
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PMainlineAvailable(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    return P2P::MainlineDhtAvailable() ? JNI_TRUE : JNI_FALSE;
}

// 0.3.2 volunteering (network/p2p/volunteer.h): the setting applies at once; leaving Eden stops it in the same pass.
JNIEXPORT void JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PSetVolunteering(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj, jboolean on) {
    // Both callers (the main screen's start and the setting's item) run with Eden's screen open. The process outlives
    // a finished main screen, whose end stopped volunteering: the next screen counts as the program open again.
    P2P::ReopenVolunteering();
    // 0.3.2 relay peaks (network/p2p/relay_peaks.h), as the desktop frontend: Super Smash Bros. Ultimate's figures,
    // measured in a room of eight at 64 copies/s (one routed pair 87,456 B, a join tunnel 26,238 B per other member,
    // per 1.071 s window). This call runs at the main screen's start, before any room.
    P2P::SetRelayPeaks({.pair_bytes = 87'456, .tunnel_bytes_per_member = 26'238});
    P2P::SetVolunteering(on == JNI_TRUE);
    LOG_INFO(Network, "P2P: volunteering {}", on == JNI_TRUE ? "on" : "off");
}

JNIEXPORT void JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PStopVolunteering(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    P2P::StopVolunteering();
}

JNIEXPORT jboolean JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PVolunteeringAvailable(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    return P2P::VolunteeringAvailable() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PVolunteerSettingName(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    return Common::Android::ToJString(env, P2P::Volunteering::SettingName);
}

JNIEXPORT jstring JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PVolunteerSettingText(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    return Common::Android::ToJString(env, P2P::Volunteering::SettingText);
}

JNIEXPORT jstring JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PStatus(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    auto& c = Context();
    std::scoped_lock lock{c.mutex};
    return Common::Android::ToJString(env, c.status);
}

/// The host's code snapshot in one string, so what is shown and what is copied cannot differ:
/// "state,seconds,code". state 0 inactive, 1 refreshing, 2 current; seconds 0 means no countdown (the code does
/// not rotate); code is the display form "XXXX-XXXX" for state 2 and empty otherwise. Never logged.
JNIEXPORT jstring JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PCodeDisplay(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    P2P::CodeDisplay shown;
    if (const auto hub = P2P::ActiveHub()) {
        shown = hub->Display();
    } else {
        auto& c = Context();
        std::scoped_lock lock{c.mutex};
        if (c.session && c.state == P2PState::Running) {
            shown = c.session->CodeDisplaySnapshot();
        }
    }
    std::string text = "0,0,";
    if (shown.HasCode()) {
        // The display form "XXXX-XXXX" (adapter formatting); the dialog shows and copies exactly this.
        text = "2," + std::to_string(shown.remaining_seconds.value_or(0)) + "," + shown.shown;
    } else if (shown.state == P2P::CodeDisplay::State::Refreshing) {
        text = "1,0,";
    }
    return Common::Android::ToJString(env, text);
}

/// Timing: the dialog has just put a new code on screen.
JNIEXPORT void JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PMarkCodeShown(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    std::shared_ptr<P2P::StepTimeline> timeline;
    {
        auto& c = Context();
        std::scoped_lock lock{c.mutex};
        if (c.session && c.state == P2PState::Running) {
            timeline = c.session->Timeline();
        }
    }
    if (timeline) {
        timeline->Mark("code_shown", "ui");
    }
}

JNIEXPORT jint JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PState(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    auto& c = Context();
    std::scoped_lock lock{c.mutex};
    if (c.state == P2PState::Hosting && !P2P::ActiveHub()) {
        c.state = P2PState::Idle; // the hosted room has closed
        ClearHandOverText();
    }
    return static_cast<jint>(c.state);
}

/// The most players of a room by code, this player included: 8 with the multi-member hub, else 2.
JNIEXPORT jint JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PCapacity(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    return static_cast<jint>(P2P::HubAvailable() ? P2P::HubCapacity : 2);
}

/// The hosted room's seats as "members,capacity,ended,new" (ended 1 once the code expired, 2 in a handed-over room,
/// which admits nobody new: Ruling 710; new 1 while "New code" can be pressed), or "" with no hosted room.
JNIEXPORT jstring JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PHubSeats(
    JNIEnv* env, [[maybe_unused]] jobject obj) {
    std::string text;
    if (const auto hub = P2P::ActiveHub()) {
        const auto seats = hub->Seats();
        const char* ended = !hub->AdmitsNewPlayers()                          ? "2"
                            : hub->Admission() == P2P::HubAdmission::Ended ? "1"
                                                                            : "0";
        text = std::to_string(seats.members) + "," + std::to_string(seats.capacity) + "," + ended +
               (hub->CanRequestCode() ? ",1" : ",0");
    }
    return Common::Android::ToJString(env, text);
}

/// Whether the room this device is in is a room by code (hosted here, or joined with a seat proof).
JNIEXPORT jboolean JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PCodeRoom(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    const auto member = Network::GetRoomMember().lock();
    return (P2P::ActiveHub() || (member && member->IsCodeRoomMember())) ? JNI_TRUE : JNI_FALSE;
}

/// The host's explicit request for a fresh code; members stay. Ignored while a renewal runs, for 10 s after a code
/// appeared and in a handed-over room (the hub refuses it).
JNIEXPORT void JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PNewCode(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    if (const auto hub = P2P::ActiveHub()) {
        hub->RequestReopen();
    }
}

/// Cancels a running session, or clears a finished one. Never blocks the caller: the worker is joined on a
/// helper thread, and its late callbacks are ignored (older generation).
JNIEXPORT void JNICALL Java_org_yuzu_yuzu_1emu_network_NetPlayManager_netPlayP2PCancel(
    [[maybe_unused]] JNIEnv* env, [[maybe_unused]] jobject obj) {
    std::unique_ptr<P2P::Session> old;
    {
        auto& c = Context();
        std::scoped_lock lock{c.mutex};
        ++c.generation;
        old = std::move(c.session);
        if (c.state == P2PState::Running) {
            c.state = P2PState::Idle;
            c.status = P2P::Describe(P2P::Failure::Cancelled);
        } else if (c.state != P2PState::Connected && c.state != P2PState::Hosting) {
            c.state = P2PState::Idle;
        }
    }
    Reap(std::move(old));
}

} // extern "C"
