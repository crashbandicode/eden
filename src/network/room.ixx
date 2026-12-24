// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

module;

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "network/adopted_socket.h"
#include "network/code_room_channels.h"
#include "network/code_room_gate.h"
#include "network/datagram_inbox.h"
#include "network/raw_intercept.h"

export module network:room;

export import :announce;
export import :types;

import common.types;

export namespace Network {

using AnnounceMultiplayerRoom::GameInfo;
using AnnounceMultiplayerRoom::Member;
using AnnounceMultiplayerRoom::RoomInformation;

constexpr u32 network_version = 1; ///< The version of this Room and RoomMember

constexpr u16 DefaultRoomPort = 24872;

constexpr u32 MaxMessageSize = 500;

/// Maximum number of concurrent connections allowed to this room.
constexpr u32 MaxConcurrentConnections = 254;

/// Channels each connection asks for: room/game traffic and admission on 0, code-room control on 1 (R732). ENet
/// settles on the smaller count of both ends; a one-channel room keeps everything on channel 0.
constexpr std::size_t NumChannels = CodeRoomChannels;

/// A special IP address that tells the room we're joining to assign us a IP address
/// automatically.
constexpr IPv4Address NoPreferredIP = {0xFF, 0xFF, 0xFF, 0xFF};

/// Eden clients request automatic assignment. GenerateFakeIPAddress fills the first /24
/// before moving to the next, and the standard room limit is 254 members. A custom server
/// can choose a different prefix, so derive the gateway from the assigned address.
constexpr IPv4Address RoomSubnetMask = {255, 255, 255, 0};

/// The router address of a room's virtual LAN: host 1 of the member's subnet, which is the first
/// address the room hands out.
constexpr IPv4Address RoomGateway(const IPv4Address& member_ip) {
    return {static_cast<u8>(member_ip[0] & RoomSubnetMask[0]),
            static_cast<u8>(member_ip[1] & RoomSubnetMask[1]),
            static_cast<u8>(member_ip[2] & RoomSubnetMask[2]), 1};
}

/// Round-robin address allocation (Ruling 721): the first address after `cursor` in cursor's /24 (hosts 1-254,
/// wrapping) that `taken` does not refuse; nullopt when all 254 are taken. Every member stays in the room's one /24
/// (RoomSubnetMask). The cursor is the last address the pool handed out; a fresh room starts at host 0 of its /24
/// (first address host 1) and a restored room at the successor's own address. A released address is reissued only
/// after the cursor has passed every other address of the /24 once since that address was last issued.
std::optional<IPv4Address> NextPoolAddress(const IPv4Address& cursor,
                                           const std::function<bool(const IPv4Address&)>& taken);

// The different types of messages that can be sent. The first byte of each packet defines the type
enum RoomMessageTypes : u8 {
    IdJoinRequest = 1,
    IdJoinSuccess,
    IdRoomInformation,
    IdSetGameInfo,
    IdProxyPacket,
    IdLdnPacket,
    IdChatMessage,
    IdNameCollision,
    IdIpCollision,
    IdVersionMismatch,
    IdWrongPassword,
    IdCloseRoom,
    IdRoomIsFull,
    IdStatusMessage,
    IdHostKicked,
    IdHostBanned,
    /// Moderation requests
    IdModKick,
    IdModBan,
    IdModUnban,
    IdModGetBanList,
    // Moderation responses
    IdModBanListResponse,
    IdModPermissionDenied,
    IdModNoSuchUser,
    IdJoinSuccessAsMod,
    /// Code rooms: the room's per-connection challenge (16 bytes) after a gated CONNECT. The member answers
    /// with its Join, whose password field carries the proof. Fixed at 25: SSC uses the same value.
    IdJoinChallenge,
    /// Code rooms: hub-to-member control, `0x1a || EDMI` (roster, addresses, introductions). Shared with SSC.
    IdCodeRoomControl,
    /// Code rooms: a pair frame between members through the hub, `0x1b || member[16] || EDMT`. The sender names the
    /// destination member; the hub writes the sender's own ID in its place before forwarding. Shared with SSC.
    IdCodeRoomRelay,
};
static_assert(IdJoinChallenge == 25, "the code-room challenge type is shared with SSC");
static_assert(IdCodeRoomControl == 0x1a && IdCodeRoomRelay == 0x1b, "the code-room envelopes are shared with SSC");

/// Types of system status messages
enum StatusMessageTypes : u8 {
    IdMemberJoin = 1,  ///< Member joining
    IdMemberLeave,     ///< Member leaving
    IdMemberKicked,    ///< A member is kicked from the room
    IdMemberBanned,    ///< A member is banned from the room
    IdAddressUnbanned, ///< A username / ip address is unbanned from the room
};

/// This is what a server [person creating a server] would use.
class Room final {
public:
    enum class State : u8 {
        Open,   ///< The room is open and ready to accept connections.
        Closed, ///< The room is not opened and can not accept connections.
    };

