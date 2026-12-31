// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

module;

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <array>
#include <cstring>
#include <list>
#include <mutex>
#include <set>
#include <thread>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/assert.h"
#include "common/logging.h"

// broken GCC workaround(?)
#if defined(__MINGW32__) && defined(ARCHITECTURE_x86_64)
#include <immintrin.h>
#endif

#include "enet/enet.h"
#include "network/code_room_channels.h"
#include "network/code_room_gate.h"
#include "network/enet_adopt.h"
#define EDEN_RAW_INTERCEPT_ENET
#include "network/admission_tunnel.h"
#include "network/raw_intercept.h"
#include "network/standby_leg_enet.h"

module network;

import :packet;
import :member;
import :room;
import :types;

import common.types;

namespace Network {

constexpr u32 ConnectionTimeoutMs = 5000;
constexpr u32 ConnectionSliceMs = 50;
constexpr u32 InitialRoundTripMs = 50;
/// How long a member waits for the room to acknowledge its last packets before it lets the connection go (the
/// detach path's DropConnection, and the LDN goodbye before a Leave).
constexpr auto LastPacketsWait = std::chrono::milliseconds(1000);

namespace {
/// 0.3.2: ENet's outgoing hook on a member whose room connection runs in a tunnel. The room's peer goes through the
/// tunnel (sealed, to the destination it names); every other peer of the host keeps ENet's own send.
int ENET_CALLBACK TunnelOutgoing(ENetHost* host, void* context, const ENetAddress* address, const ENetBuffer* buffers,
                                 std::size_t count) {
    auto* tunnel = static_cast<AdmissionTunnel*>(context);
    if (tunnel == nullptr || ENET_NET_TO_HOST_32(address->host) != tunnel->PeerIp() ||
        address->port != tunnel->PeerPort()) {
        return enet_socket_send(host->socket, address, buffers, count);
    }
    std::array<u8, ENET_PROTOCOL_MAXIMUM_MTU> flat;
    std::size_t size = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (buffers[i].dataLength > flat.size() - size) {
            return 0; // larger than any MTU: not sent (ENet treats it as lost)
        }
        std::memcpy(flat.data() + size, buffers[i].data, buffers[i].dataLength);
        size += buffers[i].dataLength;
    }
    return tunnel->Send(static_cast<std::uintptr_t>(host->socket), flat.data(), size);
}

std::mutex g_ldn_goodbye_mutex;
std::vector<std::pair<const void*, LdnGoodbye>> g_ldn_goodbyes;
} // namespace

void SetLdnGoodbye(const void* owner, LdnGoodbye goodbye) {
    std::lock_guard lock(g_ldn_goodbye_mutex);
    std::erase_if(g_ldn_goodbyes, [owner](const auto& entry) { return entry.first == owner; });
    if (goodbye) {
        g_ldn_goodbyes.emplace_back(owner, std::move(goodbye));
    }
}

class RoomMember::RoomMemberImpl {
public:
    void SetState(const State new_state) noexcept {
        if (state != new_state) {
            state = new_state;
            Invoke<State>(state);
        }
    }

    void SetError(const Error new_error) noexcept {
        last_error = static_cast<int>(new_error);
        Invoke<Error>(new_error);
    }

    void SetIdleWithError(const Error error) noexcept {
        // A waiter or state callback that observes Idle must also see why the visit ended.
        last_error = static_cast<int>(error);
        SetState(State::Idle);
        Invoke<Error>(error);
    }

    /// The room's answer ends this connection: a refusal while joining is kept for GetJoinRefusal, and
    /// recorded before the state change so that a caller polling the state sees the reason with it.
    void EndWith(const Error error) noexcept {
        if (handover_shadow.load()) {
            // A shadow has no callbacks: without this line its end reason reaches no log (C15).
            LOG_INFO(Network, "Code room: hand-over join ended state={} error={}", static_cast<int>(state.load()),
                     ErrorName(error));
        }
        if (state == State::Joining) {
            join_refusal = static_cast<int>(error);
        }
        SetIdleWithError(error);
    }

    [[nodiscard]] bool IsConnected() const noexcept {
        return state == State::Joining || state == State::Joined || state == State::Moderator;
    }

    ENetHost* client = nullptr; ///< ENet network interface.
    ENetPeer* server = nullptr; ///< The server peer the client is connected to
    /// Direct (P2P) joins only: raw hook for the punched client socket, installed by the next Join.
    RawIntercept raw_intercept;
    /// Code rooms: the prover for the next Join (set before it) and for the current one (taken by Join).
    std::chrono::steady_clock::time_point join_deadline{};
    CodeRoomProver next_prover;
    CodeRoomProver prover;
    std::optional<CodeRoomLocalReport> next_local_report;
    std::optional<CodeRoomLocalReport> local_report;
    /// Code rooms: the capacity from the host's authenticated Grant for the next Join (0: unknown), and the early
    /// control cap the current visit took from it.
    std::uint32_t next_capacity = 0;
    std::uint32_t visit_capacity = 0; ///< Same Grant across coordinator changes, protected by lifecycle.
    std::atomic<std::size_t> early_limit{EarlyControlFrames};
    /// Code rooms: the Join fields kept until the room's challenge arrives; answered once per connection.
    IPv4Address pending_fake_ip{};
    bool challenge_answered = false;
    std::atomic<bool> code_room_member{false}; ///< The current join uses a prover (for the frontends).
    /// R1250 A: the room creator's own member whose messages its pair engine routes (SetCreatorRouter).
    std::atomic<bool> creator_router{false};
    /// Code rooms: the gate for the next Join and the current one; a challenge waits here until it opens.
    std::function<bool()> next_join_gate;
    std::function<bool()> join_gate;
    std::optional<CodeRoomChallenge> held_challenge;
    /// Code rooms (R732): control goes on channel 1 once the Join result arrived; channel-1 control that came first
    /// waits in early_control (loop thread; freed with the visit). Counts are over this member's life.
    std::atomic<bool> control_admitted{false};
    /// The connection settled on the control channel (set by the loop at the Join result, read by any thread).
    std::atomic<bool> control_channel_open{false};
    EarlyControlQueue early_control;
    std::atomic<u64> control_wrong_channel{0};
    std::atomic<u64> control_gap{0};
    /// What early_control holds now and held at most, published by its owner for any thread to read.
    std::atomic<std::size_t> early_held{0};
    std::atomic<std::size_t> early_held_max{0};
    void NoteEarly() {
        const auto size = early_control.Size();
        early_held = size;
        if (size > early_held_max.load()) {
            early_held_max = size;
        }
    }
    void ClearEarly() {
        early_control.Clear();
        NoteEarly();
    }
    void ResetControl() {
        control_admitted = false;
        control_channel_open = false;
        ClearEarly();
    }
    /// The channel a queued packet goes out on: an admitted member's code-room control on channel 1 when the
    /// connection settled on two channels, everything else on channel 0.
    u8 ChannelFor(const Packet& packet) const {
        const auto* data = static_cast<const u8*>(packet.GetData());
        const bool control = packet.GetDataSize() > 0 && data[0] == IdCodeRoomControl;
        return control && control_admitted.load() && server != nullptr && server->channelCount > ControlChannel
                   ? ControlChannel
                   : RoomChannel;
    }
    /// Code rooms, graceful leave (DESIGN "Graceful-leave carrier"): after Leave the loop keeps this member's old
    /// connection for its departure vote alone, at most DepartureCarrierMs, while the front end already sees Idle.
    RoomMember::CodeRoomDeparture departure;   ///< The visit's hooks (network_mutex).
    std::atomic<bool> lingering{false};        ///< The loop serves the carrier.
    std::atomic<bool> linger_stop{false};      ///< A new Join, Leave, DetachSocket or destruction ends it now.
    bool linger_allowed = true;                ///< False while Join or the destructor leave (lifecycle).
    bool linger_disconnecting = false;         ///< Loop: the vote went out and the disconnect follows it.
    std::chrono::steady_clock::time_point linger_until{};
    std::atomic<u64> departures{0};
    std::atomic<u64> departure_votes{0};
    /// Leave, under lifecycle: when this visit can carry its departure vote, queues the leave notice, shows Idle
    /// and lets the loop run on alone. False: leave as before.
    bool StartLinger();
    /// Loop, under network_mutex: true when the carrier ends now (stopped, deadline, or its vote delivered and the
    /// disconnect done).
    bool ServiceLinger();
    /// Set by DetachSocket: the loop sends what is queued and ends the connection without waiting.
    std::atomic<bool> detaching{false};
    /// SendLdnGoodbye: the loop clears it once nothing queued or unacknowledged is left for the room.
    std::atomic<bool> goodbye_pending{false};
    std::mutex goodbye_mutex;
    std::condition_variable goodbye_sent;

    // --- M3b E2/E3 (see RoomMember::YieldReads) ---
    /// Set while this host does not read its socket: the new reader fills it (network_mutex for the pointer).
    std::shared_ptr<DatagramInbox> inbox;
    ENetAddress inbox_from{};
    /// The socket is not this member's to close (lent to a successor's room, or borrowed by a shadow).
    bool socket_borrowed = false;
    /// A shadow's Join adopts this socket without owning it, and installs this divert first (set by PrepareNext).
    AdoptedSocket::Native borrow = AdoptedSocket::Invalid;
    std::shared_ptr<DatagramInbox> borrow_divert;
    std::shared_ptr<RoomMember> shadow; ///< lifecycle
    /// Stops the loop with the connection up (CommitNext): no Disconnect, no state change.
    std::atomic<bool> handing_off{false};
    /// The previous connection after a commit: serviced by the loop until it left or 1 s passed. Loop thread only.
    struct Retiring {
        ENetHost* client = nullptr;
        ENetPeer* server = nullptr;
        std::shared_ptr<DatagramInbox> inbox;
        ENetAddress from{};
        bool keep_socket = false;
        bool disconnect_sent = false;
        std::chrono::steady_clock::time_point until{};
    };
    std::optional<Retiring> retiring;
    void ServiceRetiring();
    void RetireNow(bool gone);
    /// A shadow's game packets until the commit (bounded; arrival order kept across both kinds).
    struct Held {
        static constexpr std::size_t Limit = 512;
        std::mutex mutex;
        std::vector<std::pair<std::optional<ProxyPacket>, std::optional<LDNPacket>>> items;
        u64 held = 0;
        u64 dropped = 0;
    };
    std::shared_ptr<Held> held;
    mutable std::mutex counts_mutex;
    RoomMember::HandOffCounts last_hand_off{};
    std::shared_ptr<DatagramInbox> last_inbox; ///< counts_mutex
    std::atomic<u64> late_packets{0};
    /// One loop pass's receive: from the socket, or (yielded) from the inbox by injection.
    int ServiceOnce(ENetEvent* event, u32 timeout_ms);
    /// Set by the loop when the old room ended the connection while this member had yielded its reads for a
    /// hand-over: the member stays Joined until CommitNext (or AbortNext reports the loss). Loop thread, or stopped.
    bool old_gone = false;
    bool OldRoomEndedDuringHandOver() {
        if (!inbox || (state != State::Joined && state != State::Moderator)) {
            return false;
        }
        if (!old_gone) {
            LOG_INFO(Network, "Hand-over: the old room ended this connection before the commit");
        }
        old_gone = true;
        return true;
    }
    /// Removes the hooks and destroys the client; a borrowed socket stays open for its owner.
    void DestroyClient() {
        if (client == nullptr) {
            return;
        }
        RawInterceptRegistry::Remove(client);
        if (socket_borrowed) {
            client->socket = ENET_SOCKET_NULL;
        }
        enet_host_destroy(client);
        client = nullptr;
        socket_borrowed = false;
        inbox.reset();
        tunnel.reset(); // the outgoing hook's context, gone with the host
        tunnel_attached = false;
    }
    /// Leaves the uncommitted next room (its connection says goodbye on the shared socket) and frees the shadow.
    void DropShadow() {
        if (shadow) {
            shadow->StopAndJoin();
            shadow.reset();
        }
    }

    /// Code rooms: answers the room's challenge with a Join that carries the proof (loop thread only).
    void HandleJoinChallenge(const ENetEvent* event);
    void AnswerChallenge(const CodeRoomChallenge& challenge);
    /// The loop's last step on DetachSocket: queued packets out, then an immediate disconnect.
    void DropConnection();

