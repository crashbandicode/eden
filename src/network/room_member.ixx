// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

module;

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "network/admission_tunnel.h"
#include "network/adopted_socket.h"
#include "network/code_room_gate.h"
#include "network/datagram_inbox.h"
#include "network/raw_intercept.h"
#include "network/standby_leg.h"

export module network:member;

export import :announce;
export import :room;
export import :types;

import common.types;

export namespace Network {

using AnnounceMultiplayerRoom::GameInfo;
using AnnounceMultiplayerRoom::RoomInformation;

enum class LDNPacketType : u8 {
    Scan,
    ScanResp,
    Connect,
    SyncNetwork,
    Disconnect,
    DestroyNetwork,
};

struct LDNPacket {
    LDNPacketType type;
    IPv4Address local_ip;
    IPv4Address remote_ip;
    bool broadcast;
    std::vector<u8> data;
};

/// The native LDN layer's own goodbye for a frontend departure: given where to send, it sends what its game would on
/// leaving the native session (a station's Disconnect to its host, an access point's Destroy to its stations) and
/// leaves its own state as after them; nothing in any other state.
using LdnGoodbye = std::function<void(const std::function<void(const LDNPacket&)>& send)>;

/// Registers `owner`'s goodbye (an empty one removes it). RunLdnGoodbyes runs every registered one: before a leave or
/// close (RoomMember::SendLdnGoodbye), and at a committed hand-over (CodeRoomLink::ForwardCreatorGoodbye).
void SetLdnGoodbye(const void* owner, LdnGoodbye goodbye);

/// Runs every registered goodbye with `send`, outside the registry's lock; true when any packet was sent.
bool RunLdnGoodbyes(const std::function<void(const LDNPacket&)>& send);

/// Information about the received proxy packets.
struct ProxyPacket {
    SockAddrIn local_endpoint;
    SockAddrIn remote_endpoint;
    Protocol protocol;
    bool broadcast;
    std::vector<u8> data;
};

/// Represents a chat message.
struct ChatEntry {
    std::string nickname; ///< Nickname of the client who sent this message.
    /// Web services username of the client who sent this message, can be empty.
    std::string username;
    std::string message; ///< Body of the message.
};

/// Represents a system status message.
struct StatusMessageEntry {
    StatusMessageTypes type{}; ///< Type of the message
    /// Subject of the message. i.e. the user who is joining/leaving/being banned, etc.
    std::string nickname;
    std::string username;
};

/**
 * This is what a client [person joining a server] would use.
 * It also has to be used if you host a game yourself (You'd create both, a Room and a
 * RoomMembership for yourself)
 */
class RoomMember final {
public:
    enum class State : u8 {
        Uninitialized, ///< Not initialized
        Idle,          ///< Default state (i.e. not connected)
        Joining,       ///< The client is attempting to join a room.
        Joined,    ///< The client is connected to the room and is ready to send/receive packets.
        Moderator, ///< The client is connected to the room and is granted mod permissions.
    };

    enum class Error : u8 {
        // Reasons why connection was closed
        LostConnection, ///< Connection closed
        HostKicked,     ///< Kicked by the host

        // Reasons why connection was rejected
        UnknownError,    ///< Some error [permissions to network device missing or something]
        NameCollision,   ///< Somebody is already using this name
        IpCollision,     ///< Somebody is already using that fake-ip-address
        WrongVersion,    ///< The room version is not the same as for this RoomMember
        WrongPassword,   ///< The password doesn't match the one from the Room
        CouldNotConnect, ///< The room is not responding to a connection attempt
        RoomIsFull,      ///< Room is already at the maximum number of players
        HostBanned,      ///< The user is banned by the host

        // Reasons why moderation request failed
        PermissionDenied, ///< The user does not have mod permissions
        NoSuchUser,       ///< The nickname the user attempts to kick/ban does not exist

        // Reason why connection was closed (appended: the values above keep their numbers)
        RoomClosed, ///< The room's host closed the room
    };

    struct MemberInformation {
        std::string nickname;     ///< Nickname of the member.
        std::string username;     ///< The web services username of the member. Can be empty.
        std::string display_name; ///< The web services display name of the member. Can be empty.
        std::string avatar_url;   ///< Url to the member's avatar. Can be empty.
        GameInfo game_info;  ///< Name of the game they're currently playing, or empty if they're
                             /// not playing anything.
        IPv4Address fake_ip; ///< Fake Ip address associated with this member.
    };
    using MemberList = std::vector<MemberInformation>;