    Room();
    ~Room();

    /**
     * Gets the current state of the room.
     */
    State GetState() const;

    /**
     * Gets the room information of the room.
     */
    const RoomInformation& GetRoomInformation() const;

    /**
     * Gets the verify UID of this room.
     */
    std::string GetVerifyUID() const;

    /**
     * Gets a list of the mbmers connected to the room.
     */
    std::vector<Member> GetRoomMemberList() const;

    /**
     * Checks if the room is password protected
     */
    bool HasPassword() const;

    using UsernameBanList = std::vector<std::string>;
    using IPBanList = std::vector<std::string>;

    using BanList = std::pair<UsernameBanList, IPBanList>;

    /**
     * Creates the socket for this room. Will bind to default address if
     * server is empty string.
     *
     * Direct rooms: with a valid adopted_socket (the P2P adapter's bound UDP socket) the room's ENet host
     * adopts that socket instead of binding server/server_port; server_port, when nonzero, must be its bound port.
     * ENet then owns the socket and Destroy closes it. When Create fails, the socket is closed once on return.
     * For a successor, loan names the previous member's socket instead. After server setup and before
     * the new reader runs, take_installed reports progress, drains the old member and transfers that
     * same socket. Returning an empty owner aborts setup without closing the borrowed socket.
     */
    bool Create(const std::string& name, const std::string& description = "",
                const std::string& server = "", u16 server_port = DefaultRoomPort,
                const std::string& password = "",
                const u32 max_connections = MaxConcurrentConnections,
                const std::string& host_username = "", const GameInfo = {},
                const BanList& ban_list = {}, AdoptedSocket adopted_socket = {},
                AdoptedSocket::Native loan = AdoptedSocket::Invalid,
                std::function<AdoptedSocket()> take_installed = {});

    /**
     * Direct (P2P) rooms: admit only these transport tuples ("a.b.c.d", port; port 0 = any port of that
     * address, for the local creator). Must be called before Create; returns false otherwise or on a bad
     * address. Ordinary rooms never call it and admit anyone with the password.
     */
    bool SetAllowedPeers(const std::vector<std::pair<std::string, u16>>& peers);

    /**
     * Direct (P2P) rooms: a raw-datagram hook installed on the room's socket at Create, before its first
     * service (event-driven hand-off). Must be called before Create; returns false otherwise. Removed by
     * ClearRawIntercept (any thread) or Destroy. Ordinary rooms never call it.
     */
    bool SetRawIntercept(RawIntercept intercept);
    void ClearRawIntercept();
    /**
     * M3b E2: a successor's room reads the socket it was lent at once; the datagrams of the member's old room go to
     * this inbox (RoomMember::YieldReads) for the member's network thread. Before Create only; false otherwise.
     */
    bool SetReadDivert(std::shared_ptr<DatagramInbox> inbox);
    /// Code-room control frames dropped for arriving on the wrong ENet channel (R732), over the room's life.
    u64 ControlWrongChannel() const;
    /// Code rooms: game or LDN datagrams dropped because their claimed source was not the sender's own address
    /// (R734 item 4), over the room's life.
    u64 SourceMismatches() const;

    /**
     * Code rooms: remote members are admitted by seat proofs checked through gate (see code_room_gate.h);
     * only the loopback creator uses the password. Must be called before Create; returns false otherwise.
     * The room keeps the gate until Destroy and calls it only on its service thread.
     */
    bool SetCodeRoomGate(std::shared_ptr<CodeRoomGate> gate);

    /**
     * Sets the verification GUID of the room.
     */
    void SetVerifyUID(const std::string& uid);

    /**
     * Gets the ban list (including banned usernames and IPs) of the room.
     */
    BanList GetBanList() const;

    /**
     * Destroys the socket
     */
    void Destroy();

private:
    class RoomImpl;
    std::unique_ptr<RoomImpl> room_impl;
};

} // namespace Network