    /// Code rooms: the M2 hooks (see RoomMember). Snapshots are taken under the mutex and called outside it.
    struct PendingHooks {
        CodeRoomMessageHandler handler;
        CodeRoomPairRouter router;
        const void* visit = nullptr;
        CodeRoomDeparture departure;
    } next_hooks;
    std::mutex code_room_hooks_mutex;
    std::atomic<const void*> code_visit{nullptr};
    // Swap re-enters Join, which may itself retire the previous visit. Never taken by the ENet thread.
    std::recursive_mutex lifecycle;
    std::atomic<bool> swapping{false};
    std::shared_ptr<const CodeRoomMessageHandler> code_room_handler;
    std::shared_ptr<const CodeRoomPairRouter> code_room_router;
    /// R1250 A: the creator's router as SetCreatorRouter staged it for the next Join (guarded as the two above). Join
    /// installs it again after it ended a previous visit, whose Leave clears the current router.
    std::shared_ptr<const CodeRoomPairRouter> next_creator_router;
    /// 0.3.2: the member's tunnel for its room connection, staged for the next Join (SetNextAdmissionTunnel) and
    /// that visit's (its ENet outgoing hook's context; cleared with the client). Attached once at the Join result.
    std::shared_ptr<Network::AdmissionTunnel> next_tunnel;
    std::shared_ptr<Network::AdmissionTunnel> tunnel;
    bool tunnel_attached = false;
    /// R25: the current visit's tunnel as the game's send path sees it (under code_room_hooks_mutex, set at the
    /// Join, cleared at the Leave): its game copies go to ENet only while the tunnel's window has room for them.
    std::shared_ptr<Network::AdmissionTunnel> game_tunnel;
    struct RawDatagram {
        ENetAddress to;
        std::vector<u8> bytes;
        std::function<void()> failed;
        std::function<bool()> allow;
        std::function<void()> sent; ///< 0.3.2: right after the socket accepted it; as `allow`, it takes no lock.
    };
    std::vector<RawDatagram> raw_datagrams; ///< Guarded by send_list_mutex; sent by the loop.
    void HandleCodeRoomFrame(const ENetEvent* event);
    /// On the Join result: control moves to channel 1, and what waited is handled in arrival order first.
    void DrainEarlyControl();
    /// Parses a complete IdProxyPacket message; nothing for a malformed one.
    static std::optional<ProxyPacket> ParseProxyPacket(std::span<const u8> message);

    /// Information about the clients connected to the same room as us.
    std::atomic<u32> member_count{0};
    MemberList member_information;
    /// Information about the room we're connected to.
    RoomInformation room_information;

    /// The current game name, id and version
    GameInfo current_game_info;

    std::atomic<State> state{State::Idle}; ///< Current state of the RoomMember.
    /// The Error the room refused the current Join with, or -1 (reset by every Join).
    std::atomic<int> join_refusal{-1};
    /// The last Error this member reported, or -1 (reset by every Join), for GetLastError.
    std::atomic<int> last_error{-1};
    /// A PrepareNext shadow: EndWith logs its end reason.
    std::atomic<bool> handover_shadow{false};
    /// Code rooms (C15): challenges received and the last one's length; channel-0 control delivered as the return
    /// greeting, and channel-0 control before the Join result dropped as not the greeting. Over this member's life.
    std::atomic<u64> challenges{0};
    std::atomic<std::size_t> challenge_length{0};
    std::atomic<u64> greetings{0};
    std::atomic<u64> not_greeting{0};

    std::string nickname; ///< The nickname of this member.

    std::string username;              ///< The username of this member.
    mutable std::mutex username_mutex; ///< Mutex for locking username.

    IPv4Address fake_ip; ///< The fake ip of this member.

    std::mutex network_mutex; ///< Mutex that controls access to the `client` variable.
    /// Callers off the network thread that wait for network_mutex (see OutsideLock); the loop lets them in first.
    std::atomic<int> outside_waiters{0};
    struct OutsideLock {
        explicit OutsideLock(RoomMemberImpl& impl_) : impl{impl_} {
            impl.outside_waiters.fetch_add(1, std::memory_order_acq_rel);
            lock = std::unique_lock{impl.network_mutex};
            impl.outside_waiters.fetch_sub(1, std::memory_order_acq_rel);
        }
        RoomMemberImpl& impl;
        std::unique_lock<std::mutex> lock;
    };
    /// Thread that receives and dispatches network packets
    std::optional<std::jthread> loop_thread;
    bool delete_on_exit = false; // loop only, after the facade lost its last owner in a callback
    bool counted_departure = false; // set under network_mutex, consumed once at loop exit
    std::mutex send_list_mutex;  ///< Mutex that controls access to the `send_list` variable.
    std::vector<Packet> send_list; ///< A list that stores all packets to send the async

    template <typename T>
    using CallbackSet = std::set<CallbackHandle<T>>;
    std::mutex callback_mutex; ///< The mutex used for handling callbacks

    class Callbacks {
    public:
        template <typename T>
        CallbackSet<T>& Get();

    private:
        CallbackSet<ProxyPacket> callback_set_proxy_packet;
        CallbackSet<LDNPacket> callback_set_ldn_packet;
        CallbackSet<ChatEntry> callback_set_chat_messages;
        CallbackSet<StatusMessageEntry> callback_set_status_messages;
        CallbackSet<RoomInformation> callback_set_room_information;
        CallbackSet<State> callback_set_state;
        CallbackSet<Error> callback_set_error;
        CallbackSet<Room::BanList> callback_set_ban_list;
    };
    Callbacks callbacks; ///< All CallbackSets to all events

    void StartLoop();

    /**
     * Sends data to the room. It will be send on channel 0 with flag RELIABLE
     * @param packet The data to send
     */
    /// relay: only while a connected code-room member. optional: refused (without ending the visit) once the queue
    /// is half full.
    bool Send(Packet&& packet, bool relay = false, bool optional = false);
    // Six guest pairs may each replay eight retained frames plus control in one pass.
    static constexpr std::size_t CodeQueueLimit = 128;
    std::atomic<bool> outbound_failed{false};

    /**
     * Sends a request to the server, asking for permission to join a room with the specified
     * nickname and preferred fake ip.
     * @params nickname The desired nickname.
     * @params preferred_fake_ip The preferred IP address to use in the room, the NoPreferredIP
     * tells
     * @params password The password for the room
     * the server to assign one for us.
     */
    void SendJoinRequest(const std::string& nickname_,
                         const IPv4Address& preferred_fake_ip = NoPreferredIP,
                         const std::string& password = "", const std::string& token = "",
                         const std::optional<CodeRoomLocalReport>& report = {});

    /**
     * Extracts a MAC Address from a received ENet packet.
     * @param event The ENet event that was received.
     */
    void HandleJoinPacket(const ENetEvent* event);
    /**
     * Extracts RoomInformation and MemberInformation from a received ENet packet.
     * @param event The ENet event that was received.
     */
    void HandleRoomInformationPacket(const ENetEvent* event);

    /**
     * Extracts a ProxyPacket from a received ENet packet.
     * @param event The ENet event that was received.
     */
    void HandleProxyPackets(const ENetEvent* event);

    /**
     * Extracts an LdnPacket from a received ENet packet.
     * @param event The ENet event that was received.
     */
    void HandleLdnPackets(const ENetEvent* event);

    /**
     * Extracts a chat entry from a received ENet packet and adds it to the chat queue.
     * @param event The ENet event that was received.
     */
    void HandleChatPacket(const ENetEvent* event);

    /**
     * Extracts a system message entry from a received ENet packet and adds it to the system message
     * queue.
     * @param event The ENet event that was received.
     */
    void HandleStatusMessagePacket(const ENetEvent* event);

    /**
     * Extracts a ban list request response from a received ENet packet.
     * @param event The ENet event that was received.
     */
    void HandleModBanListResponsePacket(const ENetEvent* event);

    /**
     * Disconnects the RoomMember from the Room
     */
    void Disconnect();

    template <typename T>
    void Invoke(const T& data);

    template <typename T>
    CallbackHandle<T> Bind(std::function<void(const T&)> callback);
};

// RoomMemberImpl
// A carrier can outlive its public owner. Count it before Leave exposes Idle, through final
// socket and hook destruction on a self-release. No new carriers may start during shutdown.
static std::atomic<unsigned> departure_loops{0};

void RoomMember::DrainDepartureLoops() {
    while (const unsigned pending = departure_loops.load()) {
        departure_loops.wait(pending);
    }
}