    // The handle for the callback functions
    template <typename T>
    using CallbackHandle = std::shared_ptr<std::function<void(const T&)>>;

    /**
     * Unbinds a callback function from the events.
     * @param handle The connection handle to disconnect
     */
    template <typename T>
    void Unbind(CallbackHandle<T> handle);

    RoomMember();
    ~RoomMember();

    /**
     * Returns the status of our connection to the room.
     */
    State GetState() const;

    /// Count from the last completely decoded room update, safe outside the network thread.
    u32 GetMemberCount() const;

    /**
     * Why the room refused the current Join (NameCollision, RoomIsFull, WrongVersion, ...), or nothing.
     * Set before the state returns to Idle, so a caller polling GetState sees the reason with it; cleared
     * by the next Join. Safe outside the network thread.
     */
    std::optional<Error> GetJoinRefusal() const;
    /// The last Error this member reported (refusal, lost connection, ...), or nothing; cleared by the next Join.
    /// A PrepareNext shadow has no callbacks, so this is how its end reason is read. Any thread.
    std::optional<Error> GetLastError() const;
    /// The Error's enumerator name, for traces.
    static std::string_view ErrorName(Error error);

    /**
     * Direct (P2P) joins: a raw-datagram hook installed on the punched client socket by the next Join with a
     * nonzero client_port, before its first service. Removed by ClearRawIntercept (any thread), Leave or
     * a failed Join. Ordinary joins never call it.
     */
    void SetRawIntercept(RawIntercept intercept);
    void ClearRawIntercept();

    /**
     * Code rooms: the next Join waits for the room's challenge and answers it with a proof from prover in
     * the password field (the password argument is then unused, and the verification token is sent empty).
     * Applies to the next Join only; Leave and every Join clear it.
     */
    void SetCodeRoomProver(CodeRoomProver prover, std::optional<CodeRoomLocalReport> report = {});
    /**
     * Code rooms: the room's capacity from the host's authenticated Grant (host included; 0 when unknown). The next
     * Join holds at most 2 + (capacity - 1) control frames before its Join result (R744; 3/5/9 for 2/4/8 seats).
     * Applies to the next Join only, like SetCodeRoomProver.
     */
    void SetCodeRoomCapacity(std::uint32_t capacity);
    /**
     * Code rooms: the next Join holds its answer to the room's challenge until ready returns true (asked on the
     * network thread after each frame and on each pass; never blocking). A member returning to a handed-over room
     * first reports itself on the control channel. Applies to the next Join only, like SetCodeRoomProver.
     */
    void SetCodeRoomJoinGate(std::function<bool()> ready);
    /// Whether the current join is a member of a room by code (it answered with a seat proof). Any thread.
    bool IsCodeRoomMember() const;
    /**
     * Code rooms: leaves the room at once and keeps the socket open for the caller (a hand-over moves the member's
     * socket to the next room). What was queued is sent first; the room is told by an immediate disconnect, not
     * waited for. Clears the hooks like Leave. Not from the network thread. Empty when there is no socket.
     */
    AdoptedSocket DetachSocket();
    /// Code rooms: the member's bound socket as the adapter ABI carries it, still owned by the member (a successor
    /// lends it to its room's adapter before it detaches), or AdoptedSocket::Invalid. The joining thread only.
    AdoptedSocket::Native NativeSocket() const;
    /// M3b part 3b: a standby leg (network/standby_leg.h) on this member's room socket, which stays the member's: the
    /// caller drops it before the socket is detached or closed. The network thread (or the joining thread). Null
    /// without a socket or for an invalid peer list.
    std::unique_ptr<StandbyLeg> MakeStandbyLeg(bool candidate, std::vector<StandbyPeer> peers) const;

    // --- M3b E2/E3: the next room is joined before this one is left (make before break) ---
    //
    // One reader per socket: YieldReads stops this member's ENet host reading; the socket's new reader diverts the
    // datagrams of this member's room server to the returned inbox (RawInterceptRegistry::InstallDivert) and this
    // member's network thread injects them. A shadow member (PrepareNext) does the whole admission to the next room
    // while this member stays Joined: no state callback, IsConnected() never false. CommitNext moves the shadow's
    // connection here; the old one leaves its room within 1 s, and anything it still receives is dropped and counted,
    // never delivered. Not from the network thread.