void RoomMember::RoomMemberImpl::StartLoop() {
    loop_thread.emplace([this](std::stop_token) {
        // Receive packets while the connection is open
        while ((IsConnected() || lingering.load()) && !handing_off.load()) {
            // The loop re-locks at once after each pass and std::mutex is not fair: step aside for callers that
            // wait for it (YieldReads and friends), or they can starve for seconds.
            while (outside_waiters.load(std::memory_order_acquire) > 0) {
                std::this_thread::yield();
            }
            std::lock_guard lock(network_mutex);
            ENetEvent event;
            if (lingering.load() && ServiceLinger()) {
                break;
            }
            if (prover && state == State::Joining && std::chrono::steady_clock::now() >= join_deadline) {
                prover = nullptr;
                EndWith(Error::CouldNotConnect);
                break;
            }
            RawInterceptRegistry::Idle(client);
            ServiceRetiring();
            if (ServiceOnce(&event, 5) > 0) {
                if (lingering.load() && (linger_stop.load() || std::chrono::steady_clock::now() >= linger_until)) {
                    if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                        enet_packet_destroy(event.packet);
                    }
                    if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
                        server = nullptr;
                    }
                    ServiceLinger();
                    break;
                }
                switch (event.type) {
                case ENET_EVENT_TYPE_RECEIVE:
                    if (code_room_member.load() && event.channelID != RoomChannel && event.packet->dataLength != 0 &&
                        event.packet->data[0] != IdCodeRoomControl) {
                        control_wrong_channel.fetch_add(1);
                        enet_packet_destroy(event.packet);
                        break;
                    }
                    if (event.packet->dataLength == 0 ||
                        (lingering.load() && event.packet->data[0] != IdCodeRoomControl)) {
                        enet_packet_destroy(event.packet); // a member that left hears its control alone
                        break;
                    }
                    switch (event.packet->data[0]) {
                    case IdProxyPacket:
                        HandleProxyPackets(&event);
                        break;
                    case IdLdnPacket:
                        HandleLdnPackets(&event);
                        break;
                    case IdChatMessage:
                        HandleChatPacket(&event);
                        break;
                    case IdStatusMessage:
                        HandleStatusMessagePacket(&event);
                        break;
                    case IdRoomInformation:
                        HandleRoomInformationPacket(&event);
                        break;
                    case IdJoinChallenge:
                        HandleJoinChallenge(&event);
                        break;
                    case IdCodeRoomControl:
                    case IdCodeRoomRelay:
                        HandleCodeRoomFrame(&event);
                        break;
                    case IdJoinSuccess:
                    case IdJoinSuccessAsMod:
                        // The join request was successful, we are now in the room.
                        // If we joined successfully, there must be at least one client in the room: us.
                        ASSERT_MSG(member_information.size() > 0,
                                "We have not yet received member information.");
                        prover = nullptr;
                        HandleJoinPacket(&event); // Get the MAC Address for the client
                        if (tunnel && !tunnel_attached) {
                            // 0.3.2: the room accepted this Join over a member's tunnel: the one-time transition.
                            tunnel_attached = true;
                            tunnel->Attached();
                        }
                        if (client->intercept && member_count.load() == 2) {
                            RawInterceptRegistry::Admitted(client);
                        }
                        if (event.packet->data[0] == IdJoinSuccessAsMod) {
                            SetState(State::Moderator);
                        } else {
                            SetState(State::Joined);
                        }
                        DrainEarlyControl(); // before the next control frame is read
                        break;
                    case IdModBanListResponse:
                        HandleModBanListResponsePacket(&event);
                        break;
                    case IdRoomIsFull:
                        EndWith(Error::RoomIsFull);
                        break;
                    case IdNameCollision:
                        EndWith(Error::NameCollision);
                        break;
                    case IdIpCollision:
                        EndWith(Error::IpCollision);
                        break;
                    case IdVersionMismatch:
                        EndWith(Error::WrongVersion);
                        break;
                    case IdWrongPassword:
                        EndWith(Error::WrongPassword);
                        break;
                    case IdCloseRoom:
                        if (OldRoomEndedDuringHandOver()) {
                            break;
                        }
                        SetIdleWithError(Error::RoomClosed); // the host closed it, not a lost connection
                        break;
                    case IdHostKicked:
                        SetIdleWithError(Error::HostKicked);
                        break;
                    case IdHostBanned:
                        EndWith(Error::HostBanned);
                        break;
                    case IdModPermissionDenied:
                        SetError(Error::PermissionDenied);
                        break;
                    case IdModNoSuchUser:
                        SetError(Error::NoSuchUser);
                        break;
                    }
                    enet_packet_destroy(event.packet);
                    break;
                case ENET_EVENT_TYPE_DISCONNECT:
                    if (OldRoomEndedDuringHandOver()) {
                        control_admitted = false;
                        server = nullptr; // the peer is gone; nothing more is sent to it
                        break;
                    }
                    if (lingering.load()) {
                        server = nullptr; // the departure carrier closed: the front end was told long ago
                        lingering = false;
                        break;
                    }
                    if (prover && state == State::Joining) {
                        prover = nullptr;
                        EndWith(Error::CouldNotConnect);
                    } else if (state == State::Joined || state == State::Moderator) {
                        SetIdleWithError(Error::LostConnection);
                    }
                    break;
                case ENET_EVENT_TYPE_NONE:
                    break;
                case ENET_EVENT_TYPE_CONNECT:
                    // The ENET_EVENT_TYPE_CONNECT event can not possibly happen here because we're
                    // already connected
                    ASSERT_MSG(false, "Received unexpected connect event while already connected");
                    break;
                }
            }
            // A held challenge (a returning member reports itself first) is answered once the gate opens.
            if (held_challenge && prover && state == State::Joining && join_gate && join_gate()) {
                const auto challenge = *held_challenge;
                held_challenge.reset();
                AnswerChallenge(challenge);
            }
            std::vector<Packet> packets;
            std::vector<RawDatagram> datagrams;
            {
                std::lock_guard send_lock(send_list_mutex);
                packets.swap(send_list);
                datagrams.swap(raw_datagrams);
            }
            if (lingering.load()) {
                // The member left: only its control (the leave notice and the departure vote) still goes out.
                std::erase_if(packets, [](const Packet& packet) {
                    return packet.GetDataSize() == 0 ||
                           static_cast<const u8*>(packet.GetData())[0] != IdCodeRoomControl;
                });
                datagrams.clear();
            }
            if (!IsConnected() && !lingering.load()) {
                if (detaching.load()) {
                    // Leaving for the next room: what was queued still goes out before the disconnect.
                    std::lock_guard send_lock(send_list_mutex);
                    send_list.insert(send_list.begin(), std::make_move_iterator(packets.begin()),
                                     std::make_move_iterator(packets.end()));
                }
                break;
            }
            if (lingering.load() && (outbound_failed.load() || linger_stop.load() ||
                                     std::chrono::steady_clock::now() >= linger_until)) {
                linger_stop = true;
                ServiceLinger();
                break;
            }
            if (outbound_failed.load()) {
                EndWith(Error::LostConnection);
                break;
            }
            for (const auto& datagram : datagrams) {
                if (datagram.allow && !datagram.allow()) {
                    if (datagram.failed) {
                        datagram.failed();
                    }
                    continue;
                }
                ENetBuffer buffer{};
                buffer.data = const_cast<u8*>(datagram.bytes.data());
                buffer.dataLength = datagram.bytes.size();
                if (enet_socket_send(client->socket, &datagram.to, &buffer, 1) < 0) {
                    LOG_DEBUG(Network, "Code room: a pair datagram could not be sent");
                    if (datagram.failed) {
                        datagram.failed();
                    }
                } else if (datagram.sent) {
                    datagram.sent(); // the socket accepted it: the engine's timing note starts here
                }
            }
            if (server == nullptr) {
                // The old room ended during a hand-over: what the game sends waits for the next room's connection.
                std::lock_guard send_lock(send_list_mutex);
                send_list.insert(send_list.begin(), std::make_move_iterator(packets.begin()),
                                 std::make_move_iterator(packets.end()));
                packets.clear();
            }
            for (auto const& packet : packets) {
                ENetPacket* enetPacket = enet_packet_create(packet.GetData(), packet.GetDataSize(),
                                                            ENET_PACKET_FLAG_RELIABLE);
                if (!enetPacket || enet_peer_send(server, ChannelFor(packet), enetPacket) != 0) {
                    if (enetPacket) {
                        enet_packet_destroy(enetPacket);
                    }
                    // ENet never took ownership. Continuing would skip a sequence on the reliable stream.
                    if (code_room_member.load()) {
                        outbound_failed.store(true);
                        if (lingering.load()) {
                            linger_stop = true;
                            break;
                        }
                        EndWith(Error::LostConnection);
                        break;
                    }
                }
            }
            enet_host_flush(client);
            if (tunnel && server != nullptr && IsConnected()) {
                // FFI-CHANGES-paths R3/R8: the seat's pass gets the age of the oldest reliable data the room has not
                // acknowledged (its one-way loss signal); a resume onto a new lane resends that data at once.
                const auto now_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                    std::chrono::steady_clock::now().time_since_epoch())
                                                                    .count());
                std::uint64_t unacked_since = 0;
                // ENet's own stall start: the oldest unacknowledged send, kept across retransmissions (a timed-out
                // command leaves sentReliableCommands until it is sent again, and each resend refreshes its
                // sentTime), cleared once everything is acknowledged. The clock its timeout disconnect uses.
                if (server->earliestTimeout != 0) {
                    // ENet's 32-bit millisecond clock: the unsigned difference holds across its wrap.
                    const std::uint32_t elapsed = client->serviceTime - server->earliestTimeout;
                    const std::uint64_t age = elapsed < 0x80000000u ? elapsed : 0;
                    unacked_since = now_ms > age ? now_ms - age : 1;
                }
                if (tunnel->ServicePass(now_ms, unacked_since)) {
                    enet_peer_resend_now(server);
                }
            }
            if (goodbye_pending.load() && server != nullptr && enet_list_empty(&server->sentReliableCommands) &&
                enet_list_empty(&server->outgoingCommands) &&
                enet_list_empty(&server->outgoingSendReliableCommands)) {
                bool queued;
                {
                    std::lock_guard send_lock(send_list_mutex);
                    queued = !send_list.empty();
                }
                if (!queued) {
                    std::lock_guard goodbye_lock(goodbye_mutex);
                    goodbye_pending = false; // the room acknowledged the goodbye and everything before it
                    goodbye_sent.notify_all();
                }
            }
            if (IsConnected() && !lingering.load() && !detaching.load() && !handing_off.load() &&
                !outbound_failed.load()) {
                RawInterceptRegistry::Spare(client);
            }
        }
        if (handing_off.load()) {
            return; // CommitNext moves this connection on; nothing is said to the room
        }
        // Release pending frames even if the frontend never calls Leave on a failed join.
        ClearEarly();
        if (retiring) {
            std::lock_guard lock(network_mutex);
            RetireNow(false);
        }
        if (detaching.load()) {
            DropConnection();
        } else {
            Disconnect();
        }
        const bool counted = std::exchange(counted_departure, false);
        if (delete_on_exit) {
            // Last use of this. No callback, lock guard or ENet operation on this state survives
            // this point. The facade released ownership on this loop, so nobody can be joining it.
            std::unique_ptr<RoomMemberImpl> owner{this};
            loop_thread->detach();
            DropShadow();
            DestroyClient();
        }
        if (counted) {
            --departure_loops;
            departure_loops.notify_all();
        }
    });
}

int RoomMember::RoomMemberImpl::ServiceOnce(ENetEvent* event, u32 timeout_ms) {
    if (!inbox) {
        return enet_host_service(client, event, timeout_ms);
    }
    // Yielded: the new reader fills the inbox; injection stays on this thread. ENet still sends, resends and times
    // out on its own (noReceive skips only the socket read and wait).
    if (inbox->Queued() == 0 && enet_list_empty(&client->dispatchQueue)) {
        inbox->WaitFor(std::chrono::milliseconds(timeout_ms));
    }
    inbox->Drain([this](const u8* data, std::size_t size) {
        if (enet_host_inject(client, &inbox_from, data, size) < 0) {
            LOG_DEBUG(Network, "Hand-over: an old-room datagram was not accepted");
        }
    });
    return enet_host_service(client, event, 0);
}

void RoomMember::RoomMemberImpl::ServiceRetiring() {
    if (!retiring) {
        return;
    }
    auto& old = *retiring;
    if (old.inbox) {
        old.inbox->Drain([&old](const u8* data, std::size_t size) {
            (void)enet_host_inject(old.client, &old.from, data, size);
        });
    }
    if (!old.disconnect_sent && old.server != nullptr) {
        enet_peer_disconnect_later(old.server, 0); // after what is still queued for the old room
        old.disconnect_sent = true;
    }
    bool gone = old.server == nullptr;
    ENetEvent event{};
    while (!gone && enet_host_service(old.client, &event, 0) > 0) {
        if (event.type == ENET_EVENT_TYPE_RECEIVE) {
            // R734 item 4: the old room's late messages are never delivered, so never attributed to anyone here.
            enet_packet_destroy(event.packet);
            late_packets.fetch_add(1, std::memory_order_relaxed);
        } else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
            gone = true;
        }
    }
    if (gone || std::chrono::steady_clock::now() >= old.until) {
        RetireNow(gone);
    }
}

bool RoomMember::RoomMemberImpl::StartLinger() {
    if (!linger_allowed || !loop_thread || !code_room_member.load() || !control_admitted.load() ||
        !(state == State::Joined || state == State::Moderator)) {
        return false;
    }
    {
        OutsideLock lock(*this);
        if (!(state == State::Joined || state == State::Moderator) || outbound_failed.load() ||
            server == nullptr || server->state != ENET_PEER_STATE_CONNECTED ||
            server->channelCount <= ControlChannel || retiring || !departure.begin ||
            !departure.begin()) {
            return false;
        }
        Packet notice;
        notice.Write(static_cast<u8>(IdCodeRoomControl));
        notice.Append(CodeRoomLeaveNotice.data(), CodeRoomLeaveNotice.size());
        {
            std::lock_guard send_lock(send_list_mutex);
            send_list.clear(); // nothing the game queued goes out any more
            raw_datagrams.clear();
            send_list.push_back(std::move(notice));
            ++departure_loops;
            counted_departure = true;
            lingering = true; // no concurrent game producer may append after this notice
        }
        linger_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(DepartureCarrierMs);
        linger_disconnecting = false;
        linger_stop = false;
    }
    departures.fetch_add(1);
    LOG_INFO(Network, "Code room: left; the departure vote is carried for at most {} ms", DepartureCarrierMs);
    SetState(State::Idle); // the front end is told at once; the loop runs on for the vote alone
    return true;
}

bool RoomMember::RoomMemberImpl::ServiceLinger() {
    if (server == nullptr) {
        lingering = false;
        return true;
    }
    if (linger_stop.load() || std::chrono::steady_clock::now() >= linger_until) {
        enet_peer_disconnect_now(server, 0); // control shutdown or the deadline: never longer, never reconnected
        server = nullptr;
        lingering = false;
        return true;
    }
    if (!linger_disconnecting && server->state == ENET_PEER_STATE_CONNECTED &&
        departure.voted && departure.voted()) {
        bool queued;
        {
            std::lock_guard send_lock(send_list_mutex);
            queued = !send_list.empty();
        }
        // Once ENet holds nothing unacknowledged, the vote is delivered: the disconnect follows it in order.
        if (!queued && enet_list_empty(&server->sentReliableCommands) &&
            enet_list_empty(&server->outgoingCommands) && enet_list_empty(&server->outgoingSendReliableCommands)) {
            departure_votes.fetch_add(1);
            enet_peer_disconnect_later(server, 0);
            linger_disconnecting = true;
        }
    }
    return false;
}

void RoomMember::RoomMemberImpl::RetireNow(bool gone) {
    if (!retiring) {
        return;
    }
    auto& old = *retiring;
    if (!gone && old.server != nullptr) {
        enet_peer_disconnect_now(old.server, 0);
    }
    if (old.inbox) {
        old.inbox->Close(); // later datagrams from the old room are refused and counted
    }
    RawInterceptRegistry::Remove(old.client);
    if (old.keep_socket) {
        old.client->socket = ENET_SOCKET_NULL; // another host reads and owns it now
    }
    enet_host_destroy(old.client);
    {
        std::lock_guard lock(counts_mutex);
        last_inbox = old.inbox; // its late count keeps growing while the new reader still diverts
    }
    retiring.reset();
}

void RoomMember::RoomMemberImpl::DropConnection() {
    member_count = 0;
    member_information.clear();
    room_information.member_slots = 0;
    room_information.name.clear();
    if (!server) {
        return;
    }
    std::vector<Packet> packets;
    {
        std::lock_guard send_lock(send_list_mutex);
        packets.swap(send_list);
        raw_datagrams.clear();
    }
    for (const auto& packet : packets) {
        ENetPacket* enet_packet =
            enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
        if (enet_packet != nullptr && enet_peer_send(server, ChannelFor(packet), enet_packet) != 0) {
            enet_packet_destroy(enet_packet);
        }
    }
    enet_host_flush(client);
    // A disconnect that reaches the room in the same receive pass as the last packets resets the peer's queues there
    // and drops them (enet_protocol_handle_disconnect), so wait, briefly, until the room has acknowledged them: by
    // then they are dispatched ahead of anything read later. Events that arrive meanwhile belong to the old room.
    const auto until = std::chrono::steady_clock::now() + LastPacketsWait;
    bool gone = false;
    while (!gone && std::chrono::steady_clock::now() < until &&
           (!enet_list_empty(&server->sentReliableCommands) || !enet_list_empty(&server->outgoingCommands) ||
            !enet_list_empty(&server->outgoingSendReliableCommands))) {
        ENetEvent event{};
        if (enet_host_service(client, &event, 10) <= 0) {
            continue;
        }
        if (event.type == ENET_EVENT_TYPE_RECEIVE) {
            enet_packet_destroy(event.packet);
        } else if (event.type == ENET_EVENT_TYPE_DISCONNECT) {
            gone = true;
        }
    }
    if (!gone) {
        enet_peer_disconnect_now(server, 0); // the room learns at once; nothing waits for its answer
    }
    server = nullptr;
}

bool RoomMember::RoomMemberImpl::Send(Packet&& packet, bool relay, bool optional) {
    std::lock_guard lock(send_list_mutex);
    if (lingering.load() && (!optional || packet.GetDataSize() == 0 ||
                             static_cast<const u8*>(packet.GetData())[0] != IdCodeRoomControl)) {
        return false;
    }
    if (outbound_failed.load() || (relay && (!code_room_member.load() || (!IsConnected() && !lingering.load())))) {
        return false;
    }
    if (optional && send_list.size() >= CodeQueueLimit / 2) {
        return false; // the caller keeps it and offers it again; never at the cost of the mandatory traffic
    }
    if (code_room_member.load() && send_list.size() >= CodeQueueLimit) {
        outbound_failed.store(true);
        return false;
    }
    send_list.push_back(std::move(packet));
    return true;
}

void RoomMember::RoomMemberImpl::SendJoinRequest(const std::string& nickname_,
                                                 const IPv4Address& preferred_fake_ip,
                                                 const std::string& password,
                                                 const std::string& token,
                                                 const std::optional<CodeRoomLocalReport>& report) {
    Packet packet;
    packet.Write(static_cast<u8>(IdJoinRequest));
    packet.Write(nickname_);
    packet.Write(preferred_fake_ip);
    packet.Write(network_version);
    packet.Write(password);
    packet.Write(token);
    if (report) {
        packet.Append(report->data(), report->size());
    }
    Send(std::move(packet));
}

void RoomMember::RoomMemberImpl::HandleJoinChallenge(const ENetEvent* event) {
    challenges.fetch_add(1);
    challenge_length = event->packet->dataLength;
    // Only a code-room Join expects a challenge, and only one per connection.
    if (!prover || challenge_answered || state != State::Joining) {
        return;
    }
    if (event->packet->dataLength != sizeof(u8) + CodeRoomChallengeSize) {
        EndWith(Error::UnknownError);
        return;
    }
    challenge_answered = true;
    CodeRoomChallenge challenge{};
    std::copy_n(event->packet->data + sizeof(u8), challenge.size(), challenge.begin());
    if (join_gate && !join_gate()) {
        held_challenge = challenge; // answered by the loop once the gate opens
        return;
    }
    AnswerChallenge(challenge);
}

void RoomMember::RoomMemberImpl::AnswerChallenge(const CodeRoomChallenge& challenge) {
    // Authenticate the exact Join prefix followed by any sealed report trailer.
    Packet fields;
    fields.Write(nickname);
    fields.Write(pending_fake_ip);
    fields.Write(network_version);
    const auto report = std::exchange(local_report, std::nullopt);
    if (report) {
        fields.Append(report->data(), report->size());
    }
    const auto* begin = static_cast<const u8*>(fields.GetData());
    const auto proof = prover(challenge, std::span<const u8>{begin, fields.GetDataSize()});
    if (!proof) {
        EndWith(Error::UnknownError);
        return;
    }
    static constexpr char Hex[] = "0123456789abcdef";
    std::string text(CodeRoomProofSize * 2, '0');
    for (std::size_t i = 0; i < proof->size(); ++i) {
        text[2 * i] = Hex[(*proof)[i] >> 4];
        text[2 * i + 1] = Hex[(*proof)[i] & 0xF];
    }
    SendJoinRequest(nickname, pending_fake_ip, text, "", report);
    // After the Join: the room serves a connection nothing else until it is a member.
    Packet game;
    game.Write(static_cast<u8>(IdSetGameInfo));
    game.Write(current_game_info.name);
    game.Write(current_game_info.id);
    game.Write(current_game_info.version);
    Send(std::move(game));
}

void RoomMember::RoomMemberImpl::HandleRoomInformationPacket(const ENetEvent* event) {
    Packet packet;
    packet.Append(event->packet->data, event->packet->dataLength);

    // Ignore the first byte, which is the message id.
    packet.IgnoreBytes(sizeof(u8)); // Ignore the message type

    RoomInformation info{};
    packet.Read(info.name);
    packet.Read(info.description);
    packet.Read(info.member_slots);
    packet.Read(info.port);
    packet.Read(info.preferred_game.name);
    packet.Read(info.host_username);
    u32 num_members{};
    if (!packet.Read(num_members) || num_members > MaxConcurrentConnections) {
        return;
    }
    MemberList next_members(num_members);
    for (auto& member : next_members) {
        packet.Read(member.nickname);
        packet.Read(member.fake_ip.data(), member.fake_ip.size());
        packet.Read(member.game_info.name);
        packet.Read(member.game_info.id);
        packet.Read(member.game_info.version);
        packet.Read(member.username);
        packet.Read(member.display_name);
        packet.Read(member.avatar_url);
        if (!packet) {
            return;
        }
    }

    room_information.name = info.name;
    room_information.description = info.description;
    room_information.member_slots = info.member_slots;
    room_information.port = info.port;
    room_information.preferred_game = info.preferred_game;
    room_information.host_username = info.host_username;
    member_information = std::move(next_members);
    {
        std::lock_guard lock(username_mutex);
        for (const auto& member : member_information) {
            if (member.nickname == nickname) {
                username = member.username;
                break;
            }
        }
    }
    member_count = num_members;
    if (client->intercept && num_members == 2 &&
        (state == State::Joined || state == State::Moderator)) {
        RawInterceptRegistry::Admitted(client);
    }
    Invoke(room_information);
}

void RoomMember::RoomMemberImpl::HandleJoinPacket(const ENetEvent* event) {
    Packet packet;
    packet.Append(event->packet->data, event->packet->dataLength);

    // Ignore the first byte, which is the message id.
    packet.IgnoreBytes(sizeof(u8)); // Ignore the message type

    // Parse the MAC Address from the packet
    packet.Read(fake_ip);

    // A direct (P2P) room admits a second seat with an already used nickname under a distinct one. The
    // room information sent just before this reply (same reliable channel) lists us by our fake ip; take
    // the name we were admitted under. Ordinary rooms refuse a used name instead, so this changes nothing
    // there. Written before the Joined state is published, like the member list.
    const auto self = std::find_if(member_information.begin(), member_information.end(),
                                   [this](const auto& member) { return member.fake_ip == fake_ip; });
    if (self != member_information.end() && self->nickname != nickname) {
        LOG_INFO(Network, "The room admitted this member under a distinct nickname");
        nickname = self->nickname;
    }
}

void RoomMember::RoomMemberImpl::HandleCodeRoomFrame(const ENetEvent* event) {
    std::shared_ptr<const CodeRoomMessageHandler> handler;
    {
        std::lock_guard lock(code_room_hooks_mutex);
        handler = code_room_handler;
    }
    if (!handler || !*handler || !code_room_member.load()) {
        return; // not a code room, or no M2 session: ignored
    }
    const std::span<const u8> whole{event->packet->data, event->packet->dataLength};
    if (whole[0] == IdCodeRoomRelay) {
        if (RelayChannelAllowed(event->channelID)) {
            (*handler)(whole[0], whole.subspan(1));
        }
        return;
    }
    // Control: channel 1 once admitted; before the Join result channel 0 is admission only and channel 1 waits.
    const auto member_state = state.load();
    const bool admitted = member_state == State::Joined || member_state == State::Moderator || lingering.load();
    const bool greeting = held_challenge && join_gate && ReturnGreeting(whole.subspan(1));
    const bool room_channel = event->channelID == RoomChannel;
    switch (MemberControlVerdict(event->channelID, admitted, greeting)) {
    case ControlVerdict::Deliver:
        if (room_channel) {
            greetings.fetch_add(1);
        }
        (*handler)(whole[0], whole.subspan(1));
        return;
    case ControlVerdict::Drop:
        if (room_channel && member_state == State::Joining && !admitted) {
            not_greeting.fetch_add(1);
        }
        control_wrong_channel.fetch_add(1);
        return;
    case ControlVerdict::Hold:
        break;
    }
    if (early_control.Push(whole) == EarlyControlQueue::Result::Held) {
        NoteEarly();
        return;
    }
    // One frame over the burst, or an oversize one: a prerequisite could be missing, so the visit ends
    // (control_gap) with the could-not-join text, and nothing rejoins by itself.
    control_gap.fetch_add(1);
    ClearEarly();
    LOG_WARNING(Network, "Code room: early control over its bound before the Join result (control_gap)");
    EndWith(Error::CouldNotConnect);
}

void RoomMember::RoomMemberImpl::DrainEarlyControl() {
    control_channel_open = server != nullptr && CodeRoomChannelsReady(server->channelCount);
    control_admitted = code_room_member.load() && control_channel_open.load();
    if (early_control.Size() == 0) {
        ClearEarly();
        return;
    }
    std::shared_ptr<const CodeRoomMessageHandler> handler;
    {
        std::lock_guard lock(code_room_hooks_mutex);
        handler = code_room_handler;
    }
    early_control.Drain([&](std::span<const u8> frame) {
        if (handler && *handler) {
            (*handler)(frame[0], frame.subspan(1));
        }
    });
    NoteEarly();
}

std::optional<ProxyPacket> RoomMember::RoomMemberImpl::ParseProxyPacket(std::span<const u8> message) {
    // type, 2 x (family, ip[4], port), protocol, broadcast, then a u32-sized vector
    constexpr std::size_t fixed = 1 + 2 * (1 + 4 + 2) + 1 + 1 + 4;
    if (message.size() < fixed || message[0] != IdProxyPacket) {
        return std::nullopt;
    }
    Packet packet;
    packet.Append(message.data(), message.size());
    packet.IgnoreBytes(sizeof(u8));
    ProxyPacket proxy_packet{};
    u8 local_family;
    packet.Read(local_family);
    proxy_packet.local_endpoint.family = static_cast<Domain>(local_family);
    packet.Read(proxy_packet.local_endpoint.ip);
    packet.Read(proxy_packet.local_endpoint.portno);
    u8 remote_family;
    packet.Read(remote_family);
    proxy_packet.remote_endpoint.family = static_cast<Domain>(remote_family);
    packet.Read(proxy_packet.remote_endpoint.ip);
    packet.Read(proxy_packet.remote_endpoint.portno);
    u8 protocol_type;
    packet.Read(protocol_type);
    proxy_packet.protocol = static_cast<Protocol>(protocol_type);
    packet.Read(proxy_packet.broadcast);
    u32 data_size = 0;
    packet.Read(data_size);
    if (data_size != message.size() - fixed) {
        return std::nullopt; // exactly one complete message
    }
    proxy_packet.data.assign(message.begin() + fixed, message.end());
    return proxy_packet;
}

void RoomMember::RoomMemberImpl::HandleProxyPackets(const ENetEvent* event) {
    if (auto proxy = ParseProxyPacket({event->packet->data, event->packet->dataLength})) {
        Invoke<ProxyPacket>(*proxy);
    }
}

void RoomMember::RoomMemberImpl::HandleLdnPackets(const ENetEvent* event) {
    LDNPacket ldn_packet{};
    Packet packet;
    packet.Append(event->packet->data, event->packet->dataLength);

    // Ignore the first byte, which is the message id.
    packet.IgnoreBytes(sizeof(u8)); // Ignore the message type

    u8 packet_type{};
    packet.Read(packet_type);
    ldn_packet.type = static_cast<LDNPacketType>(packet_type);

    packet.Read(ldn_packet.local_ip);
    packet.Read(ldn_packet.remote_ip);
    packet.Read(ldn_packet.broadcast);

    if (!packet.Read(ldn_packet.data) || !packet.EndOfPacket()) {
        return;
    }

    Invoke<LDNPacket>(ldn_packet);
}

void RoomMember::RoomMemberImpl::HandleChatPacket(const ENetEvent* event) {
    Packet packet;
    packet.Append(event->packet->data, event->packet->dataLength);

    // Ignore the first byte, which is the message id.
    packet.IgnoreBytes(sizeof(u8));

    ChatEntry chat_entry{};
    packet.Read(chat_entry.nickname);
    packet.Read(chat_entry.username);
    packet.Read(chat_entry.message);
    Invoke<ChatEntry>(chat_entry);
}