    /// Stops reading; null when not connected or already yielded.
    std::shared_ptr<DatagramInbox> YieldReads();
    /// Reads again (an aborted hand-over), unless the socket was released.
    void ResumeReads();
    /// The socket now belongs to another host (a successor's room server): this member never closes it, and keeps
    /// its connection until CommitNext retires it. Returns the socket for the taker to Release; empty if none.
    AdoptedSocket ReleaseSocket();
    /**
     * Creates the shadow member for the next room, or null (not connected, or one exists). share_socket: the shadow
     * reads this member's socket (this member yields its reads here); stage its hooks (prover, gate, pairs) on the
     * shadow and Join it without an adopted socket. Otherwise the shadow binds its own (the successor's loopback
     * member). The shadow has no callbacks: what it receives for the game before the commit is held and delivered,
     * in order, by CommitNext.
     */
    std::shared_ptr<RoomMember> PrepareNext(bool share_socket);
    /**
     * Moves the admitted shadow's connection here. rebind (optional) runs while both network threads are stopped,
     * e.g. to point a pair engine's sink at this member. False, with nothing changed, unless the shadow is Joined.
     */
    bool CommitNext(const std::function<void()>& rebind = {});
    /// Drops the shadow (its connection leaves the next room); this member reads again unless the socket was released.
    void AbortNext();
    struct HandOffCounts {
        u64 diverted = 0;     ///< old-room datagrams the new reader passed to this member
        u64 dropped = 0;      ///< diverted datagrams dropped (inbox full or oversize)
        u64 late_dropped = 0; ///< old-room packets and datagrams after the commit, never delivered
        u64 held = 0;         ///< game packets the shadow held until the commit
        u64 held_dropped = 0; ///< held packets over the bound
        u32 gap_ms = 0;       ///< both network threads stopped during the commit
    };
    /// The last commit's counts (any thread after CommitNext returned).
    HandOffCounts LastHandOff() const;

    /// Code-room control on its channel (R732/R736), over this member's life.
    struct ControlCounts {
        u64 wrong_channel = 0; ///< control frames on the wrong channel, dropped
        u64 control_gap = 0;   ///< visits ended by an early burst over its bound or an oversize frame
        bool on_control_channel = false; ///< this member's control goes on channel 1
        std::size_t early_held = 0;     ///< channel-1 control held before the Join result, now
        std::size_t early_held_max = 0; ///< the most ever held at once
        std::size_t early_limit = 0;    ///< the current visit's cap, from the granted capacity
        u64 departures = 0;      ///< Leaves that carried a departure vote (the front end saw Idle at once)
        u64 departure_votes = 0; ///< of those, votes ENet acknowledged before the disconnect
        bool lingering = false;  ///< a departure vote is being carried now
        u64 challenges = 0;               ///< join challenges received
        std::size_t challenge_length = 0; ///< the last challenge's length in bytes
        u64 greetings = 0;    ///< channel-0 control delivered as the return greeting
        u64 not_greeting = 0; ///< channel-0 control before the Join result dropped as not the greeting
    };
    ControlCounts CodeRoomControlCounts() const;

    /**
     * Code rooms, graceful leave (DESIGN "Graceful-leave carrier"). `begin` is asked by Leave, on the leaving thread
     * under the network lock: true when this visit carries its departure vote. Leave then sends the leave notice on
     * channel 1, shows Idle at once and returns; the network thread keeps only that control alive until `voted`
     * holds and ENet acknowledged everything, or for DepartureCarrierMs at most. A new Join, Leave, DetachSocket or
     * destruction ends it at once. Staged for the next Join like SetNextCodeRoomHooks (set after it).
     */
    struct CodeRoomDeparture {
        std::function<bool()> begin;
        std::function<bool()> voted;
    };
    void SetNextCodeRoomDeparture(CodeRoomDeparture departure);