void RoomMember::RoomMemberImpl::HandleStatusMessagePacket(const ENetEvent* event) {
    Packet packet;
    packet.Append(event->packet->data, event->packet->dataLength);

    // Ignore the first byte, which is the message id.
    packet.IgnoreBytes(sizeof(u8));

    StatusMessageEntry status_message_entry{};
    u8 type{};
    packet.Read(type);
    status_message_entry.type = static_cast<StatusMessageTypes>(type);
    packet.Read(status_message_entry.nickname);
    packet.Read(status_message_entry.username);
    Invoke<StatusMessageEntry>(status_message_entry);
}

void RoomMember::RoomMemberImpl::HandleModBanListResponsePacket(const ENetEvent* event) {
    Packet packet;
    packet.Append(event->packet->data, event->packet->dataLength);

    // Ignore the first byte, which is the message id.
    packet.IgnoreBytes(sizeof(u8));

    Room::BanList ban_list = {};
    packet.Read(ban_list.first);
    packet.Read(ban_list.second);
    Invoke<Room::BanList>(ban_list);
}

void RoomMember::RoomMemberImpl::Disconnect() {
    member_count = 0;
    member_information.clear();
    room_information.member_slots = 0;
    room_information.name.clear();

    if (!server) {
        return;
    }
    enet_peer_disconnect(server, 0);

    ENetEvent event;
    while (enet_host_service(client, &event, ConnectionTimeoutMs) > 0) {
        switch (event.type) {
        case ENET_EVENT_TYPE_RECEIVE:
            enet_packet_destroy(event.packet); // Ignore all incoming data
            break;
        case ENET_EVENT_TYPE_DISCONNECT:
            server = nullptr;
            return;
        case ENET_EVENT_TYPE_NONE:
        case ENET_EVENT_TYPE_CONNECT:
            break;
        }
    }
    // didn't disconnect gracefully force disconnect
    enet_peer_reset(server);
    server = nullptr;
}

template <>
RoomMember::RoomMemberImpl::CallbackSet<ProxyPacket>& RoomMember::RoomMemberImpl::Callbacks::Get() {
    return callback_set_proxy_packet;
}

template <>
RoomMember::RoomMemberImpl::CallbackSet<LDNPacket>& RoomMember::RoomMemberImpl::Callbacks::Get() {
    return callback_set_ldn_packet;
}

template <>
RoomMember::RoomMemberImpl::CallbackSet<RoomMember::State>&
RoomMember::RoomMemberImpl::Callbacks::Get() {
    return callback_set_state;
}

template <>
RoomMember::RoomMemberImpl::CallbackSet<RoomMember::Error>&
RoomMember::RoomMemberImpl::Callbacks::Get() {
    return callback_set_error;
}

template <>
RoomMember::RoomMemberImpl::CallbackSet<RoomInformation>&
RoomMember::RoomMemberImpl::Callbacks::Get() {
    return callback_set_room_information;
}

template <>
RoomMember::RoomMemberImpl::CallbackSet<ChatEntry>& RoomMember::RoomMemberImpl::Callbacks::Get() {
    return callback_set_chat_messages;
}

template <>
RoomMember::RoomMemberImpl::CallbackSet<StatusMessageEntry>&
RoomMember::RoomMemberImpl::Callbacks::Get() {
    return callback_set_status_messages;
}

template <>
RoomMember::RoomMemberImpl::CallbackSet<Room::BanList>&
RoomMember::RoomMemberImpl::Callbacks::Get() {
    return callback_set_ban_list;
}

template <typename T>
void RoomMember::RoomMemberImpl::Invoke(const T& data) {
    std::lock_guard lock(callback_mutex);
    CallbackSet<T> callback_set = callbacks.Get<T>();
    for (auto const& callback : callback_set) {
        (*callback)(data);
    }
}

template <typename T>
RoomMember::CallbackHandle<T> RoomMember::RoomMemberImpl::Bind(
    std::function<void(const T&)> callback) {
    std::lock_guard lock(callback_mutex);
    CallbackHandle<T> handle;
    handle = std::make_shared<std::function<void(const T&)>>(callback);
    callbacks.Get<T>().insert(handle);
    return handle;
}

// RoomMember
RoomMember::RoomMember() : room_member_impl{std::make_unique<RoomMemberImpl>()} {}

void RoomMember::StopAndJoin() {
    std::lock_guard lock(room_member_impl->lifecycle);
    const bool allowed = std::exchange(room_member_impl->linger_allowed, false);
    Leave();
    room_member_impl->linger_allowed = allowed;
}

RoomMember::~RoomMember() {
    if (room_member_impl->loop_thread &&
        room_member_impl->loop_thread->get_id() == std::this_thread::get_id()) {
        // The callback must unwind on the live impl. Reclaim it at the end of this very loop,
        // without allocating a reaper or invoking state callbacks recursively.
        auto* state = room_member_impl.release();
        state->delete_on_exit = true;
        state->linger_stop = true;
        state->state = State::Idle;
        return;
    }
    ASSERT_MSG(!IsConnected(), "RoomMember is being destroyed while connected");
    if (room_member_impl->loop_thread) {
        room_member_impl->linger_allowed = false; // destruction ends any departure carrier at once
        Leave();
    } else if (room_member_impl->client) {
        // A client kept after a failed or never-serviced join: its socket closes once here (unless borrowed).
        room_member_impl->DestroyClient();
    }
}

RoomMember::State RoomMember::GetState() const {
    return room_member_impl->state;
}

u32 RoomMember::GetMemberCount() const {
    return room_member_impl->member_count.load();
}

std::optional<RoomMember::Error> RoomMember::GetLastError() const {
    const int error = room_member_impl->last_error.load();
    if (error < 0) {
        return std::nullopt;
    }
    return static_cast<Error>(error);
}

std::string_view RoomMember::ErrorName(const Error error) {
    switch (error) {
    case Error::LostConnection:
        return "LostConnection";
    case Error::HostKicked:
        return "HostKicked";
    case Error::UnknownError:
        return "UnknownError";
    case Error::NameCollision:
        return "NameCollision";
    case Error::IpCollision:
        return "IpCollision";
    case Error::WrongVersion:
        return "WrongVersion";
    case Error::WrongPassword:
        return "WrongPassword";
    case Error::CouldNotConnect:
        return "CouldNotConnect";
    case Error::RoomIsFull:
        return "RoomIsFull";
    case Error::HostBanned:
        return "HostBanned";
    case Error::PermissionDenied:
        return "PermissionDenied";
    case Error::NoSuchUser:
        return "NoSuchUser";
    case Error::RoomClosed:
        return "RoomClosed";
    }
    return "Unknown";
}

std::optional<RoomMember::Error> RoomMember::GetJoinRefusal() const {
    const int refusal = room_member_impl->join_refusal.load();
    if (refusal < 0) {
        return std::nullopt;
    }
    return static_cast<Error>(refusal);
}

const RoomMember::MemberList& RoomMember::GetMemberInformation() const {
    return room_member_impl->member_information;
}

const std::string& RoomMember::GetNickname() const {
    return room_member_impl->nickname;
}

const std::string& RoomMember::GetUsername() const {
    std::lock_guard lock(room_member_impl->username_mutex);
    return room_member_impl->username;
}

const IPv4Address& RoomMember::GetFakeIpAddress() const {
    ASSERT_MSG(IsConnected(), "Tried to get fake ip address while not connected");
    return room_member_impl->fake_ip;
}

RoomInformation RoomMember::GetRoomInformation() const {
    return room_member_impl->room_information;
}

void RoomMember::Join(const std::string& nick, const char* server_addr, u16 server_port,
                      u16 client_port, const IPv4Address& preferred_fake_ip,
                      const std::string& password, const std::string& token,
                      AdoptedSocket adopted_socket, std::function<bool(u16)> bind_creator) {
    std::lock_guard lifecycle_lock(room_member_impl->lifecycle);
    room_member_impl->code_visit = nullptr;
    // Take the next hook before Leave clears the previous join. A failed
    // bind must also release the pending context rather than leak it to a retry.
    auto next_intercept = std::move(room_member_impl->raw_intercept);
    room_member_impl->raw_intercept = {};
    auto hooks = std::move(room_member_impl->next_hooks);
    room_member_impl->next_hooks = {};
    auto next_prover = std::move(room_member_impl->next_prover);
    room_member_impl->next_prover = nullptr;
    const auto next_report = std::exchange(room_member_impl->next_local_report, std::nullopt);
    const auto next_capacity = std::exchange(room_member_impl->next_capacity, 0u);
    auto next_join_gate = std::move(room_member_impl->next_join_gate);
    room_member_impl->next_join_gate = nullptr;
    room_member_impl->join_refusal = -1;
    std::shared_ptr<const CodeRoomPairRouter> creator_router_next;
    // 0.3.2: the tunnel staged for this Join, taken like the hooks above: the Leave below clears what is staged.
    std::shared_ptr<Network::AdmissionTunnel> tunnel_next;
    {
        std::lock_guard lock(room_member_impl->code_room_hooks_mutex);
        creator_router_next = std::move(room_member_impl->next_creator_router);
        room_member_impl->next_creator_router = nullptr;
        tunnel_next = std::move(room_member_impl->next_tunnel);
        room_member_impl->next_tunnel = nullptr;
    }
    // If the member is connected (or still carries a departure vote), kill the connection first: a new visit is
    // a control shutdown for the old one, so nothing lingers.
    if (room_member_impl->loop_thread && room_member_impl->loop_thread->joinable()) {
        room_member_impl->linger_allowed = false;
        Leave();
        room_member_impl->linger_allowed = true;
        if (creator_router_next) {
            // R1250 A: that Leave ended the old visit and cleared its hooks, the creator router staged for this
            // Join among them (an earlier visit's thread stays joinable until here): it is this visit's.
            std::lock_guard lock(room_member_impl->code_room_hooks_mutex);
            room_member_impl->code_room_router = std::move(creator_router_next);
            room_member_impl->creator_router.store(true);
        }
    }
    // If the thread isn't running but the ptr still exists, reset it
    else if (room_member_impl->loop_thread) {
        room_member_impl->loop_thread.reset();
    }
    room_member_impl->last_error = -1; // the old visit's ending is not this Join's

    // A nonzero client_port binds the local side (a punched port for direct connections). Recreate the
    // client when the wanted binding differs from the existing one, and always for an adopted socket.
    const bool adopting = adopted_socket.Valid();
    // A shadow (PrepareNext with a shared socket) reads its member's socket without owning it.
    const auto borrowed = std::exchange(room_member_impl->borrow, AdoptedSocket::Invalid);
    auto borrowed_divert = std::move(room_member_impl->borrow_divert);
    room_member_impl->borrow_divert.reset();
    if (room_member_impl->client &&
        (adopting || borrowed != AdoptedSocket::Invalid || bind_creator ||
         room_member_impl->client->address.port != client_port)) {
        room_member_impl->DestroyClient();
    }
    if (borrowed != AdoptedSocket::Invalid) {
        room_member_impl->client = PrepareEnetHost(borrowed, client_port, 1, NumChannels, 0, 0);
        if (room_member_impl->client) {
            room_member_impl->socket_borrowed = true;
            client_port = room_member_impl->client->address.port;
        }
        // The old room's datagrams go to the member that still holds that connection, from the first read on.
        if (!room_member_impl->client ||
            (borrowed_divert && !RawInterceptRegistry::InstallDivert(room_member_impl->client, borrowed_divert))) {
            room_member_impl->DestroyClient();
            room_member_impl->SetIdleWithError(Error::UnknownError);
            return;
        }
    } else if (adopting) {
        // The P2P adapter's bound socket, adopted as it is (no close and rebind of the punched port). On
        // failure adopted_socket still owns it and closes it once when Join returns.
        room_member_impl->client = AdoptEnetHost(adopted_socket, client_port, 1, NumChannels, 0, 0);
        if (!room_member_impl->client) {
            room_member_impl->SetIdleWithError(Error::UnknownError);
            return;
        }
        client_port = room_member_impl->client->address.port;
    } else if (!room_member_impl->client) {
        ENetAddress local{};
        local.host = bind_creator ? ENET_HOST_TO_NET_32(0x7F000001u) : ENET_HOST_ANY;
        local.port = client_port;
        room_member_impl->client =
            enet_host_create((bind_creator || client_port != 0) ? &local : nullptr, 1, NumChannels, 0, 0);
        if (!room_member_impl->client && (bind_creator || client_port != 0)) {
            room_member_impl->SetIdleWithError(Error::UnknownError);
            return;
        }
        ASSERT_MSG(room_member_impl->client != nullptr, "Could not create client");
    }
    if (bind_creator && !bind_creator(room_member_impl->client->address.port)) {
        room_member_impl->DestroyClient();
        room_member_impl->SetIdleWithError(Error::CouldNotConnect);
        return;
    }
    // Direct joins: answer the peer's late handshake PROBEs on the punched port from the first service on
    // (also when the client is reused). Ordinary joins never set a hook.
    if (next_intercept && client_port != 0 &&
        !RawInterceptRegistry::Install(room_member_impl->client, std::move(next_intercept))) {
        room_member_impl->DestroyClient();
        room_member_impl->SetIdleWithError(Error::UnknownError);
        return;
    }

    // A code-room member's socket is the one rendezvous used: budget its reads like the room's (0: ENet default).
    room_member_impl->client->receiveLimit = (next_prover || bind_creator) ? CodeRoomReceiveBudget : 0;

    room_member_impl->member_count = 0;
    room_member_impl->ResetControl(); // a new visit holds no earlier control
    room_member_impl->SetState(State::Joining);

    ENetAddress address{};
    enet_address_set_host(&address, server_addr);
    address.port = server_port;
    room_member_impl->tunnel = std::move(tunnel_next);
    room_member_impl->tunnel_attached = false;
    {
        // Only a room connection that really runs in the tunnel (the tunnel's peer is the address joined): a carried
        // guest's return to a successor joins on the raw socket and its game copies are never asked.
        const auto& staged = room_member_impl->tunnel;
        const bool in_tunnel = staged && staged->PeerIp() == ENET_NET_TO_HOST_32(address.host) &&
                               staged->PeerPort() == address.port;
        std::lock_guard lock(room_member_impl->code_room_hooks_mutex);
        room_member_impl->game_tunnel = in_tunnel ? staged : nullptr; // null for every connection without a tunnel
    }
    if (room_member_impl->tunnel) {
        // 0.3.2: this room connection runs in a member's tunnel: its ENet datagrams to the room are sealed for it
        // (the outgoing hook decides per destination), at the tunnel's MTU for this peer only. This thread services
        // the host until the loop starts, so the host's MTU is swapped around this one connect.
        room_member_impl->client->outgoing = &TunnelOutgoing;
        room_member_impl->client->outgoingContext = room_member_impl->tunnel.get();
        room_member_impl->client->mtu = Network::AdmissionTunnel::Mtu;
    }
    room_member_impl->server =
        enet_host_connect(room_member_impl->client, &address, NumChannels, 0);
    room_member_impl->client->mtu = ENET_HOST_DEFAULT_MTU;
    if (room_member_impl->server != nullptr && next_prover) {
        enet_peer_timeout(room_member_impl->server, 0, SeatHoldMinimumMs, SeatHoldMaximumMs); // the seat hold
    }

    if (!room_member_impl->server) {
        RawInterceptRegistry::Remove(room_member_impl->client);
        room_member_impl->SetIdleWithError(Error::UnknownError);
        return;
    }
    // ENet resends an unanswered CONNECT after its round-trip estimate (500 ms by default, then doubling).
    // In a direct connection both peers hand off at about the same moment, so the first CONNECT can arrive a
    // few ms before the host's room has bound the punched port: start the estimate at 50 ms so it is resent
    // after 50, 100, 200 ms... Measured RTTs replace the estimate once connected, and the steady deadline below
    // still bounds the whole Join. Only the punched guest binds an explicit client port; ordinary lobby joins and
    // the host's own loopback member pass 0 and keep ENet's default.
    if (client_port != 0) {
        room_member_impl->server->roundTripTime = InitialRoundTripMs;
        room_member_impl->server->roundTripTimeVariance = 0;
    }

    // Service in short slices. A single enet_host_service call with the whole timeout blocks in
    // enet_socket_wait until a datagram arrives, so a lost CONNECT is never retransmitted and the
    // join fails after the full timeout. Short slices let ENet resend it (500 ms, then doubling).
    ENetEvent event{};
    int net = 0;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(ConnectionTimeoutMs);
    for (auto now = std::chrono::steady_clock::now(); net == 0 && now < deadline;
         now = std::chrono::steady_clock::now()) {
        // The last slice is clamped so the whole wait stays within ConnectionTimeoutMs.
        const auto left =
            std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
        event = {};
        net = enet_host_service(room_member_impl->client, &event,
                                static_cast<u32>(std::min<long long>(left, ConnectionSliceMs)));
    }
    if (net > 0 && event.type == ENET_EVENT_TYPE_CONNECT) {
        if (next_prover && !CodeRoomChannelsReady(room_member_impl->server->channelCount)) {
            enet_peer_disconnect_now(room_member_impl->server, 0);
            room_member_impl->server = nullptr;
            RawInterceptRegistry::Remove(room_member_impl->client);
            room_member_impl->EndWith(Error::WrongVersion);
            return;
        }
        room_member_impl->nickname = nick;
        room_member_impl->challenge_answered = false;
        room_member_impl->pending_fake_ip = preferred_fake_ip;
        room_member_impl->join_deadline = deadline;
        room_member_impl->prover = std::move(next_prover);
        room_member_impl->local_report = next_report;
        room_member_impl->code_room_member = static_cast<bool>(room_member_impl->prover);
        const bool code_room = static_cast<bool>(room_member_impl->prover);
        room_member_impl->join_gate = code_room ? std::move(next_join_gate) : nullptr;
        room_member_impl->held_challenge.reset();
        // The early control cap for this visit (R744), before the loop takes its first frame.
        room_member_impl->visit_capacity = code_room ? next_capacity : 0;
        room_member_impl->early_limit = EarlyControlFramesFor(room_member_impl->visit_capacity);
        room_member_impl->early_control.Reset(room_member_impl->early_limit.load());
        room_member_impl->NoteEarly();
        if (code_room) {
            std::lock_guard lock(room_member_impl->code_room_hooks_mutex);
            room_member_impl->code_visit = hooks.visit;
            if (hooks.handler) {
                room_member_impl->code_room_handler = std::make_shared<const CodeRoomMessageHandler>(std::move(hooks.handler));
            }
            if (hooks.router) {
                room_member_impl->code_room_router = std::make_shared<const CodeRoomPairRouter>(std::move(hooks.router));
            }
            room_member_impl->departure = std::move(hooks.departure); // the loop has not started yet
        }
        room_member_impl->StartLoop();
        if (!code_room) {
            room_member_impl->SendJoinRequest(nick, preferred_fake_ip, password, token);
            SendGameInfo(room_member_impl->current_game_info);
        } // a code-room Join waits for the room's challenge (HandleJoinChallenge)
    } else {
        LOG_WARNING(Network, "Room connection failed: service={} event={}", net,
                    net > 0 ? static_cast<int>(event.type) : -1);
        enet_peer_disconnect(room_member_impl->server, 0);
        RawInterceptRegistry::Remove(room_member_impl->client);
        room_member_impl->SetIdleWithError(Error::CouldNotConnect);
    }
}

bool RoomMember::IsCodeRoomMember() const {
    return room_member_impl->code_room_member.load();
}

bool RoomMember::IsConnected() const {
    return room_member_impl->IsConnected();
}

void RoomMember::SendProxyPacket(const ProxyPacket& proxy_packet) {
    Packet packet;
    packet.Write(static_cast<u8>(IdProxyPacket));

    packet.Write(static_cast<u8>(proxy_packet.local_endpoint.family));
    packet.Write(proxy_packet.local_endpoint.ip);
    packet.Write(proxy_packet.local_endpoint.portno);

    packet.Write(static_cast<u8>(proxy_packet.remote_endpoint.family));
    packet.Write(proxy_packet.remote_endpoint.ip);
    packet.Write(proxy_packet.remote_endpoint.portno);

    packet.Write(static_cast<u8>(proxy_packet.protocol));
    packet.Write(proxy_packet.broadcast);
    packet.Write(proxy_packet.data);

    // R1002: a guest's broadcast becomes one addressed copy per member, except during a hand-over's swap, when the
    // room carries it as one broadcast (the roster and the creator change under it).
    std::shared_ptr<Network::AdmissionTunnel> game_tunnel;
    if (!proxy_packet.broadcast || !room_member_impl->swapping.load()) {
        std::shared_ptr<const CodeRoomPairRouter> router;
        {
            std::lock_guard lock(room_member_impl->code_room_hooks_mutex);
            router = room_member_impl->code_room_router;
            game_tunnel = room_member_impl->game_tunnel;
        }
        if (router && *router &&
            (*router)(std::span<const u8>{static_cast<const u8*>(packet.GetData()), packet.GetDataSize()})) {
            return; // a pair path carries it
        }
    } else {
        std::lock_guard lock(room_member_impl->code_room_hooks_mutex);
        game_tunnel = room_member_impl->game_tunnel;
    }
    // R25: over a tunnel, a game copy that the window's game share cannot take is dropped here, before ENet makes it
    // reliable data; the room's control keeps its room. Without a tunnel nothing is asked.
    if (game_tunnel && !game_tunnel->AdmitGameCopy(packet.GetDataSize())) {
        return;
    }
    room_member_impl->Send(std::move(packet));
}

bool RoomMember::CodeSwapRunning() const {
    return room_member_impl->swapping.load();
}

bool RoomMember::OwnsCodeVisit(const void* visit) const {
    return visit && room_member_impl->code_visit.load() == visit;
}

bool RoomMember::SwapCodeVisit(const void* visit, const std::function<bool()>& swap) {
    std::lock_guard lifecycle_lock(room_member_impl->lifecycle);
    if (!OwnsCodeVisit(visit) || !IsConnected()) {
        return false;
    }
    struct Clear {
        std::atomic<bool>& flag;
        ~Clear() { flag.store(false); }
    } clear{room_member_impl->swapping};
    room_member_impl->swapping.store(true);
    return swap();
}

bool RoomMember::LeaveCodeVisit(const void* visit, const Error reason) {
    std::lock_guard lifecycle_lock(room_member_impl->lifecycle);
    if (!OwnsCodeVisit(visit) || !IsConnected()) {
        return false;
    }
    Leave();
    // The old room may have reported the same ending while Leave was stopping its reader.
    if (GetLastError() != reason) {
        room_member_impl->SetError(reason);
    }
    return true;
}

void RoomMember::SetNextCodeRoomHooks(CodeRoomMessageHandler handler, CodeRoomPairRouter router, const void* visit) {
    room_member_impl->next_hooks = {std::move(handler), std::move(router), visit, {}};
}

void RoomMember::SetNextAdmissionTunnel(std::shared_ptr<AdmissionTunnel> tunnel) {
    std::lock_guard lock(room_member_impl->code_room_hooks_mutex);
    room_member_impl->next_tunnel = std::move(tunnel);
}

void RoomMember::SetCreatorRouter(CodeRoomPairRouter router) {
    std::lock_guard lock(room_member_impl->code_room_hooks_mutex);
    room_member_impl->code_room_router =
        router ? std::make_shared<const CodeRoomPairRouter>(std::move(router)) : nullptr;
    room_member_impl->next_creator_router = room_member_impl->code_room_router; // kept across the next Join's Leave
    room_member_impl->creator_router.store(room_member_impl->code_room_router != nullptr);
}

void RoomMember::SetNextCodeRoomDeparture(CodeRoomDeparture departure) {
    room_member_impl->next_hooks.departure = std::move(departure);
}

bool RoomMember::SendCodeRoomRelay(std::span<const u8, 16> member, std::span<const u8> frame) {
    if (frame.empty() || frame.size() > CodeRoomRelayMax || !room_member_impl->code_room_member.load()) {
        return false;
    }
    Packet packet;
    packet.Write(static_cast<u8>(IdCodeRoomRelay));
    packet.Append(member.data(), member.size());
    packet.Append(frame.data(), frame.size());
    return room_member_impl->Send(std::move(packet), true);
}

bool RoomMember::SendCodeRoomControl(std::span<const u8> frame) {
    if (frame.empty() || frame.size() > CodeRoomRelayMax || !room_member_impl->code_room_member.load()) {
        return false;
    }
    Packet packet;
    packet.Write(static_cast<u8>(IdCodeRoomControl));
    packet.Append(frame.data(), frame.size());
    return room_member_impl->Send(std::move(packet), true, true);
}

void RoomMember::SendRawDatagram(const std::array<u8, 4>& ip, u16 port, std::vector<u8> bytes,
                                 std::function<void()> failed, std::function<bool()> allow,
                                 std::function<void()> sent) {
    if (bytes.empty() || !room_member_impl->code_room_member.load()) {
        return;
    }
    ENetAddress to{};
    std::memcpy(&to.host, ip.data(), ip.size()); // already network order
    to.port = port;
    std::unique_lock lock(room_member_impl->send_list_mutex);
    if (!room_member_impl->code_room_member.load() || room_member_impl->outbound_failed.load()) {
        return;
    }
    if (room_member_impl->raw_datagrams.size() >= RoomMemberImpl::CodeQueueLimit) {
        // The direct window owns the ciphertext. Signal fallback instead of admitting an unbounded queue.
        lock.unlock();
        if (failed) {
            failed();
        }
        return;
    }
    room_member_impl->raw_datagrams.push_back(
        {to, std::move(bytes), std::move(failed), std::move(allow), std::move(sent)});
}