    /// Code rooms: a control (`IdCodeRoomControl`) or relay (`IdCodeRoomRelay`) frame from the room. The body
    /// excludes the type byte. Called on the network thread; it may call SendCodeRoomRelay, SendRawDatagram and
    /// DeliverCodeRoomMessage, nothing that waits for the network thread.
    using CodeRoomMessageHandler = std::function<void(u8 type, std::span<const u8> body)>;
    /**
     * Code rooms: offered every room message (`IdProxyPacket`, complete, type byte first) before it goes to the
     * room; a broadcast only outside a hand-over's swap (R1002). Returning true takes it (a pair path carries it, or
     * for a broadcast one addressed copy per member went out); false sends it through the room as before. Called on
     * the sending thread, which may be any thread.
     */
    using CodeRoomPairRouter = std::function<bool(std::span<const u8> message)>;
    /// Stage both hooks for the next Join on the joining thread, like SetCodeRoomProver.
    void SetNextCodeRoomHooks(CodeRoomMessageHandler handler, CodeRoomPairRouter router,
                              const void* visit = nullptr);
    /// R1250 A: the room creator's own member. Its messages are offered to its router first (the creator's pair
    /// engine;
    /// false: the room carries it as before), and SendCodeRoomProxies takes its split broadcasts. Any thread.
    void SetCreatorRouter(CodeRoomPairRouter router);
    /// 0.3.2: the next Join's room connection runs in a member's tunnel (admission through a member): its ENet
    /// datagrams to the room go through the tunnel at its MTU, and the tunnel is told once when the room accepts the
    /// Join. Stage before Join, like the code-room hooks; a Leave clears it.
    void SetNextAdmissionTunnel(std::shared_ptr<AdmissionTunnel> tunnel);
    /// A watcher holds the pair engine alive. Only the visit that installed it may move the socket.
    bool CodeSwapRunning() const;
    bool OwnsCodeVisit(const void* visit) const;
    bool SwapCodeVisit(const void* visit, const std::function<bool()>& swap);
    /// A normal Leave, then `reason` to the error callbacks as when a room closes, if `visit` is still this member's
    /// connected visit (a follower that could not return to the successor leaves the retired room). False otherwise.
    bool LeaveCodeVisit(const void* visit, Error reason);
    /// Code rooms: `0x1b || member || frame` to the room, which forwards it to that member. Any thread. False when
    /// it was not queued. Overflow terminates the connection so later frames cannot overtake a lost head.
    bool SendCodeRoomRelay(std::span<const u8, 16> member, std::span<const u8> frame);
    /// Code rooms: this member's own `0x1a || frame` to the room's hub (e.g. its voting key). Any thread. False when
    /// not queued, including when the outgoing queue is busy; that refusal never ends the visit, so the caller keeps
    /// the frame and offers it again.
    bool SendCodeRoomControl(std::span<const u8> frame);
    /// Code rooms: a raw datagram from the room connection's own socket (pair probes and data). Queued and sent
    /// by the network thread on its next pass. Any thread. ip is in network order as written.
    /// allow, if set, revalidates the route at send time. failed can run on either thread and must be thread-safe.
    /// sent (0.3.2), if set, runs on the network thread right after the socket accepted the datagram, never after a
    /// refusal; like allow it must not block or take the caller's locks.
    void SendRawDatagram(const std::array<u8, 4>& ip, u16 port, std::vector<u8> bytes,
                         std::function<void()> failed = {}, std::function<bool()> allow = {},
                         std::function<void()> sent = {});
    /// Code rooms: addressed copies of one game broadcast (`IdProxyPacket`, broadcast flag clear) through the room,
    /// which hands each to its one member (R1002 C1). All or none, under the send list's lock; with a nonzero
    /// `reserve` (entries; at least the copies), only while the list plus that many stays at or below the half mark
    /// (R1005 A). They are mandatory once queued, as the broadcast they replace. Any thread. False when nothing was
    /// queued.
    bool SendCodeRoomProxies(std::span<const std::vector<u8>> copies, std::size_t reserve);
    /**
     * Code rooms: a room message that arrived over a pair path, delivered as if the room had sent it. Only
     * `IdProxyPacket` messages are accepted; returns false for anything else or a malformed message.
     */
    bool DeliverCodeRoomMessage(std::span<const u8> message);

    /**
     * Returns information about the members in the room we're currently connected to.
     */
    const MemberList& GetMemberInformation() const;

    /**
     * Returns the nickname of the RoomMember.
     */
    const std::string& GetNickname() const;

    /**
     * Returns the username of the RoomMember.
     */
    const std::string& GetUsername() const;

    /**
     * Returns the MAC address of the RoomMember.
     */
    const IPv4Address& GetFakeIpAddress() const;

    /**
     * Returns information about the room we're currently connected to.
     */
    RoomInformation GetRoomInformation() const;

    /**
     * Returns whether we're connected to a server or not.
     */
    bool IsConnected() const;

    /**
     * Attempts to join a room at the specified address and port, using the specified nickname.
     *
     * Direct joins: with a valid adopted_socket (the P2P adapter's bound UDP socket) the member's ENet host
     * adopts that socket instead of binding client_port; client_port, when nonzero, must be its bound port. ENet
     * then owns the socket (Leave closes it). When the join fails, the socket is closed once before Join returns.
     */
    void Join(const std::string& nickname, const char* server_addr = "127.0.0.1",
              u16 server_port = DefaultRoomPort, u16 client_port = 0,
              const IPv4Address& preferred_fake_ip = NoPreferredIP,
              const std::string& password = "", const std::string& token = "",
              AdoptedSocket adopted_socket = {}, std::function<bool(u16)> bind_creator = {});

    /**
     * Sends a Proxy packet to the room.
     * @param packet The WiFi packet to send.
     */
    void SendProxyPacket(const ProxyPacket& packet);

    /**
     * Sends an LDN packet to the room.
     * @param packet The WiFi packet to send.
     */
    void SendLdnPacket(const LDNPacket& packet);

    /**
     * A frontend leave or close, before the room connection goes (a hand-over sends it at its commit): the native
     * LDN layer's own goodbye (SetLdnGoodbye) goes out on this connection, and this returns once the room has
     * acknowledged it, at most the wait the detach path gives its last packets, so the Leave that follows cannot
     * drop it.
     */
    void SendLdnGoodbye();

    /**
     * Sends a chat message to the room.
     * @param message The contents of the message.
     */
    void SendChatMessage(const std::string& message);

    /**
     * Sends the current game info to the room.
     * @param game_info The game information.
     */
    void SendGameInfo(const GameInfo& game_info);

    /**
     * Sends a moderation request to the room.
     * @param type Moderation request type.
     * @param nickname The subject of the request. (i.e. the user you want to kick/ban)
     */
    void SendModerationRequest(RoomMessageTypes type, const std::string& nickname);

    /**
     * Attempts to retrieve ban list from the room.
     * If success, the ban list callback would be called. Otherwise an error would be emitted.
     */
    void RequestBanList();

    /**
     * Binds a function to an event that will be triggered every time the State of the member
     * changed. The function will be called every time the event is triggered. The callback function
     * must not bind or unbind a function. Doing so will cause a deadlock
     * @param callback The function to call
     * @return A handle used for removing the function from the registered list
     */
    CallbackHandle<State> BindOnStateChanged(std::function<void(const State&)> callback);

    /**
     * Binds a function to an event that will be triggered every time an error happened. The
     * function will be called every time the event is triggered. The callback function must not
     * bind or unbind a function. Doing so will cause a deadlock
     * @param callback The function to call
     * @return A handle used for removing the function from the registered list
     */
    CallbackHandle<Error> BindOnError(std::function<void(const Error&)> callback);

    /**
     * Binds a function to an event that will be triggered every time a ProxyPacket is received.
     * The function will be called every time the event is triggered.
     * The callback function must not bind or unbind a function. Doing so will cause a deadlock
     * @param callback The function to call
     * @return A handle used for removing the function from the registered list
     */
    CallbackHandle<ProxyPacket> BindOnProxyPacketReceived(
        std::function<void(const ProxyPacket&)> callback);

    /**
     * Binds a function to an event that will be triggered every time an LDNPacket is received.
     * The function will be called every time the event is triggered.
     * The callback function must not bind or unbind a function. Doing so will cause a deadlock
     * @param callback The function to call
     * @return A handle used for removing the function from the registered list
     */
    CallbackHandle<LDNPacket> BindOnLdnPacketReceived(
        std::function<void(const LDNPacket&)> callback);