bool RoomMember::SendCodeRoomProxies(std::span<const std::vector<u8>> copies, std::size_t reserve) {
    // Each one complete addressed proxy packet (type, the routing header, flag clear, a u32 length that matches).
    constexpr std::size_t fixed = 1 + 2 * (1 + 4 + 2) + 1 + 1 + 4;
    for (const auto& copy : copies) {
        if (copy.size() < fixed || copy[0] != IdProxyPacket || copy[fixed - 5] != 0) {
            return false;
        }
    }
    auto& impl = *room_member_impl;
    if (!impl.code_room_member.load() && !impl.creator_router.load()) {
        return false; // a guest of a room by code, or (R1250 A) the room creator splitting its own broadcast
    }
    std::shared_ptr<Network::AdmissionTunnel> game_tunnel;
    {
        std::lock_guard hooks(impl.code_room_hooks_mutex);
        game_tunnel = impl.game_tunnel;
    }
    std::lock_guard lock(impl.send_list_mutex);
    if (impl.lingering.load() || impl.outbound_failed.load()) {
        return false;
    }
    // R1005 A: a frame is split only while the list, its hub copies added, stays at the half mark `optional` uses;
    // checked and enqueued under the one lock, so a frame is never half split.
    if (reserve != 0 && impl.send_list.size() + std::max(reserve, copies.size()) > RoomMemberImpl::CodeQueueLimit / 2) {
        return false;
    }
    for (const auto& copy : copies) {
        if (impl.send_list.size() >= RoomMemberImpl::CodeQueueLimit) {
            impl.outbound_failed.store(true); // mandatory, as the broadcast they replace
            return false;
        }
        if (game_tunnel && !game_tunnel->AdmitGameCopy(copy.size())) {
            continue; // R25: over a tunnel, a copy the window's game share cannot take is dropped, never queued
        }
        Packet packet;
        packet.Append(copy.data(), copy.size());
        impl.send_list.push_back(std::move(packet));
    }
    return true;
}

bool RoomMember::DeliverCodeRoomMessage(std::span<const u8> message) {
    auto proxy_packet = RoomMemberImpl::ParseProxyPacket(message);
    if (!proxy_packet || proxy_packet->broadcast || room_member_impl->lingering.load()) {
        return false; // a member that left delivers nothing to the game while its departure vote is carried
    }
    room_member_impl->Invoke<ProxyPacket>(*proxy_packet);
    return true;
}

void RoomMember::SendLdnPacket(const LDNPacket& ldn_packet) {
    Packet packet;
    packet.Write(static_cast<u8>(IdLdnPacket));

    packet.Write(static_cast<u8>(ldn_packet.type));

    packet.Write(ldn_packet.local_ip);
    packet.Write(ldn_packet.remote_ip);
    packet.Write(ldn_packet.broadcast);

    packet.Write(ldn_packet.data);

    room_member_impl->Send(std::move(packet));
}

bool RunLdnGoodbyes(const std::function<void(const LDNPacket&)>& send) {
    std::vector<LdnGoodbye> goodbyes;
    {
        std::lock_guard lock(g_ldn_goodbye_mutex);
        for (const auto& entry : g_ldn_goodbyes) {
            goodbyes.push_back(entry.second);
        }
    }
    bool sent = false;
    for (const auto& goodbye : goodbyes) {
        goodbye([&send, &sent](const LDNPacket& packet) {
            send(packet);
            sent = true;
        });
    }
    return sent;
}

void RoomMember::SendLdnGoodbye() {
    if (!IsConnected() ||
        !RunLdnGoodbyes([this](const LDNPacket& packet) { SendLdnPacket(packet); })) {
        return;
    }
    auto& impl = *room_member_impl;
    std::unique_lock lock(impl.goodbye_mutex);
    impl.goodbye_pending = true;
    if (!impl.goodbye_sent.wait_for(lock, LastPacketsWait, [&impl] { return !impl.goodbye_pending.load(); })) {
        impl.goodbye_pending = false;
        LOG_WARNING(Network, "LDN goodbye: the room did not acknowledge it before the leave");
    }
}

void RoomMember::SendChatMessage(const std::string& message) {
    Packet packet;
    packet.Write(static_cast<u8>(IdChatMessage));
    packet.Write(message);
    room_member_impl->Send(std::move(packet));
}

void RoomMember::SendGameInfo(const GameInfo& game_info) {
    room_member_impl->current_game_info = game_info;
    if (!IsConnected())
        return;

    Packet packet;
    packet.Write(static_cast<u8>(IdSetGameInfo));
    packet.Write(game_info.name);
    packet.Write(game_info.id);
    packet.Write(game_info.version);
    room_member_impl->Send(std::move(packet));
}

void RoomMember::SendModerationRequest(RoomMessageTypes type, const std::string& nickname) {
    ASSERT_MSG(type == IdModKick || type == IdModBan || type == IdModUnban,
               "type is not a moderation request");
    if (!IsConnected())
        return;

    Packet packet;
    packet.Write(static_cast<u8>(type));
    packet.Write(nickname);
    room_member_impl->Send(std::move(packet));
}

void RoomMember::RequestBanList() {
    if (!IsConnected())
        return;

    Packet packet;
    packet.Write(static_cast<u8>(IdModGetBanList));
    room_member_impl->Send(std::move(packet));
}

RoomMember::CallbackHandle<RoomMember::State> RoomMember::BindOnStateChanged(
    std::function<void(const RoomMember::State&)> callback) {
    return room_member_impl->Bind(callback);
}

RoomMember::CallbackHandle<RoomMember::Error> RoomMember::BindOnError(
    std::function<void(const RoomMember::Error&)> callback) {
    return room_member_impl->Bind(callback);
}

RoomMember::CallbackHandle<ProxyPacket> RoomMember::BindOnProxyPacketReceived(
    std::function<void(const ProxyPacket&)> callback) {
    return room_member_impl->Bind(callback);
}

RoomMember::CallbackHandle<LDNPacket> RoomMember::BindOnLdnPacketReceived(
    std::function<void(const LDNPacket&)> callback) {
    return room_member_impl->Bind(std::move(callback));
}

RoomMember::CallbackHandle<RoomInformation> RoomMember::BindOnRoomInformationChanged(
    std::function<void(const RoomInformation&)> callback) {
    return room_member_impl->Bind(callback);
}

RoomMember::CallbackHandle<ChatEntry> RoomMember::BindOnChatMessageReceived(
    std::function<void(const ChatEntry&)> callback) {
    return room_member_impl->Bind(callback);
}

RoomMember::CallbackHandle<StatusMessageEntry> RoomMember::BindOnStatusMessageReceived(
    std::function<void(const StatusMessageEntry&)> callback) {
    return room_member_impl->Bind(callback);
}

RoomMember::CallbackHandle<Room::BanList> RoomMember::BindOnBanListReceived(
    std::function<void(const Room::BanList&)> callback) {
    return room_member_impl->Bind(callback);
}

template <typename T>
void RoomMember::Unbind(CallbackHandle<T> handle) {
    std::lock_guard lock(room_member_impl->callback_mutex);
    room_member_impl->callbacks.Get<T>().erase(handle);
}

void RoomMember::Leave() {
    std::lock_guard lifecycle_lock(room_member_impl->lifecycle);
    room_member_impl->code_visit = nullptr;
    room_member_impl->DropShadow(); // a next room that was not committed is left too
    if (room_member_impl->StartLinger()) {
        return; // Idle now; the loop carries the departure vote alone, and the next lifecycle call finishes this
    }
    room_member_impl->linger_stop = true; // a carrier still running from an earlier Leave ends now
    room_member_impl->SetState(State::Idle);
    room_member_impl->loop_thread.reset();
    room_member_impl->linger_stop = false;
    room_member_impl->lingering = false;
    room_member_impl->departure = {};
    // The loop has stopped: no callback can run, and no stale entry survives address reuse.
    RawInterceptRegistry::Remove(room_member_impl->client);
    room_member_impl->raw_intercept = {};
    room_member_impl->prover = nullptr;
    room_member_impl->code_room_member = false;
    room_member_impl->next_prover = nullptr;
    room_member_impl->next_local_report.reset();
    room_member_impl->local_report.reset();
    room_member_impl->next_capacity = 0;
    room_member_impl->visit_capacity = 0;
    room_member_impl->next_join_gate = nullptr;
    room_member_impl->join_gate = nullptr;
    room_member_impl->held_challenge.reset();
    room_member_impl->ResetControl();
    room_member_impl->next_hooks = {};
    {
        std::lock_guard lock(room_member_impl->code_room_hooks_mutex);
        room_member_impl->code_room_handler.reset();
        room_member_impl->code_room_router.reset();
        room_member_impl->next_creator_router.reset();
        room_member_impl->next_tunnel.reset();
        room_member_impl->game_tunnel.reset();
        room_member_impl->creator_router.store(false);
    }
    {
        std::lock_guard lock(room_member_impl->send_list_mutex);
        room_member_impl->outbound_failed.store(false);
        room_member_impl->send_list.clear();
        room_member_impl->raw_datagrams.clear();
    }
    room_member_impl->DestroyClient();
}

AdoptedSocket RoomMember::DetachSocket() {
    auto& impl = *room_member_impl;
    std::lock_guard lifecycle_lock(impl.lifecycle);
    impl.code_visit = nullptr;
    impl.detaching = true;
    impl.linger_stop = true; // a departure carrier of an earlier Leave ends now
    impl.SetState(State::Idle);
    impl.loop_thread.reset(); // joins: the loop sent what was queued and dropped the connection
    impl.detaching = false;
    impl.linger_stop = false;
    impl.lingering = false;
    impl.departure = {};
    if (impl.server != nullptr) {
        enet_peer_reset(impl.server); // a connection the loop never ran for
        impl.server = nullptr;
    }
    // As Leave, except that the socket outlives the host.
    RawInterceptRegistry::Remove(impl.client);
    impl.raw_intercept = {};
    impl.prover = nullptr;
    impl.code_room_member = false;
    impl.next_prover = nullptr;
    impl.next_local_report.reset();
    impl.local_report.reset();
    impl.next_capacity = 0;
    impl.visit_capacity = 0;
    impl.next_join_gate = nullptr;
    impl.join_gate = nullptr;
    impl.held_challenge.reset();
    impl.ResetControl();
    impl.next_hooks = {};
    {
        std::lock_guard lock(impl.code_room_hooks_mutex);
        impl.code_room_handler.reset();
        impl.code_room_router.reset();
        impl.next_creator_router.reset();
        impl.next_tunnel.reset();
        impl.game_tunnel.reset();
        impl.creator_router.store(false);
    }
    {
        std::lock_guard lock(impl.send_list_mutex);
        impl.outbound_failed.store(false);
        impl.send_list.clear();
        impl.raw_datagrams.clear();
    }
    impl.DropShadow();
    if (impl.client == nullptr) {
        return AdoptedSocket{AdoptedSocket::Invalid};
    }
    if (impl.socket_borrowed) {
        impl.DestroyClient(); // not this member's socket to hand on
        return AdoptedSocket{AdoptedSocket::Invalid};
    }
    impl.inbox.reset();
    const ENetSocket native = impl.client->socket;
    impl.client->socket = ENET_SOCKET_NULL; // enet_host_destroy leaves it open
    enet_host_destroy(impl.client);
    impl.client = nullptr;
    if (native == ENET_SOCKET_NULL) {
        return AdoptedSocket{AdoptedSocket::Invalid};
    }
    return AdoptedSocket{static_cast<AdoptedSocket::Native>(native)};
}

AdoptedSocket::Native RoomMember::NativeSocket() const {
    const auto* client = room_member_impl->client;
    if (client == nullptr || client->socket == ENET_SOCKET_NULL) {
        return AdoptedSocket::Invalid;
    }
    return static_cast<AdoptedSocket::Native>(client->socket);
}

std::unique_ptr<StandbyLeg> RoomMember::MakeStandbyLeg(bool candidate, std::vector<StandbyPeer> peers) const {
    const auto socket = NativeSocket();
    if (socket == AdoptedSocket::Invalid) {
        return nullptr;
    }
    return MakeEnetStandbyLeg(socket, candidate, std::move(peers));
}

std::shared_ptr<DatagramInbox> RoomMember::YieldReads() {
    auto& impl = *room_member_impl;
    std::lock_guard lifecycle_lock(impl.lifecycle);
    RoomMemberImpl::OutsideLock lock(impl);
    if (!impl.IsConnected() || impl.client == nullptr || impl.server == nullptr || impl.inbox) {
        return nullptr;
    }
    impl.inbox_from = impl.server->address;
    const bool carried = impl.tunnel && impl.tunnel->Carried() &&
                         impl.tunnel->PeerIp() == ENET_NET_TO_HOST_32(impl.server->address.host) &&
                         impl.tunnel->PeerPort() == impl.server->address.port;
    impl.inbox = std::make_shared<DatagramInbox>(ENET_NET_TO_HOST_32(impl.server->address.host),
                                                 impl.server->address.port, carried);
    impl.client->noReceive = 1;
    return impl.inbox;
}