    /**
     * Binds a function to an event that will be triggered every time the RoomInformation changes.
     * The function will be called every time the event is triggered.
     * The callback function must not bind or unbind a function. Doing so will cause a deadlock
     * @param callback The function to call
     * @return A handle used for removing the function from the registered list
     */
    CallbackHandle<RoomInformation> BindOnRoomInformationChanged(
        std::function<void(const RoomInformation&)> callback);

    /**
     * Binds a function to an event that will be triggered every time a ChatMessage is received.
     * The function will be called every time the event is triggered.
     * The callback function must not bind or unbind a function. Doing so will cause a deadlock
     * @param callback The function to call
     * @return A handle used for removing the function from the registered list
     */
    CallbackHandle<ChatEntry> BindOnChatMessageReceived(
        std::function<void(const ChatEntry&)> callback);

    /**
     * Binds a function to an event that will be triggered every time a StatusMessage is
     * received. The function will be called every time the event is triggered. The callback
     * function must not bind or unbind a function. Doing so will cause a deadlock
     * @param callback The function to call
     * @return A handle used for removing the function from the registered list
     */
    CallbackHandle<StatusMessageEntry> BindOnStatusMessageReceived(
        std::function<void(const StatusMessageEntry&)> callback);

    /**
     * Binds a function to an event that will be triggered every time a requested ban list
     * received. The function will be called every time the event is triggered. The callback
     * function must not bind or unbind a function. Doing so will cause a deadlock
     * @param callback The function to call
     * @return A handle used for removing the function from the registered list
     */
    CallbackHandle<Room::BanList> BindOnBanListReceived(
        std::function<void(const Room::BanList&)> callback);

    /**
     * Leaves the current room.
     */
    void Leave();

    /// Lifecycle thread only. Stop even an already idle departure carrier before releasing its socket.
    void StopAndJoin();
    /// Network shutdown only, after stopping the global member and before ENet teardown.
    static void DrainDepartureLoops();

private:
    class RoomMemberImpl;
    std::unique_ptr<RoomMemberImpl> room_member_impl;
};

inline const char* GetStateStr(const RoomMember::State& s) {
    switch (s) {
    case RoomMember::State::Uninitialized:
        return "Uninitialized";
    case RoomMember::State::Idle:
        return "Idle";
    case RoomMember::State::Joining:
        return "Joining";
    case RoomMember::State::Joined:
        return "Joined";
    case RoomMember::State::Moderator:
        return "Moderator";
    }
    return "Unknown";
}

inline const char* GetErrorStr(const RoomMember::Error& e) {
    switch (e) {
    case RoomMember::Error::LostConnection:
        return "LostConnection";
    case RoomMember::Error::HostKicked:
        return "HostKicked";
    case RoomMember::Error::UnknownError:
        return "UnknownError";
    case RoomMember::Error::NameCollision:
        return "NameCollision";
    case RoomMember::Error::IpCollision:
        return "IpCollision";
    case RoomMember::Error::WrongVersion:
        return "WrongVersion";
    case RoomMember::Error::WrongPassword:
        return "WrongPassword";
    case RoomMember::Error::CouldNotConnect:
        return "CouldNotConnect";
    case RoomMember::Error::RoomIsFull:
        return "RoomIsFull";
    case RoomMember::Error::HostBanned:
        return "HostBanned";
    case RoomMember::Error::PermissionDenied:
        return "PermissionDenied";
    case RoomMember::Error::NoSuchUser:
        return "NoSuchUser";
    case RoomMember::Error::RoomClosed:
        return "RoomClosed";
    default:
        return "Unknown";
    }
}

/// A short user-facing reason for a refused join (GetJoinRefusal), for status lines.
inline const char* DescribeJoinRefusal(const RoomMember::Error& e) {
    switch (e) {
    case RoomMember::Error::NameCollision:
        return "the nickname is invalid or already in use";
    case RoomMember::Error::RoomIsFull:
        return "the room is full";
    case RoomMember::Error::IpCollision:
        return "the virtual address is already in use";
    case RoomMember::Error::WrongVersion:
        return "the other device runs an incompatible Eden version";
    case RoomMember::Error::WrongPassword:
        return "the room password did not match";
    case RoomMember::Error::HostBanned:
        return "this device is banned from the room";
    default:
        return "the room refused the join";
    }
}

} // namespace Network