void RoomMember::ResumeReads() {
    auto& impl = *room_member_impl;
    std::lock_guard lifecycle_lock(impl.lifecycle);
    RoomMemberImpl::OutsideLock lock(impl);
    if (!impl.inbox || impl.client == nullptr || impl.socket_borrowed) {
        return; // never yielded, or the socket is another host's now
    }
    impl.inbox->Drain([&impl](const u8* data, std::size_t size) {
        (void)enet_host_inject(impl.client, &impl.inbox_from, data, size);
    });
    impl.inbox->Close();
    impl.inbox.reset();
    impl.client->noReceive = 0;
}

AdoptedSocket RoomMember::ReleaseSocket() {
    auto& impl = *room_member_impl;
    std::lock_guard lifecycle_lock(impl.lifecycle);
    RoomMemberImpl::OutsideLock lock(impl);
    if (impl.client == nullptr || impl.socket_borrowed || impl.client->socket == ENET_SOCKET_NULL) {
        return AdoptedSocket{AdoptedSocket::Invalid};
    }
    impl.socket_borrowed = true; // the connection stays; the socket is the taker's to close
    return AdoptedSocket{static_cast<AdoptedSocket::Native>(impl.client->socket)};
}

std::shared_ptr<RoomMember> RoomMember::PrepareNext(bool share_socket) {
    auto& impl = *room_member_impl;
    std::lock_guard lifecycle_lock(impl.lifecycle);
    if (impl.shadow || !impl.IsConnected()) {
        return nullptr;
    }
    auto next = std::make_shared<RoomMember>();
    auto& n = *next->room_member_impl;
    n.handover_shadow = true;
    if (share_socket) {
        auto inbox = YieldReads();
        if (!inbox) {
            return nullptr;
        }
        RoomMemberImpl::OutsideLock lock(impl);
        n.borrow = static_cast<AdoptedSocket::Native>(impl.client->socket);
        n.borrow_divert = std::move(inbox);
        // The engine now belongs to the next room: the old room's late control and relay frames reach nobody.
        std::lock_guard hooks(impl.code_room_hooks_mutex);
        impl.code_room_handler.reset();
    }
    // The successor restores this visit without issuing a new Grant. Keep its original pre-admission bound.
    n.next_capacity = impl.visit_capacity;
    n.current_game_info = impl.current_game_info;
    // One delivery owner: what the next room sends for the game waits for the commit, in arrival order.
    auto held = std::make_shared<RoomMemberImpl::Held>();
    n.held = held;
    const auto hold = [held](std::optional<ProxyPacket> proxy, std::optional<LDNPacket> ldn) {
        std::lock_guard lock(held->mutex);
        if (held->items.size() >= RoomMemberImpl::Held::Limit) {
            ++held->dropped;
            return;
        }
        held->items.emplace_back(std::move(proxy), std::move(ldn));
        ++held->held;
    };
    next->BindOnProxyPacketReceived([hold](const ProxyPacket& packet) { hold(packet, std::nullopt); });
    next->BindOnLdnPacketReceived([hold](const LDNPacket& packet) { hold(std::nullopt, packet); });
    impl.shadow = next;
    return next;
}

bool RoomMember::CommitNext(const std::function<void()>& rebind) {
    using namespace std::chrono;
    auto& impl = *room_member_impl;
    std::lock_guard lifecycle_lock(impl.lifecycle);
    if (!impl.shadow) {
        return false;
    }
    const auto shadow = impl.shadow;
    auto& n = *shadow->room_member_impl;
    std::lock_guard shadow_lifecycle(n.lifecycle);
    const auto admitted = [](State s) { return s == State::Joined || s == State::Moderator; };
    if (!admitted(n.state.load()) || !impl.IsConnected()) {
        return false;
    }
    const auto begun = steady_clock::now();
    n.handing_off = true;
    n.loop_thread.reset(); // the shadow's loop ends with its connection up
    n.handing_off = false;
    const auto next_state = n.state.load();
    if (!admitted(next_state) || n.client == nullptr || n.server == nullptr) {
        return false; // lost meanwhile: the caller aborts
    }
    impl.handing_off = true;
    impl.loop_thread.reset(); // so does this member's; its state stays as it is
    impl.handing_off = false;

    impl.RetireNow(false); // a previous hand-over still draining
    impl.late_packets = 0;
    impl.old_gone = false;
    std::shared_ptr<DatagramInbox> old_inbox = impl.inbox;
    const bool same_socket = impl.client != nullptr && impl.client->socket == n.client->socket;
    if (impl.client != nullptr) {
        RoomMemberImpl::Retiring old;
        old.client = impl.client;
        old.server = impl.server;
        old.inbox = impl.inbox;
        old.from = impl.inbox_from;
        old.keep_socket = impl.socket_borrowed || same_socket;
        old.until = steady_clock::now() + seconds(1);
        impl.retiring = std::move(old);
    }
    // A shadow that borrowed this member's socket owns it from now on, unless this member had lent it on.
    impl.socket_borrowed = same_socket ? impl.socket_borrowed : n.socket_borrowed;
    impl.client = std::exchange(n.client, nullptr);
    impl.server = std::exchange(n.server, nullptr);
    n.socket_borrowed = false;
    impl.inbox.reset();
    impl.inbox_from = {};

    impl.member_information = std::move(n.member_information);
    impl.room_information = n.room_information;
    impl.member_count = n.member_count.load();
    impl.fake_ip = n.fake_ip;
    impl.nickname = n.nickname;
    {
        std::scoped_lock names(impl.username_mutex, n.username_mutex);
        impl.username = n.username;
    }
    impl.prover = std::move(n.prover);
    impl.join_gate = std::move(n.join_gate);
    impl.held_challenge = n.held_challenge;
    impl.challenge_answered = n.challenge_answered;
    impl.pending_fake_ip = n.pending_fake_ip;
    impl.join_deadline = n.join_deadline;
    impl.join_refusal = -1;
    impl.last_error = -1;
    impl.code_room_member = n.code_room_member.load();
    impl.visit_capacity = n.visit_capacity;
    impl.early_limit = n.early_limit.load();
    impl.code_visit = n.code_visit.load();
    // The shadow was admitted (its queue drained at its Join result): control stays on channel 1.
    impl.ClearEarly();
    impl.control_admitted = n.control_admitted.load();
    impl.control_channel_open = n.control_channel_open.load();
    impl.control_wrong_channel += n.control_wrong_channel.exchange(0);
    impl.control_gap += n.control_gap.exchange(0);
    n.ResetControl();
    {
        std::scoped_lock hooks(impl.code_room_hooks_mutex, n.code_room_hooks_mutex);
        impl.code_room_handler = std::move(n.code_room_handler);
        impl.code_room_router = std::move(n.code_room_router);
        // R25: the game gate follows the connection, as the router does: a shadow that joined the successor on the
        // raw socket has none, so the old room's tunnel is no longer asked.
        impl.game_tunnel = std::move(n.game_tunnel);
    }
    impl.departure = std::move(n.departure); // both loops are stopped here (see above)
    {
        std::scoped_lock sends(impl.send_list_mutex, n.send_list_mutex);
        // Game traffic queued meanwhile goes to the new room, then what the shadow had queued itself.
        impl.send_list.insert(impl.send_list.end(), std::make_move_iterator(n.send_list.begin()),
                              std::make_move_iterator(n.send_list.end()));
        n.send_list.clear();
        impl.raw_datagrams.insert(impl.raw_datagrams.end(), std::make_move_iterator(n.raw_datagrams.begin()),
                                  std::make_move_iterator(n.raw_datagrams.end()));
        n.raw_datagrams.clear();
        impl.outbound_failed.store(n.outbound_failed.load());
    }
    n.code_visit = nullptr;
    n.code_room_member = false;
    n.state = State::Idle; // a plain store: the shadow has no state callbacks, and holds no connection now

    if (rebind) {
        rebind();
    }
    impl.SetState(next_state); // Joined stays Joined: no callback
    std::vector<std::pair<std::optional<ProxyPacket>, std::optional<LDNPacket>>> held;
    u64 held_count = 0;
    u64 held_dropped = 0;
    if (n.held) {
        std::lock_guard lock(n.held->mutex);
        held.swap(n.held->items);
        held_count = n.held->held;
        held_dropped = n.held->dropped;
    }
    for (const auto& [proxy, ldn] : held) {
        if (proxy) {
            impl.Invoke<ProxyPacket>(*proxy);
        } else if (ldn) {
            impl.Invoke<LDNPacket>(*ldn);
        }
    }
    impl.Invoke(impl.room_information);
    impl.StartLoop();
    const auto gap = duration_cast<milliseconds>(steady_clock::now() - begun).count();
    {
        std::lock_guard lock(impl.counts_mutex);
        impl.last_hand_off = {};
        impl.last_hand_off.diverted = old_inbox ? old_inbox->accepted.load() : 0;
        impl.last_hand_off.dropped =
            old_inbox ? old_inbox->dropped_full.load() + old_inbox->dropped_oversize.load() : 0;
        impl.last_hand_off.held = held_count;
        impl.last_hand_off.held_dropped = held_dropped;
        impl.last_hand_off.gap_ms = static_cast<u32>(gap);
        impl.last_inbox = old_inbox;
    }
    impl.shadow.reset();
    LOG_INFO(Network, "Hand-over: committed gap_ms={} diverted={} dropped={} held={} held_dropped={}", gap,
             old_inbox ? old_inbox->accepted.load() : 0,
             old_inbox ? old_inbox->dropped_full.load() + old_inbox->dropped_oversize.load() : 0, held_count,
             held_dropped);
    return true;
}

void RoomMember::AbortNext() {
    auto& impl = *room_member_impl;
    std::lock_guard lifecycle_lock(impl.lifecycle);
    impl.DropShadow(); // its client, and with it the divert, goes first
    ResumeReads();
    bool lost = false;
    {
        RoomMemberImpl::OutsideLock lock(impl);
        lost = std::exchange(impl.old_gone, false);
    }
    if (lost && impl.IsConnected()) {
        // The old room had ended this connection while the next one was being joined: now that is the outcome.
        impl.SetIdleWithError(Error::LostConnection);
    }
}

RoomMember::HandOffCounts RoomMember::LastHandOff() const {
    auto& impl = *room_member_impl;
    std::lock_guard lock(impl.counts_mutex);
    auto counts = impl.last_hand_off;
    counts.late_dropped = impl.late_packets.load() + (impl.last_inbox ? impl.last_inbox->late.load() : 0);
    return counts;
}

RoomMember::ControlCounts RoomMember::CodeRoomControlCounts() const {
    const auto& impl = *room_member_impl;
    ControlCounts counts;
    counts.wrong_channel = impl.control_wrong_channel.load();
    counts.control_gap = impl.control_gap.load();
    counts.on_control_channel = impl.control_admitted.load() && impl.control_channel_open.load();
    counts.early_held = impl.early_held.load();
    counts.early_held_max = impl.early_held_max.load();
    counts.early_limit = impl.early_limit.load();
    counts.departures = impl.departures.load();
    counts.departure_votes = impl.departure_votes.load();
    counts.lingering = impl.lingering.load();
    counts.challenges = impl.challenges.load();
    counts.challenge_length = impl.challenge_length.load();
    counts.greetings = impl.greetings.load();
    counts.not_greeting = impl.not_greeting.load();
    return counts;
}

void RoomMember::SetCodeRoomJoinGate(std::function<bool()> ready) {
    room_member_impl->next_join_gate = std::move(ready);
}

void RoomMember::SetRawIntercept(RawIntercept intercept) {
    room_member_impl->raw_intercept = std::move(intercept);
}

void RoomMember::SetCodeRoomProver(CodeRoomProver prover, std::optional<CodeRoomLocalReport> report) {
    room_member_impl->next_local_report = prover ? std::move(report) : std::nullopt;
    room_member_impl->next_prover = std::move(prover);
}

void RoomMember::SetCodeRoomCapacity(std::uint32_t capacity) {
    room_member_impl->next_capacity = capacity;
}

void RoomMember::ClearRawIntercept() {
    room_member_impl->raw_intercept = {}; // also a hook set for a Join that never happened
    if (room_member_impl->client) {
        RawInterceptRegistry::Remove(room_member_impl->client);
    }
}

template void RoomMember::Unbind(CallbackHandle<ProxyPacket>);
template void RoomMember::Unbind(CallbackHandle<LDNPacket>);
template void RoomMember::Unbind(CallbackHandle<RoomMember::State>);
template void RoomMember::Unbind(CallbackHandle<RoomMember::Error>);
template void RoomMember::Unbind(CallbackHandle<RoomInformation>);
template void RoomMember::Unbind(CallbackHandle<ChatEntry>);
template void RoomMember::Unbind(CallbackHandle<StatusMessageEntry>);
template void RoomMember::Unbind(CallbackHandle<Room::BanList>);

} // namespace Network
