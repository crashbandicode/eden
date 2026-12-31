// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

module;

#include <algorithm>
#include <chrono>
#include <array>
#include <atomic>
#include <cstring>
#include <iomanip>
#include <functional>
#include <system_error>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <regex>
#include <shared_mutex>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <format>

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
#include "network/raw_intercept.h"

module network;

import common.types;

import :room;
import :packet;
import :member; // LDNPacket and the LDN goodbye (ForwardCreatorGoodbye)

namespace Network {

class Room::RoomImpl final : public CodeRoomLink {
public:
    std::mutex start_barrier;
    ENetHost* server = nullptr; ///< Network interface.

    std::atomic<State> state{State::Closed}; ///< Current state of the room.
    RoomInformation room_information;        ///< Information about this room.

    std::string verify_uid;              ///< A GUID which may be used for verification.
    mutable std::mutex verify_uid_mutex; ///< Mutex for verify_uid

    std::string password; ///< The password required to connect to this room.

    /// Direct (P2P) rooms only: the transport tuples allowed in, set before Create and read-only after.
    /// Empty: anyone (ordinary rooms). A port of 0 allows any port of that address (the local creator).
    std::vector<ENetAddress> allowed_peers;
    /// Direct (P2P) rooms only: raw hook for the punched socket, set before Create.
    RawIntercept raw_intercept;
    std::shared_ptr<DatagramInbox> read_divert; ///< M3b E2, installed at Create (see SetReadDivert)
    /// Code-room control frames on the wrong channel (R732): dropped and counted, never handled.
    std::atomic<u64> control_wrong_channel{0};
    /// Code rooms (R734 item 4): room-path datagrams whose claimed source is not the sending member's own address.
    std::atomic<u64> source_mismatch{0};
    /// Code rooms bind a game or LDN datagram to the connection that sent it: the claimed source must be that
    /// member's current address at ingress. The destination is address-only. After a pool wrap
    /// a delayed unicast can reach the new holder. Other rooms keep the stock behaviour.
    bool SourceIsSender(const ENetPeer* peer, const IPv4Address& source) {
        if (!code_gate) {
            return true;
        }
        std::lock_guard lock(member_mutex);
        const auto it = std::find_if(members.begin(), members.end(),
                                     [peer](const Member& member) { return member.peer == peer; });
        if (it != members.end() && it->fake_ip == source) {
            return true;
        }
        source_mismatch.fetch_add(1);
        return false;
    }
    bool PeerAllowed(const ENetAddress& a) const {
        if (allowed_peers.empty()) {
            return true;
        }
        return std::any_of(allowed_peers.begin(), allowed_peers.end(), [&](const ENetAddress& p) {
            return p.host == a.host && (p.port == 0 || p.port == a.port);
        });
    }
    /// Direct rooms only: the verified remote peer, i.e. the allowed tuple with an explicit port (the local
    /// creator's entry has port 0).
    bool IsVerifiedRemote(const ENetAddress& a) const {
        return std::any_of(allowed_peers.begin(), allowed_peers.end(), [&](const ENetAddress& p) {
            return p.port != 0 && p.host == a.host && p.port == a.port;
        });
    }

    /// Code rooms only: remote admission by seat proof, set before Create and kept until Destroy.
    std::shared_ptr<CodeRoomGate> code_gate;

    /// Code rooms only: one entry per remote connection, from its CONNECT to its departure. Service thread only.
    struct CodeConnection {
        ENetPeer* peer = nullptr;
        u32 connect_id = 0; ///< ENet reuses peer slots; the connect ID tells two connections on one slot apart.
        CodeRoomChallenge challenge{};
        u64 seat = 0;          ///< Nonzero once VerifyJoin accepted this connection's proof.
        std::vector<u8> join;  ///< The accepted Join packet, so an identical retransmission is ignored.
        /// Set once the member left by its notice and the gate kept its old control as a vote carrier: no longer a
        /// member, only that seat's control frames pass, and the connection ends at this time at the latest.
        std::optional<std::chrono::steady_clock::time_point> carrier_until;
    };
    std::vector<CodeConnection> code_connections;
    /// Code rooms: the creator's exact loopback tuple once it joined by password; other creator connections are refused.
    std::optional<ENetAddress> code_creator;
    u32 creator_connect_id = 0;
    bool IsOtherCreator(const ENetAddress& a) const {
        return code_creator && (code_creator->host != a.host || code_creator->port != a.port);
    }

    /// Code rooms: the local creator's loopback entry (port 0) in allowed_peers.
    bool IsLoopbackCreator(const ENetAddress& a) const {
        return std::any_of(allowed_peers.begin(), allowed_peers.end(), [&](const ENetAddress& p) {
            return p.port == 0 && p.host == a.host;
        });
    }
    static CodeRoomTuple TupleOf(const ENetAddress& a) {
        return {ENET_NET_TO_HOST_32(a.host), a.port};
    }
    CodeConnection* FindCodeConnection(const ENetPeer* peer) {
        auto it = std::find_if(code_connections.begin(), code_connections.end(), [peer](const auto& c) {
            return c.peer == peer && c.connect_id == peer->connectID;
        });
        return it == code_connections.end() ? nullptr : &*it;
    }
    bool HasCodeConnection(const ENetPeer* peer) const {
        return std::any_of(code_connections.begin(), code_connections.end(), [peer](const auto& c) {
            return c.peer == peer && c.connect_id == peer->connectID;
        });
    }
    /// A departed member's vote carrier for this seat (see CodeRoomGate::Departing), or null.
    const CodeConnection* CarrierConnection(u64 seat) const {
        const auto it = std::find_if(code_connections.begin(), code_connections.end(), [seat](const auto& c) {
            return c.seat == seat && c.carrier_until && std::chrono::steady_clock::now() < *c.carrier_until &&
                   c.connect_id == c.peer->connectID;
        });
        return it == code_connections.end() ? nullptr : &*it;
    }
    /// Takes the peer's member entry out of the list (address released per R748); its name and address for the
    /// leave announcement, both empty when the peer held no entry.
    void RemoveMember(const ENetPeer* peer, std::string& nickname, std::string& ip);
    /// A seated member's own leave notice (CodeRoomLeaveNotice on channel 1).
    void HandleLeaveNotice(ENetPeer* peer, CodeConnection& code);
    bool IsMember(const ENetPeer* peer) const {
        std::shared_lock lock(member_mutex);
        return std::any_of(members.begin(), members.end(),
                           [peer](const auto& member) { return member.peer == peer; });
    }

    /// Code rooms: a new connection. The creator's loopback tuple goes on to the password Join; any other
    /// tuple must hold an attaching or active seat and receives a fresh challenge for its Join proof.
    void OpenCodeConnection(ENetPeer* peer);
    /// Code rooms: the connection is gone or refused. Releases its seat, if it had one, exactly once.
    void CloseCodeConnection(ENetPeer* peer);
    /// Code rooms: disconnects connections that have not joined yet and whose seat the gate has dropped
    /// (an attach that ran past its deadline).
    void SweepCodeConnections();

    struct Member {
        std::string nickname; ///< The nickname of the member.
        GameInfo game_info;   ///< The current game of the member
        IPv4Address fake_ip;  ///< The assigned fake ip address of the member.
        ENetPeer* peer; ///< The remote peer.
    };
    using MemberList = std::vector<Member>;
    MemberList members;                     ///< Information about the members of this room
    mutable std::shared_mutex member_mutex; ///< Mutex for locking the members list
    /// The last address the pool handed out (GenerateFakeIPAddress, under member_mutex); unset until the first.
    std::optional<IPv4Address> pool_cursor;
    /// Code rooms (Ruling 748, option b): addresses of members that left, until the round-robin cursor has passed
    /// them. Until then a different member asking for one gets the next pool address instead. Under member_mutex.
    std::vector<IPv4Address> released_addresses;
    void ReleaseAddress(const IPv4Address& address) {
        if (code_gate && std::find(released_addresses.begin(), released_addresses.end(), address) ==
                             released_addresses.end()) {
            released_addresses.push_back(address);
        }
    }
    bool ReleasedUnpassed(const IPv4Address& address) const {
        std::lock_guard lock(member_mutex);
        return std::find(released_addresses.begin(), released_addresses.end(), address) != released_addresses.end();
    }

    UsernameBanList username_ban_list; ///< List of banned usernames
    IPBanList ip_ban_list;             ///< List of banned IP addresses
    mutable std::mutex ban_list_mutex; ///< Mutex for the ban lists

    RoomImpl() {}

    /// Thread that receives and dispatches network packets
    std::optional<std::jthread> room_thread;

    void StartLoop();

    /**
     * Parses and answers a room join request from a client.
     * Validates the uniqueness of the username and assigns the MAC address
     * that the client will use for the remainder of the connection.
     */
    void HandleJoinRequest(const ENetEvent* event);

    /**
     * Parses and answers a kick request from a client.
     * Validates the permissions and that the given user exists and then kicks the member.
     */
    void HandleModKickPacket(const ENetEvent* event);

    /**
     * Parses and answers a ban request from a client.
     * Validates the permissions and bans the user (by forum username or IP).
     */
    void HandleModBanPacket(const ENetEvent* event);

    /**
     * Parses and answers a unban request from a client.
     * Validates the permissions and unbans the address.
     */
    void HandleModUnbanPacket(const ENetEvent* event);

    /**
     * Parses and answers a get ban list request from a client.
     * Validates the permissions and returns the ban list.
     */
    void HandleModGetBanListPacket(const ENetEvent* event);

    /**
     * Returns whether the nickname is valid, ie. isn't already taken by someone else in the room.
     */
    bool IsValidNickname(const std::string& nickname) const;

    /**
     * Direct (P2P) rooms only. Both seats of a direct room were verified by the transport before the
     * room existed, and both commonly keep the default nickname, so a name already in use is not a
     * reason to refuse the second seat: it is admitted under a distinct name ("Eden" -> "Eden-2").
     * The verified remote peer never takes the host's own name, so the local creator keeps it (and the
     * moderator rights tied to it) whichever join arrives first. Returns nothing when the request must
     * still be refused: a malformed nickname, or a second request from an already admitted peer.
     */
    std::optional<std::string> AssignDirectNickname(const std::string& requested,
                                                    const ENetPeer* peer) const;

    /**
     * Returns whether the fake ip address is valid, ie. isn't already taken by someone else in the
     * room.
     */
    bool IsValidFakeIPAddress(const IPv4Address& address, const CodeRoomTuple& joining = {}) const;

    /**
     * Returns whether a user has mod permissions.
     */
    bool HasModPermission(const ENetPeer* client) const;

    /**
     * Sends a ID_ROOM_IS_FULL message telling the client that the room is full.
     */
    void SendRoomIsFull(ENetPeer* client);

    /**
     * Sends a ID_ROOM_NAME_COLLISION message telling the client that the name is invalid.
     */
    void SendNameCollision(ENetPeer* client);

    /**
     * Sends a ID_ROOM_IP_COLLISION message telling the client that the IP is invalid.
     */
    void SendIPCollision(ENetPeer* client);

    /**
     * Sends a ID_ROOM_VERSION_MISMATCH message telling the client that the version is invalid.
     */
    void SendVersionMismatch(ENetPeer* client);

    /**
     * Sends a ID_ROOM_WRONG_PASSWORD message telling the client that the password is wrong.
     */
    void SendWrongPassword(ENetPeer* client);

    /**
     * Notifies the member that its connection attempt was successful,
     * and it is now part of the room.
     */
    void SendJoinSuccess(ENetPeer* client, IPv4Address fake_ip);

    /**
     * Notifies the member that its connection attempt was successful,
     * and it is now part of the room, and it has been granted mod permissions.
     */
    void SendJoinSuccessAsMod(ENetPeer* client, IPv4Address fake_ip);

    /**
     * Sends a IdHostKicked message telling the client that they have been kicked.
     */
    void SendUserKicked(ENetPeer* client);

    /**
     * Sends a IdHostBanned message telling the client that they have been banned.
     */
    void SendUserBanned(ENetPeer* client);

    /**
     * Sends a IdModPermissionDenied message telling the client that they do not have mod
     * permission.
     */
    void SendModPermissionDenied(ENetPeer* client);

    /**
     * Sends a IdModNoSuchUser message telling the client that the given user could not be found.
     */
    void SendModNoSuchUser(ENetPeer* client);

    /**
     * Sends the ban list in response to a client's request for getting ban list.
     */
    void SendModBanListResponse(ENetPeer* client);

    /**
     * Notifies the members that the room is closed,
     */
    void SendCloseMessage();

    /**
     * Sends a system message to all the connected clients.
     */
    void SendStatusMessage(StatusMessageTypes type, const std::string& nickname,
                           const std::string& username, const std::string& ip);

    /**
     * Sends the information about the room, along with the list of members
     * to every connected client in the room.
     * The packet has the structure:
     * <MessageID>ID_ROOM_INFORMATION
     * <String> room_name
     * <String> room_description
     * <u32> member_slots: The max number of clients allowed in this room
     * <String> uid
     * <u16> port
     * <u32> num_members: the number of currently joined clients
     * This is followed by the following three values for each member:
     * <String> nickname of that member
     * <IPv4Address> fake_ip of that member
     * <String> game_name of that member
     */
    void BroadcastRoomInformation();

    /**
     * Generates a free MAC address to assign to a new client.
     * The first 3 bytes are the NintendoOUI 0x00, 0x1F, 0x32
     */
    IPv4Address GenerateFakeIPAddress();

    /**
     * Broadcasts this packet to all members except the sender.
     * @param event The ENet event containing the data
     */
    void HandleProxyPacket(const ENetEvent* event);

    /// Code rooms: a member's pair frame for another member, forwarded under the sender's own member ID.
    void HandleCodeRoomRelay(const ENetEvent* event);
    void HandleCodeRoomControl(const ENetEvent* event);
    /// The live code connection holding this seat, if its member is in the room.
    const CodeConnection* SeatConnection(u64 seat) const;

    // CodeRoomLink (room service thread).
    bool SendControl(u64 seat, std::span<const u8> frame) override;
    std::optional<std::array<u8, 4>> SeatAddress(u64 seat) override;
    std::optional<CodeRoomTuple> SeatTuple(u64 seat) override;
    std::uint32_t SeatRoundTrip(u64 seat) override;
    std::optional<SeatLinkReading> SeatLink(u64 seat) override;
    bool SendCarried(u64 seat, const std::array<u8, 16>& from_word, std::span<const u8> frame) override;
    std::optional<std::array<u8, 4>> CreatorAddress() override;
    void Retire(u64 seat) override;
    void ForwardCreatorGoodbye() override;
    void ResendNow(u64 seat) override;
    /// The room address of this peer's member, if it is in the room.
    std::optional<std::array<u8, 4>> MemberAddress(const ENetPeer* peer) const;

    /**
     * Broadcasts this packet to all members except the sender.
     * @param event The ENet event containing the data
     */
    void HandleLdnPacket(const ENetEvent* event);
    /// Routes one LDN message (its wire bytes) as sent by this peer's member.
    void ForwardLdn(const ENetPeer* sender, const u8* data, std::size_t size);

    /**
     * Extracts a chat entry from a received ENet packet and adds it to the chat queue.
     * @param event The ENet event that was received.
     */
    void HandleChatPacket(const ENetEvent* event);

    /**
     * Extracts the game name from a received ENet packet and broadcasts it.
     * @param event The ENet event that was received.
     */
    void HandleGameInfoPacket(const ENetEvent* event);

    /**
     * Removes the client from the members list if it was in it and announces the change
     * to all other clients.
     */
    void HandleClientDisconnection(ENetPeer* client);
};

namespace {
/// 0.3.2: the room's ENet outgoing hook while a carried seat exists. A carried seat's datagram goes through the
/// gate's tunnel; every other peer's is ENet's own send.
int ENET_CALLBACK CarriedOutgoing(ENetHost* host, void* context, const ENetAddress* address, const ENetBuffer* buffers,
                                  std::size_t count) {
    auto* gate = static_cast<CodeRoomGate*>(context);
    if (gate != nullptr) {
        std::array<u8, ENET_PROTOCOL_MAXIMUM_MTU> flat;
        std::size_t size = 0;
        bool fits = true;
        for (std::size_t i = 0; i < count && fits; ++i) {
            fits = buffers[i].dataLength <= flat.size() - size;
            if (fits) {
                std::memcpy(flat.data() + size, buffers[i].data, buffers[i].dataLength);
                size += buffers[i].dataLength;
            }
        }
        if (fits) {
            const int sent = gate->CarriedSend(static_cast<std::uintptr_t>(host->socket),
                                               ENET_NET_TO_HOST_32(address->host), address->port, flat.data(), size);
            if (sent != -2) {
                return sent;
            }
        }
    }
    return enet_socket_send(host->socket, address, buffers, count);
}
} // namespace

// RoomImpl
void Room::RoomImpl::StartLoop() {
    room_thread.emplace([&](std::stop_token stoken) {
        {
            // On succession the old member alone still services the socket until its final drain.
            std::lock_guard ready(start_barrier);
            if (state == State::Closed) {
                return;
            }
        }
        while (state != State::Closed) {
            ENetEvent event;
            if (code_gate) {
                SweepCodeConnections(); // expire old vote routes before another control submission
            }
            RawInterceptRegistry::Idle(server);
            // 0.3.2: while a carried seat exists (a guest in a member's tunnel), ENet's sends go through the gate,
            // which seals that seat's datagrams and leaves every other peer's to ENet's own send.
            if (code_gate && code_gate->CarriedSeats()) {
                server->outgoing = &CarriedOutgoing;
                server->outgoingContext = code_gate.get();
            } else {
                server->outgoing = nullptr;
                server->outgoingContext = nullptr;
            }
            if (enet_host_service(server, &event, 5) > 0) {
                switch (event.type) {
                case ENET_EVENT_TYPE_RECEIVE:
                    if (code_gate && event.channelID != RoomChannel && event.packet->dataLength != 0 &&
                        event.packet->data[0] != IdCodeRoomControl) {
                        control_wrong_channel.fetch_add(1);
                        enet_packet_destroy(event.packet);
                        break;
                    }
                    if (event.packet->dataLength == 0) {
                        enet_packet_destroy(event.packet);
                        break;
                    }
                    // A code room serves nothing but the Join (and, from a gated connection, its own control
                    // frames: a returning member reports itself before its Join) to a connection that is not a
                    // member yet.
                    if (code_gate && event.packet->data[0] != IdJoinRequest &&
                        event.packet->data[0] != IdCodeRoomControl && !IsMember(event.peer)) {
                        enet_packet_destroy(event.packet);
                        break;
                    }
                    switch (event.packet->data[0]) {
                    case IdJoinRequest:
                        HandleJoinRequest(&event);
                        break;
                    case IdSetGameInfo:
                        HandleGameInfoPacket(&event);
                        break;
                    case IdProxyPacket:
                        HandleProxyPacket(&event);
                        break;
                    case IdCodeRoomRelay:
                        HandleCodeRoomRelay(&event);
                        break;
                    case IdCodeRoomControl:
                        HandleCodeRoomControl(&event);
                        break;
                    case IdLdnPacket:
                        HandleLdnPacket(&event);
                        break;
                    case IdChatMessage:
                        HandleChatPacket(&event);
                        break;
                    // Moderation
                    case IdModKick:
                        HandleModKickPacket(&event);
                        break;
                    case IdModBan:
                        HandleModBanPacket(&event);
                        break;
                    case IdModUnban:
                        HandleModUnbanPacket(&event);
                        break;
                    case IdModGetBanList:
                        HandleModGetBanListPacket(&event);
                        break;
                    }
                    enet_packet_destroy(event.packet);
                    break;
                // The seat hold (SeatHold*Ms): a seat resumes while its ENet peer still exists; ENet's own timeout
                // ending it ends the seat at once. Row 8 (path restored -> ResendNow) comes from the gate's pass.
                case ENET_EVENT_TYPE_DISCONNECT:
                    HandleClientDisconnection(event.peer);
                    break;
                case ENET_EVENT_TYPE_CONNECT:
                    if (code_gate) {
                        enet_peer_timeout(event.peer, 0, SeatHoldMinimumMs, SeatHoldMaximumMs); // the seat hold
                        OpenCodeConnection(event.peer);
                        break;
                    }
                    // A direct room admits only the verified peer's tuple and the local creator.
                    if (!PeerAllowed(event.peer->address)) {
                        enet_peer_disconnect_now(event.peer, 0);
                    }
                    break;
                case ENET_EVENT_TYPE_NONE:
                    break;
                }
            }
            // R1250 A (Ruling 1264): last in the pass, the room socket's one spare datagram (already charged, best
            // effort): the creator's pair recovery. No hook asks for one without a creator engine.
            RawInterceptRegistry::Spare(server);
        }
        // Close the connection to all members:
        SendCloseMessage();
    });
}

namespace {

/// A code-room Join proof as sent in the password field: exactly 64 lowercase hexadecimal characters.
std::optional<CodeRoomProof> ParseCodeRoomProof(std::string_view text) {
    if (text.size() != CodeRoomProofSize * 2) {
        return std::nullopt;
    }
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        return -1;
    };
    CodeRoomProof proof{};
    for (std::size_t i = 0; i < proof.size(); ++i) {
        const int high = nibble(text[2 * i]);
        const int low = nibble(text[2 * i + 1]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        proof[i] = static_cast<u8>((high << 4) | low);
    }
    return proof;
}

} // namespace

void Room::RoomImpl::OpenCodeConnection(ENetPeer* peer) {
    CloseCodeConnection(peer); // a reused slot: whatever an earlier connection on it left behind is gone
    if (!code_gate->RouteAllowed(TupleOf(peer->address))) {
        // Without a seat only the creator's loopback tuple may stay; it joins with the in-process password. Once
        // the creator is in, its exact tuple is the only one.
        if (!IsLoopbackCreator(peer->address) || IsOtherCreator(peer->address)) {
            enet_peer_disconnect_now(peer, 0);
        }
        return;
    }
    // Reject only after the tuple gate and before issuing a challenge or a return greeting.
    if (!CodeRoomChannelsReady(peer->channelCount)) {
        SendVersionMismatch(peer);
        enet_peer_disconnect_later(peer, 0);
        return;
    }
    CodeConnection connection;
    connection.peer = peer;
    connection.connect_id = peer->connectID;
    // std::random_device draws from the operating system's generator on every supported platform. The
    // challenge only has to be unpredictable and fresh per connection; the proof's key stays in the adapter.
    std::random_device os_random;
    for (std::size_t i = 0; i < connection.challenge.size(); i += sizeof(u32)) {
        const u32 word = os_random();
        std::memcpy(connection.challenge.data() + i, &word, sizeof(word));
    }
    Packet packet;
    packet.Write(static_cast<u8>(IdJoinChallenge));
    packet.Append(connection.challenge.data(), connection.challenge.size());
    code_connections.push_back(std::move(connection));
    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    if (!enet_packet || enet_peer_send(peer, 0, enet_packet) != 0) {
        if (enet_packet) {
            enet_packet_destroy(enet_packet);
        }
        enet_peer_disconnect_now(peer, 0);
        CloseCodeConnection(peer);
        return;
    }
    // A handed-over room greets a returning member right behind the challenge, on the same reliable channel.
    for (const auto& frame : code_gate->Greeting(TupleOf(peer->address))) {
        if (frame.empty() || frame.size() > CodeRoomRelayMax) {
            continue;
        }
        std::vector<u8> bytes;
        bytes.reserve(frame.size() + 1);
        bytes.push_back(static_cast<u8>(IdCodeRoomControl));
        bytes.insert(bytes.end(), frame.begin(), frame.end());
        ENetPacket* greeting = enet_packet_create(bytes.data(), bytes.size(), ENET_PACKET_FLAG_RELIABLE);
        if (greeting == nullptr || enet_peer_send(peer, 0, greeting) != 0) {
            if (greeting != nullptr) {
                enet_packet_destroy(greeting);
            }
            enet_peer_disconnect_now(peer, 0); // a member missing its greeting could never report itself
            CloseCodeConnection(peer);
            return;
        }
    }
    enet_host_flush(server);
}

void Room::RoomImpl::CloseCodeConnection(ENetPeer* peer) {
    // By slot, not by connect ID: ENet resets the peer (connectID 0) before it returns the DISCONNECT event, and
    // a slot has at most one live connection, so every entry on it belongs to a connection that is ending or gone.
    std::vector<u64> seats;
    std::erase_if(code_connections, [&](const CodeConnection& c) {
        if (c.peer != peer) {
            return false;
        }
        if (c.seat != 0) {
            seats.push_back(c.seat);
        }
        return true;
    });
    for (const u64 seat : seats) {
        code_gate->Release(seat);
    }
}

void Room::RoomImpl::SweepCodeConnections() {
    // A vote carrier whose time is up ends now (forced, never a disconnect that could outlive it); Release follows.
    const auto now = std::chrono::steady_clock::now();
    std::vector<ENetPeer*> expired;
    for (const auto& connection : code_connections) {
        if (connection.carrier_until && now >= *connection.carrier_until) {
            expired.push_back(connection.peer);
        }
    }
    for (ENetPeer* peer : expired) {
        enet_peer_disconnect_now(peer, 0);
        CloseCodeConnection(peer);
    }
    for (std::size_t i = 0; i < code_connections.size();) {
        auto& connection = code_connections[i];
        if (connection.seat != 0 || code_gate->RouteAllowed(TupleOf(connection.peer->address))) {
            ++i;
            continue;
        }
        ENetPeer* peer = connection.peer;
        code_connections.erase(code_connections.begin() + static_cast<std::ptrdiff_t>(i));
        enet_peer_disconnect_now(peer, 0);
    }
}

void Room::RoomImpl::HandleJoinRequest(const ENetEvent* event) {
    // Code rooms: a remote Join answers this connection's challenge with a seat proof.
    CodeConnection* code = code_gate ? FindCodeConnection(event->peer) : nullptr;
    if (code_gate && code == nullptr && IsMember(event->peer)) {
        return; // Never insert the creator twice on one connection.
    }
    if (code != nullptr && code->carrier_until) {
        return; // a departed member's vote carrier never joins again
    }
    if (code_gate && code == nullptr &&
        (!IsLoopbackCreator(event->peer->address) || IsOtherCreator(event->peer->address))) {
        enet_peer_disconnect_now(event->peer, 0); // a remote Join without a challenge on this connection
        return;
    }
    if (code_gate && !CodeRoomChannelsReady(event->peer->channelCount)) {
        SendVersionMismatch(event->peer);
        enet_peer_disconnect_later(event->peer, 0);
        return;
    }
    if (code != nullptr) {
        if (code->seat != 0) {
            // Already admitted on this connection: an identical retransmission is ignored, anything else
            // ends the connection.
            const auto* data = event->packet->data;
            if (!std::equal(code->join.begin(), code->join.end(), data, data + event->packet->dataLength)) {
                HandleClientDisconnection(event->peer);
            }
            return;
        }
    } else if (!PeerAllowed(event->peer->address)) {
        enet_peer_disconnect_now(event->peer, 0); // never reaches the password check
        return;
    }
    {
        std::lock_guard lock(member_mutex);
        if (members.size() >= room_information.member_slots) {
            SendRoomIsFull(event->peer);
            return;
        }
    }
    Packet packet;
    packet.Append(event->packet->data, event->packet->dataLength);
    packet.IgnoreBytes(sizeof(u8)); // Ignore the message type
    std::string nickname;
    packet.Read(nickname);
    // The authenticated Join fields of a code room: the wire bytes after the type and before the password
    // (nickname length u32 and bytes, preferred IPv4, version u32), measured before any renaming.
    const std::size_t join_fields_size = sizeof(u32) + nickname.size() + sizeof(IPv4Address) + sizeof(u32);

    IPv4Address preferred_fake_ip;
    packet.Read(preferred_fake_ip);

    u32 client_version;
    packet.Read(client_version);

    std::string pass;
    packet.Read(pass);

    std::string token;
    packet.Read(token);

    std::optional<CodeRoomProof> proof;
    std::size_t report_size = 0;
    if (code != nullptr) {
        proof = ParseCodeRoomProof(pass);
        const auto base_size = sizeof(u8) + join_fields_size + 2 * sizeof(u32) + CodeRoomProofSize * 2;
        if (event->packet->dataLength == base_size + CodeRoomLocalReportSize) {
            report_size = CodeRoomLocalReportSize;
        }
        if (!packet || !proof || join_fields_size + report_size > CodeRoomMaxJoinFields ||
            !token.empty() || event->channelID != 0 || event->packet->dataLength != base_size + report_size) {
            SendWrongPassword(event->peer);
            return;
        }
    } else if (pass != password) {
        SendWrongPassword(event->peer);
        return;
    }

    if (!allowed_peers.empty()) {
        // A direct room: two verified seats, admitted even when both use the same nickname.
        auto assigned = AssignDirectNickname(nickname, event->peer);
        if (!assigned) {
            SendNameCollision(event->peer);
            return;
        }
        nickname = std::move(*assigned);
    } else if (!IsValidNickname(nickname)) {
        SendNameCollision(event->peer);
        return;
    }

    const auto joining_tuple = code != nullptr ? TupleOf(event->peer->address) : CodeRoomTuple{};
    // Ruling 748 (b): an address a member just released goes to nobody else before the round-robin passed it (late
    // traffic for the old member must never reach a newcomer); such a request gets the next pool address. The member
    // the address is reserved for (a returning one) still gets it.
    if (preferred_fake_ip != NoPreferredIP && code_gate && ReleasedUnpassed(preferred_fake_ip) &&
        !(code_gate->AddressReserved(preferred_fake_ip, CodeRoomTuple{}) &&
          !code_gate->AddressReserved(preferred_fake_ip, joining_tuple))) {
        LOG_INFO(Network, "Code room: a just released address was asked for; the next pool address is granted");
        preferred_fake_ip = NoPreferredIP;
    }
    if (preferred_fake_ip != NoPreferredIP) {
        // Verify if the preferred fake ip is available
        if (!IsValidFakeIPAddress(preferred_fake_ip, joining_tuple)) {
            SendIPCollision(event->peer);
            return;
        }
    } else {
        // Assign a fake ip address of this client automatically
        preferred_fake_ip = GenerateFakeIPAddress();
    }

    if (client_version != network_version) {
        SendVersionMismatch(event->peer);
        return;
    }

    // At this point the client is ready to be added to the room.
    Member member{};
    member.fake_ip = preferred_fake_ip;
    member.nickname = nickname;
    member.peer = event->peer;

    std::string uid;
    {
        std::lock_guard lock(verify_uid_mutex);
        uid = verify_uid;
    }
    std::string ip;
    {
        std::lock_guard lock(ban_list_mutex);

        // Check username ban
        if (!member.nickname.empty() &&
            std::find(username_ban_list.begin(), username_ban_list.end(),
                      member.nickname) != username_ban_list.end()) {

            SendUserBanned(event->peer);
            return;
        }

        // Check IP ban
        std::array<char, 256> ip_raw{};
        enet_address_get_host_ip(&event->peer->address, ip_raw.data(), sizeof(ip_raw) - 1);
        ip = ip_raw.data();

        if (std::find(ip_ban_list.begin(), ip_ban_list.end(), ip) != ip_ban_list.end()) {
            SendUserBanned(event->peer);
            return;
        }
    }

    // Code rooms: every other check passed, so the proof is verified (and spent) only now.
    if (code != nullptr) {
        const std::span<const u8> fields{event->packet->data + sizeof(u8), join_fields_size};
        const auto tuple = TupleOf(event->peer->address);
        std::optional<std::uint64_t> seat;
        if (report_size == 0) {
            seat = code_gate->VerifyJoin(tuple, code->challenge, fields, *proof);
        } else {
            std::array<u8, CodeRoomMaxJoinFields> signed_fields;
            std::ranges::copy(fields, signed_fields.begin());
            std::copy_n(event->packet->data + event->packet->dataLength - report_size, report_size,
                        signed_fields.begin() + join_fields_size);
            seat = code_gate->VerifyJoinWithReport(tuple, code->challenge,
                                                   {signed_fields.data(), join_fields_size + report_size},
                                                   *proof, report_size);
        }
        if (!seat || *seat == 0) {
            SendWrongPassword(event->peer);
            return;
        }
        code->seat = *seat;
        code->join.assign(event->packet->data, event->packet->data + event->packet->dataLength);
    }

    const std::string joined_nickname = member.nickname;
    if (code_gate && code == nullptr && !code_creator) {
        // The creator, by the in-process password: bind its exact tuple for the room's life.
        code_creator = event->peer->address;
        creator_connect_id = event->peer->connectID;
        code_gate->CreatorBound(TupleOf(event->peer->address));
    }
    if (code == nullptr) {
        // Notify everyone that the user has joined.
        SendStatusMessage(IdMemberJoin, joined_nickname, "", ip);
    }

    bool second_member;
    {
        std::lock_guard lock(member_mutex);
        members.push_back(std::move(member));
        second_member = members.size() == 2;
    }
    if (code != nullptr) {
        // A code-room member counts only once its seat is committed; nobody has been told about it yet.
        if (!code_gate->Commit(code->seat)) {
            {
                std::lock_guard lock(member_mutex);
                std::erase_if(members, [peer = event->peer](const Member& m) { return m.peer == peer; });
            }
            CloseCodeConnection(event->peer);
            SendWrongPassword(event->peer);
            return;
        }
        SendStatusMessage(IdMemberJoin, joined_nickname, "", ip);
    }
    if (second_member && server->intercept) {
        RawInterceptRegistry::Admitted(server);
    }

    // Notify everyone that the room information has changed.
    BroadcastRoomInformation();
    if (HasModPermission(event->peer)) {
        SendJoinSuccessAsMod(event->peer, preferred_fake_ip);
    } else {
        SendJoinSuccess(event->peer, preferred_fake_ip);
    }
    if (code != nullptr) {
        code_gate->Joined(code->seat);
    }
}

void Room::RoomImpl::HandleModKickPacket(const ENetEvent* event) {
    if (!HasModPermission(event->peer)) {
        SendModPermissionDenied(event->peer);
        return;
    }

    Packet packet;
    packet.Append(event->packet->data, event->packet->dataLength);
    packet.IgnoreBytes(sizeof(u8)); // Ignore the message type

    std::string nickname;
    packet.Read(nickname);

    std::string ip;
    ENetPeer* removed = nullptr;
    {
        std::lock_guard lock(member_mutex);
        const auto target_member =
            std::find_if(members.begin(), members.end(),
                         [&nickname](const auto& member) { return member.nickname == nickname; });
        if (target_member == members.end()) {
            SendModNoSuchUser(event->peer);
            return;
        }

        // Notify the kicked member
        SendUserKicked(target_member->peer);

        std::array<char, 256> ip_raw{};
        enet_address_get_host_ip(&target_member->peer->address, ip_raw.data(), sizeof(ip_raw) - 1);
        ip = ip_raw.data();

        removed = target_member->peer;
        ReleaseAddress(target_member->fake_ip);
        members.erase(target_member);
    }
    enet_peer_disconnect(removed, 0);
    if (code_gate) {
        // Release synchronously reads the surviving members to publish their roster.
        CloseCodeConnection(removed);
    }

    // Announce the change to all clients.
    SendStatusMessage(IdMemberKicked, nickname, "", ip);
    BroadcastRoomInformation();
}

void Room::RoomImpl::HandleModBanPacket(const ENetEvent* event) {
    if (!HasModPermission(event->peer)) {
        SendModPermissionDenied(event->peer);
        return;
    }

    Packet packet;
    packet.Append(event->packet->data, event->packet->dataLength);
    packet.IgnoreBytes(sizeof(u8)); // Ignore the message type

    std::string nickname;
    packet.Read(nickname);

    std::string ip;
    ENetPeer* removed = nullptr;
    {
        std::lock_guard lock(member_mutex);
        const auto target_member =
            std::find_if(members.begin(), members.end(),
                         [&nickname](const auto& member) { return member.nickname == nickname; });
        if (target_member == members.end()) {
            SendModNoSuchUser(event->peer);
            return;
        }

        // Notify the banned member
        SendUserBanned(target_member->peer);

        nickname = target_member->nickname;

        std::array<char, 256> ip_raw{};
        enet_address_get_host_ip(&target_member->peer->address, ip_raw.data(), sizeof(ip_raw) - 1);
        ip = ip_raw.data();

        removed = target_member->peer;
        ReleaseAddress(target_member->fake_ip);
        members.erase(target_member);
    }
    enet_peer_disconnect(removed, 0);
    if (code_gate) {
        // Release synchronously reads the surviving members to publish their roster.
        CloseCodeConnection(removed);
    }

    {
        std::lock_guard lock(ban_list_mutex);

        if (!nickname.empty()) {
            if (std::find(username_ban_list.begin(), username_ban_list.end(), nickname) ==
                username_ban_list.end()) {
                username_ban_list.emplace_back(nickname);
            }
        }

        // Ban the member's IP as well
        if (std::find(ip_ban_list.begin(), ip_ban_list.end(), ip) == ip_ban_list.end()) {
            ip_ban_list.emplace_back(ip);
        }
    }

    // Announce the change to all clients.
    SendStatusMessage(IdMemberBanned, nickname, "", ip);
    BroadcastRoomInformation();
}

void Room::RoomImpl::HandleModUnbanPacket(const ENetEvent* event) {
    if (!HasModPermission(event->peer)) {
        SendModPermissionDenied(event->peer);
        return;
    }

    Packet packet;
    packet.Append(event->packet->data, event->packet->dataLength);
    packet.IgnoreBytes(sizeof(u8)); // Ignore the message type

    std::string address;
    packet.Read(address);

    bool unbanned = false;
    {
        std::lock_guard lock(ban_list_mutex);

        auto it = std::find(username_ban_list.begin(), username_ban_list.end(), address);
        if (it != username_ban_list.end()) {
            unbanned = true;
            username_ban_list.erase(it);
        }

        it = std::find(ip_ban_list.begin(), ip_ban_list.end(), address);
        if (it != ip_ban_list.end()) {
            unbanned = true;
            ip_ban_list.erase(it);
        }
    }

    if (unbanned) {
        SendStatusMessage(IdAddressUnbanned, address, "", "");
    } else {
        SendModNoSuchUser(event->peer);
    }
}

void Room::RoomImpl::HandleModGetBanListPacket(const ENetEvent* event) {
    if (!HasModPermission(event->peer)) {
        SendModPermissionDenied(event->peer);
        return;
    }

    SendModBanListResponse(event->peer);
}

namespace {
constexpr std::size_t MaxNicknameLength = 20;

bool IsWellFormedNickname(const std::string& nickname) {
    const std::regex nickname_regex("^[ a-zA-Z0-9._-]{4,20}$");
    return std::regex_match(nickname, nickname_regex);
}
} // namespace

bool Room::RoomImpl::IsValidNickname(const std::string& nickname) const {
    // A nickname is valid if it matches the regex and is not already taken by anybody else in the
    // room.
    if (!IsWellFormedNickname(nickname))
        return false;

    std::lock_guard lock(member_mutex);
    return std::all_of(members.begin(), members.end(),
                       [&nickname](const auto& member) { return member.nickname != nickname; });
}

std::optional<std::string> Room::RoomImpl::AssignDirectNickname(const std::string& requested,
                                                                const ENetPeer* peer) const {
    if (!IsWellFormedNickname(requested)) {
        return std::nullopt;
    }
    // In a code room every member but the loopback creator is remote; in a two-seat direct room only the
    // verified peer is.
    const bool remote = code_gate ? HasCodeConnection(peer) : IsVerifiedRemote(peer->address);
    std::lock_guard lock(member_mutex);
    if (std::any_of(members.begin(), members.end(),
                    [peer](const auto& member) { return member.peer == peer; })) {
        return std::nullopt;
    }
    const auto taken = [&](const std::string& name) {
        if (remote && name == room_information.host_username) {
            return true;
        }
        return std::any_of(members.begin(), members.end(),
                           [&name](const auto& member) { return member.nickname == name; });
    };
    if (!taken(requested)) {
        return requested;
    }
    // The suffix keeps the name inside the nickname pattern: a well-formed base of 4-20 characters,
    // cut so that base and suffix fit in 20.
    for (int n = 2; n < 100; ++n) {
        const auto suffix = "-" + std::to_string(n);
        auto candidate = requested.substr(0, MaxNicknameLength - suffix.size()) + suffix;
        if (!taken(candidate)) {
            return candidate;
        }
    }
    return std::nullopt;
}

bool Room::RoomImpl::IsValidFakeIPAddress(const IPv4Address& address, const CodeRoomTuple& joining) const {
    // An IP address is valid if it is not already taken by anybody else in the room, nor held for another member
    // of a handed-over room that has not come back yet (code rooms; the gate is called on this service thread).
    if (code_gate && ((joining.port != 0 && code_gate->RestoredCreatorAddress() == address) ||
                      code_gate->AddressReserved(address, joining))) {
        return false;
    }
    std::lock_guard lock(member_mutex);
    return std::all_of(members.begin(), members.end(),
                       [&address](const auto& member) { return member.fake_ip != address; });
}

bool Room::RoomImpl::HasModPermission(const ENetPeer* client) const {
    std::lock_guard lock(member_mutex);
    const auto sending_member =
        std::find_if(members.begin(), members.end(),
                     [client](const auto& member) { return member.peer == client; });
    if (sending_member == members.end()) {
        return false;
    }

    if (!room_information.host_username.empty() &&
        sending_member->nickname == room_information.host_username) { // Room host

        return true;
    }
    return false;
}

void Room::RoomImpl::SendNameCollision(ENetPeer* client) {
    Packet packet;
    packet.Write(static_cast<u8>(IdNameCollision));

    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    if (!enet_packet) {
        return;
    }
    if (enet_peer_send(client, RoomChannel, enet_packet) != 0) {
        enet_packet_destroy(enet_packet);
        return;
    }
    enet_host_flush(server);
}

void Room::RoomImpl::SendIPCollision(ENetPeer* client) {
    Packet packet;
    packet.Write(static_cast<u8>(IdIpCollision));

    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(client, 0, enet_packet);
    enet_host_flush(server);
}

void Room::RoomImpl::SendWrongPassword(ENetPeer* client) {
    Packet packet;
    packet.Write(static_cast<u8>(IdWrongPassword));

    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(client, 0, enet_packet);
    enet_host_flush(server);
}

void Room::RoomImpl::SendRoomIsFull(ENetPeer* client) {
    Packet packet;
    packet.Write(static_cast<u8>(IdRoomIsFull));

    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(client, 0, enet_packet);
    enet_host_flush(server);
}

void Room::RoomImpl::SendVersionMismatch(ENetPeer* client) {
    Packet packet;
    packet.Write(static_cast<u8>(IdVersionMismatch));
    packet.Write(network_version);

    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    if (!enet_packet) {
        return;
    }
    if (enet_peer_send(client, RoomChannel, enet_packet) != 0) {
        enet_packet_destroy(enet_packet);
        return;
    }
    enet_host_flush(server);
}

void Room::RoomImpl::SendJoinSuccess(ENetPeer* client, IPv4Address fake_ip) {
    Packet packet;
    packet.Write(static_cast<u8>(IdJoinSuccess));
    packet.Write(fake_ip);
    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(client, 0, enet_packet);
    enet_host_flush(server);
}

void Room::RoomImpl::SendJoinSuccessAsMod(ENetPeer* client, IPv4Address fake_ip) {
    Packet packet;
    packet.Write(static_cast<u8>(IdJoinSuccessAsMod));
    packet.Write(fake_ip);
    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(client, 0, enet_packet);
    enet_host_flush(server);
}

void Room::RoomImpl::SendUserKicked(ENetPeer* client) {
    Packet packet;
    packet.Write(static_cast<u8>(IdHostKicked));

    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(client, 0, enet_packet);
    enet_host_flush(server);
}

void Room::RoomImpl::SendUserBanned(ENetPeer* client) {
    Packet packet;
    packet.Write(static_cast<u8>(IdHostBanned));

    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(client, 0, enet_packet);
    enet_host_flush(server);
}

void Room::RoomImpl::SendModPermissionDenied(ENetPeer* client) {
    Packet packet;
    packet.Write(static_cast<u8>(IdModPermissionDenied));

    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(client, 0, enet_packet);
    enet_host_flush(server);
}

void Room::RoomImpl::SendModNoSuchUser(ENetPeer* client) {
    Packet packet;
    packet.Write(static_cast<u8>(IdModNoSuchUser));

    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(client, 0, enet_packet);
    enet_host_flush(server);
}

void Room::RoomImpl::SendModBanListResponse(ENetPeer* client) {
    Packet packet;
    packet.Write(static_cast<u8>(IdModBanListResponse));
    {
        std::lock_guard lock(ban_list_mutex);
        packet.Write(username_ban_list);
        packet.Write(ip_ban_list);
    }

    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    enet_peer_send(client, 0, enet_packet);
    enet_host_flush(server);
}

namespace {
/// A room by code: how long its host stays for members that have not acknowledged the room-closed notice.
constexpr auto CloseNoticeWait = std::chrono::milliseconds(1000);

void ENET_CALLBACK CloseNoticeDone(ENetPacket* packet) {
    *static_cast<bool*>(packet->userData) = true;
}
} // namespace

void Room::RoomImpl::SendCloseMessage() {
    Packet packet;
    packet.Write(static_cast<u8>(IdCloseRoom));
    if (code_gate) {
        // 0.3.4: sent once and never again, a lost notice, or an earlier packet lost before it, left the member in the
        // dead room until its own timeout. ENet frees the packet once every member acknowledged it or is gone.
        ENetPacket* notice = enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
        if (notice == nullptr) {
            return;
        }
        bool done = false;
        notice->userData = &done;
        notice->freeCallback = &CloseNoticeDone;
        {
            std::lock_guard lock(member_mutex);
            for (auto& member : members) {
                enet_peer_send(member.peer, 0, notice);
            }
        }
        if (notice->referenceCount == 0) {
            enet_packet_destroy(notice); // nobody to tell
            return;
        }
        const auto until = std::chrono::steady_clock::now() + CloseNoticeWait;
        while (!done && std::chrono::steady_clock::now() < until) {
            ENetEvent event{};
            if (enet_host_service(server, &event, 10) > 0 && event.type == ENET_EVENT_TYPE_RECEIVE) {
                enet_packet_destroy(event.packet); // the room is closed: nothing is handled any more
            }
        }
        if (!done) {
            notice->freeCallback = nullptr; // freed with the host, after this call
        }
        return;
    }
    std::lock_guard lock(member_mutex);
    if (!members.empty()) {
        ENetPacket* enet_packet =
            enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
        for (auto& member : members) {
            enet_peer_send(member.peer, 0, enet_packet);
        }
    }
    enet_host_flush(server);
    for (auto& member : members) {
        enet_peer_disconnect(member.peer, 0);
    }
}

void Room::RoomImpl::SendStatusMessage(StatusMessageTypes type, const std::string& nickname,
                                       const std::string& username, const std::string& ip) {
    Packet packet;
    packet.Write(static_cast<u8>(IdStatusMessage));
    packet.Write(static_cast<u8>(type));
    packet.Write(nickname);
    packet.Write(username);
    std::lock_guard lock(member_mutex);
    if (!members.empty()) {
        ENetPacket* enet_packet =
            enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
        for (auto& member : members) {
            enet_peer_send(member.peer, 0, enet_packet);
        }
    }
    enet_host_flush(server);

    if (code_gate) {
        return; // no identifying status logs for code-room connections
    }
    const std::string display_name =
        username.empty() ? nickname : std::format("{} ({})", nickname, username);

    switch (type) {
    case IdMemberJoin:
        LOG_INFO(Network, "[{}] {} has joined.", ip, display_name);
        break;
    case IdMemberLeave:
        LOG_INFO(Network, "[{}] {} has left.", ip, display_name);
        break;
    case IdMemberKicked:
        LOG_INFO(Network, "[{}] {} has been kicked.", ip, display_name);
        break;
    case IdMemberBanned:
        LOG_INFO(Network, "[{}] {} has been banned.", ip, display_name);
        break;
    case IdAddressUnbanned:
        LOG_INFO(Network, "{} has been unbanned.", display_name);
        break;
    }
}

void Room::RoomImpl::BroadcastRoomInformation() {
    Packet packet;
    packet.Write(static_cast<u8>(IdRoomInformation));
    packet.Write(room_information.name);
    packet.Write(room_information.description);
    packet.Write(room_information.member_slots);
    packet.Write(room_information.port);
    packet.Write(room_information.preferred_game.name);
    packet.Write(room_information.host_username);

    packet.Write(static_cast<u32>(members.size()));
    {
        std::lock_guard lock(member_mutex);
        for (const auto& member : members) {
            packet.Write(member.nickname);
            packet.Write(member.fake_ip);
            packet.Write(member.game_info.name);
            packet.Write(member.game_info.id);
            packet.Write(member.game_info.version);
            packet.Write("");
            packet.Write("");
            packet.Write("");
        }
    }

    ENetPacket* enet_packet =
        enet_packet_create(packet.GetData(), packet.GetDataSize(), ENET_PACKET_FLAG_RELIABLE);
    if (!enet_packet) {
        return;
    }
    if (code_gate) {
        // A connected peer can be an old vote carrier or a pending admission.
        // Only current members may see the room roster.
        std::lock_guard lock(member_mutex);
        for (const auto& member : members) {
            enet_peer_send(member.peer, 0, enet_packet);
        }
        if (enet_packet->referenceCount == 0) {
            enet_packet_destroy(enet_packet);
        }
    } else {
        enet_host_broadcast(server, 0, enet_packet);
    }
    enet_host_flush(server);
}

std::optional<IPv4Address> NextPoolAddress(const IPv4Address& cursor,
                                           const std::function<bool(const IPv4Address&)>& taken) {
    // Hosts 1-254 of cursor's /24, starting after cursor's host (host 0 or 255 start at host 1).
    const unsigned start = cursor[3] >= 1 && cursor[3] <= 254 ? cursor[3] : 0;
    for (unsigned step = 1; step <= 254; ++step) {
        const auto host = static_cast<u8>((start + step - 1) % 254 + 1);
        const IPv4Address addr{cursor[0], cursor[1], cursor[2], host};
        if (!taken(addr)) {
            return addr;
        }
    }
    return std::nullopt;
}

IPv4Address Room::RoomImpl::GenerateFakeIPAddress() {
    // An IP address is valid if it is not already taken by anybody else in the room, nor the successor's own address,
    // nor held for a staying guest of a handed-over room that has not come back yet.
    const auto kept = code_gate ? code_gate->RestoredCreatorAddress() : std::nullopt;
    std::lock_guard lock(member_mutex);
    const auto taken = [&](const IPv4Address& addr) {
        return (kept && addr == *kept) || (code_gate && code_gate->AddressReserved(addr, CodeRoomTuple{})) ||
               std::any_of(members.begin(), members.end(), [&addr](const auto& m) { return m.fake_ip == addr; });
    };
    // Round-robin in the room's /24 (Ruling 721): continue after the last address the pool handed out; a restored
    // room continues after the successor's own address (in the predecessor's range, also after an SSC handover).
    if (!pool_cursor) {
        pool_cursor = kept ? *kept : IPv4Address{192, 168, 1, 0};
    }
    if (const auto next = NextPoolAddress(*pool_cursor, taken)) {
        // Ruling 748 (b): released addresses the cursor walked over (up to and including this one) are passed.
        const auto from = *pool_cursor;
        const unsigned start = from[3] >= 1 && from[3] <= 254 ? from[3] : 0;
        const unsigned end = (*next)[3];
        std::erase_if(released_addresses, [&](const IPv4Address& addr) {
            if (addr[0] != from[0] || addr[1] != from[1] || addr[2] != from[2]) {
                return false;
            }
            const unsigned host = addr[3];
            return start < end ? (host > start && host <= end) : (host > start || host <= end);
        });
        pool_cursor = *next;
        return *next;
    }
    // The room's /24 is full (not reachable at hub capacity): the first free address of the other ranges.
    for (u8 i = 0x01; i < 0xFF; ++i)
        for (u8 j = 0x01; j < 0xFF; ++j) {
            IPv4Address addr{192, 168, i, j};
            if (!taken(addr))
                return addr;
        }
    LOG_ERROR(Network, "All addresses are taken");
    return IPv4Address{192, 168, 0, 0};
}

const Room::RoomImpl::CodeConnection* Room::RoomImpl::SeatConnection(u64 seat) const {
    if (seat == 0) {
        return nullptr;
    }
    const auto it = std::find_if(code_connections.begin(), code_connections.end(),
                                 [seat](const CodeConnection& c) { return c.seat == seat && c.connect_id == c.peer->connectID; });
    return it == code_connections.end() || !IsMember(it->peer) ? nullptr : &*it;
}

std::uint32_t Room::RoomImpl::SeatRoundTrip(u64 seat) {
    const auto* connection = SeatConnection(seat);
    return connection == nullptr ? 0 : connection->peer->roundTripTime;
}

bool Room::RoomImpl::SendCarried(u64 seat, const std::array<u8, 16>& from_word, std::span<const u8> frame) {
    const auto* destination = SeatConnection(seat);
    if (destination == nullptr || frame.empty() || frame.size() > CodeRoomRelayMax) {
        return false;
    }
    std::vector<u8> bytes;
    bytes.reserve(1 + from_word.size() + frame.size());
    bytes.push_back(static_cast<u8>(IdCodeRoomRelay));
    bytes.insert(bytes.end(), from_word.begin(), from_word.end());
    bytes.insert(bytes.end(), frame.begin(), frame.end());
    ENetPacket* packet = enet_packet_create(bytes.data(), bytes.size(), ENET_PACKET_FLAG_RELIABLE);
    if (packet == nullptr) {
        return false;
    }
    if (enet_peer_send(destination->peer, 0, packet) != 0) {
        enet_packet_destroy(packet);
        return false;
    }
    return true;
}

std::optional<CodeRoomLink::SeatLinkReading> Room::RoomImpl::SeatLink(u64 seat) {
    const auto* connection = SeatConnection(seat);
    if (connection == nullptr || connection->peer == nullptr || connection->peer->roundTripTime == 0) {
        return std::nullopt;
    }
    SeatLinkReading reading;
    reading.rtt_ms = connection->peer->roundTripTime;
    reading.rtt_variance_ms = connection->peer->roundTripTimeVariance;
    reading.loss_basis_points = SeatLossBasisPoints(connection->peer->packetLoss, ENET_PEER_PACKET_LOSS_SCALE);
    return reading;
}

bool Room::RoomImpl::SendControl(u64 seat, std::span<const u8> frame) {
    const auto* connection = SeatConnection(seat);
    if (connection == nullptr) {
        connection = CarrierConnection(seat); // a departed member's old control, for its departure vote only
    }
    if (connection == nullptr || frame.empty() || frame.size() > CodeRoomRelayMax) {
        return false;
    }
    std::vector<u8> bytes;
    bytes.reserve(1 + frame.size());
    bytes.push_back(static_cast<u8>(IdCodeRoomControl));
    bytes.insert(bytes.end(), frame.begin(), frame.end());
    // Migration control between admitted members has its own channel (R732); a connection that settled on one
    // channel cannot take it, and the caller retires that member.
    if (connection->peer->channelCount <= ControlChannel) {
        return false;
    }
    ENetPacket* packet = enet_packet_create(bytes.data(), bytes.size(), ENET_PACKET_FLAG_RELIABLE);
    if (packet == nullptr) {
        return false;
    }
    if (enet_peer_send(connection->peer, ControlChannel, packet) != 0) {
        enet_packet_destroy(packet);
        return false;
    }
    return true;
}

std::optional<std::array<u8, 4>> Room::RoomImpl::MemberAddress(const ENetPeer* peer) const {
    std::shared_lock lock(member_mutex);
    const auto it = std::find_if(members.begin(), members.end(), [peer](const Member& m) { return m.peer == peer; });
    if (it == members.end()) {
        return std::nullopt;
    }
    return std::array<u8, 4>{it->fake_ip[0], it->fake_ip[1], it->fake_ip[2], it->fake_ip[3]};
}

std::optional<std::array<u8, 4>> Room::RoomImpl::SeatAddress(u64 seat) {
    const auto* connection = SeatConnection(seat);
    return connection == nullptr ? std::nullopt : MemberAddress(connection->peer);
}

void Room::RoomImpl::Retire(u64 seat) {
    if (const auto* connection = SeatConnection(seat)) {
        enet_peer_disconnect(connection->peer, 0);
    }
}

void Room::RoomImpl::ResendNow(u64 seat) {
    if (const auto* connection = SeatConnection(seat)) {
        enet_peer_resend_now(connection->peer); // .patch/enet 0004
    }
}

std::optional<std::array<u8, 4>> Room::RoomImpl::CreatorAddress() {
    if (!code_creator) {
        return std::nullopt;
    }
    // The creator joins by password over loopback and holds no code connection: its member is the one whose
    // transport tuple is the bound creator tuple.
    std::shared_lock lock(member_mutex);
    const auto it = std::find_if(members.begin(), members.end(), [this](const Member& m) {
        return m.peer != nullptr && m.peer->state == ENET_PEER_STATE_CONNECTED &&
               m.peer->connectID == creator_connect_id && m.peer->address.host == code_creator->host &&
               m.peer->address.port == code_creator->port;
    });
    if (it == members.end()) {
        return std::nullopt;
    }
    return std::array<u8, 4>{it->fake_ip[0], it->fake_ip[1], it->fake_ip[2], it->fake_ip[3]};
}

std::optional<CodeRoomTuple> Room::RoomImpl::SeatTuple(u64 seat) {
    const auto* connection = SeatConnection(seat);
    if (connection == nullptr) {
        return std::nullopt;
    }
    return TupleOf(connection->peer->address);
}

void Room::RoomImpl::HandleCodeRoomRelay(const ENetEvent* event) {
    constexpr std::size_t header = 1 + 16;
    const auto size = event->packet->dataLength;
    const auto* code = code_gate ? FindCodeConnection(event->peer) : nullptr;
    if (code == nullptr || code->seat == 0 || !RelayChannelAllowed(event->channelID) || size <= header ||
        size > header + CodeRoomRelayMax) {
        return; // only a member's well-formed frame; the creator has no pairs
    }
    const u8* data = event->packet->data;
    // R1250 A: a frame for the creator's own pairs (creator links) is the hub's to open, not to forward.
    if (code_gate->RelayToCreator(code->seat, std::span<const u8, 16>{data + 1, 16},
                                  std::span<const u8>{data + header, size - header})) {
        return;
    }
    std::array<u8, 16> from{};
    const auto target = code_gate->RelayTarget(code->seat, std::span<const u8, 16>{data + 1, 16}, from);
    const auto* destination = target ? SeatConnection(*target) : nullptr;
    if (destination == nullptr || destination->peer == event->peer) {
        return;
    }
    if (!code_gate->RelayAdmit(code->seat, *target, from, std::span<const u8>{data + header, size - header})) {
        return; // R1234/R1235: a pair STREAM frame; the hub sent the core's authorized chair copy itself, or none
    }
    std::vector<u8> bytes(data, data + size);
    std::copy(from.begin(), from.end(), bytes.begin() + 1); // the hub's word for the sender, never the sender's
    ENetPacket* packet = enet_packet_create(bytes.data(), bytes.size(), ENET_PACKET_FLAG_RELIABLE);
    if (packet != nullptr && enet_peer_send(destination->peer, 0, packet) == 0) {
        code_gate->RelayCarried(code->seat, *target, std::span<const u8>{data + header, size - header});
        return;
    }
    if (packet != nullptr) {
        enet_packet_destroy(packet);
    }
    // A frame the destination never gets would stall that pair for good: end the destination instead.
    LOG_WARNING(Network, "Code room: a relayed frame could not be queued; disconnecting its destination");
    const u64 seat = *target;
    ENetPeer* peer = destination->peer;
    code_gate->RelayFailed(seat);
    enet_peer_disconnect(peer, 0);
}

void Room::RoomImpl::HandleCodeRoomControl(const ENetEvent* event) {
    const auto size = event->packet->dataLength;
    const auto* code = code_gate ? FindCodeConnection(event->peer) : nullptr;
    if (code == nullptr || size <= 1 || size > 1 + CodeRoomRelayMax) {
        return; // the creator has no seat control
    }
    // A returning member's note comes before its Join on channel 0; a seated member's control on channel 1.
    if (RoomControlVerdict(event->channelID, code->seat != 0) != ControlVerdict::Deliver) {
        control_wrong_channel.fetch_add(1);
        return;
    }
    const std::span<const u8> frame{event->packet->data + 1, size - 1};
    if (code->carrier_until) {
        // A departed member's old control: the gate takes only its departure vote from it.
        if (code->connect_id == event->peer->connectID &&
            std::chrono::steady_clock::now() < *code->carrier_until) {
            code_gate->ControlFrom(code->seat, frame);
        }
        return;
    }
    if (code->seat == 0) {
        // Before its Join: only a connection still gated by its tuple (a returning member reporting itself).
        if (!IsMember(event->peer) && code->connect_id == event->peer->connectID) {
            code_gate->ControlBefore(TupleOf(event->peer->address), code->challenge, frame);
        }
        return;
    }
    // A committed member's frame on its own live seat.
    if (SeatConnection(code->seat) != code) {
        return;
    }
    if (std::ranges::equal(frame, CodeRoomLeaveNotice)) {
        HandleLeaveNotice(event->peer, *FindCodeConnection(event->peer));
        return;
    }
    code_gate->ControlFrom(code->seat, frame);
}

void Room::RoomImpl::HandleLeaveNotice(ENetPeer* peer, CodeConnection& code) {
    if (!code_gate->Departing(code.seat)) {
        enet_peer_disconnect(peer, 0); // an ordinary departure: Release follows its disconnect
        return;
    }
    // The gate freed the seat: the member is gone for everyone now. Its connection stays only as the carrier of its
    // departure vote, at most DepartureCarrierMs; the member itself closes it once the vote is delivered.
    code.carrier_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(DepartureCarrierMs);
    std::string nickname, ip;
    RemoveMember(peer, nickname, ip);
    if (!nickname.empty()) {
        SendStatusMessage(IdMemberLeave, nickname, "", ip);
    }
    BroadcastRoomInformation();
}

void Room::RoomImpl::RemoveMember(const ENetPeer* peer, std::string& nickname, std::string& ip) {
    std::lock_guard lock(member_mutex);
    const auto member = std::find_if(members.begin(), members.end(),
                                     [peer](const Member& member_entry) { return member_entry.peer == peer; });
    if (member == members.end()) {
        return;
    }
    nickname = member->nickname;
    std::array<char, 256> ip_raw{};
    enet_address_get_host_ip(&member->peer->address, ip_raw.data(), sizeof(ip_raw) - 1);
    ip = ip_raw.data();
    ReleaseAddress(member->fake_ip);
    members.erase(member);
}

void Room::RoomImpl::HandleProxyPacket(const ENetEvent* event) {
    // Packet::Read(array) copies its element even on a short read. Check the whole
    // routing header before inspecting either address or the broadcast flag.
    constexpr std::size_t routing_header = 2 * (sizeof(u8) + sizeof(IPv4Address) + sizeof(u16)) + 3 * sizeof(u8);
    if (event->packet->dataLength < routing_header + sizeof(u32)) {
        return;
    }
    Packet in_packet;
    in_packet.Append(event->packet->data, event->packet->dataLength);
    in_packet.IgnoreBytes(sizeof(u8)); // Message type

    in_packet.IgnoreBytes(sizeof(u8)); // Domain
    IPv4Address local_ip;
    in_packet.Read(local_ip);           // IP
    in_packet.IgnoreBytes(sizeof(u16)); // Port
    if (!SourceIsSender(event->peer, local_ip)) {
        return;
    }

    in_packet.IgnoreBytes(sizeof(u8)); // Domain
    IPv4Address remote_ip;
    in_packet.Read(remote_ip);          // IP
    in_packet.IgnoreBytes(sizeof(u16)); // Port

    in_packet.IgnoreBytes(sizeof(u8)); // Protocol

    bool broadcast;
    in_packet.Read(broadcast); // Broadcast

    u32 payload_size{};
    if (!in_packet.Read(payload_size) || payload_size != event->packet->dataLength - routing_header - sizeof(u32)) {
        return;
    }

    Packet out_packet;
    out_packet.Append(event->packet->data, event->packet->dataLength);
    ENetPacket* enet_packet = enet_packet_create(out_packet.GetData(), out_packet.GetDataSize(),
                                                 ENET_PACKET_FLAG_RELIABLE);

    const auto& destination_address = remote_ip;
    // R25 (Ruling 1333): a copy for a member whose room connection runs in a carrier's tunnel goes to ENet only while
    // that tunnel's window has game room left; otherwise that member's copy is dropped, so the room's control to it
    // keeps its room. Every other member's copy is never looked at.
    const auto admitted = [this, size = event->packet->dataLength](const ENetPeer* peer) {
        return !code_gate || code_gate->AdmitGameCopy(TupleOf(peer->address), size);
    };
    if (broadcast) { // Send the data to everyone except the sender
        std::lock_guard lock(member_mutex);
        bool sent_packet = false;
        for (const auto& member : members) {
            if (member.peer != event->peer && admitted(member.peer)) {
                sent_packet = true;
                enet_peer_send(member.peer, 0, enet_packet);
            }
        }

        if (!sent_packet) {
            enet_packet_destroy(enet_packet);
        }
    } else { // Send the data only to the destination client
        std::lock_guard lock(member_mutex);
        auto member = std::find_if(members.begin(), members.end(),
                                   [destination_address](const Member& member_entry) -> bool {
                                       return member_entry.fake_ip == destination_address;
                                   });
        if (member != members.end() && !admitted(member->peer)) {
            enet_packet_destroy(enet_packet);
        } else if (member != members.end()) {
            enet_peer_send(member->peer, 0, enet_packet);
        } else {
            if (!code_gate) {
                LOG_ERROR(Network,
                          "Attempting to send to unknown IP address: "
                          "{}.{}.{}.{}",
                          destination_address[0], destination_address[1], destination_address[2],
                          destination_address[3]);
            }
            enet_packet_destroy(enet_packet);
        }
    }
    enet_host_flush(server);
}

void Room::RoomImpl::ForwardCreatorGoodbye() {
    const ENetPeer* creator = nullptr;
    if (code_creator) {
        std::shared_lock lock(member_mutex);
        const auto it = std::find_if(members.begin(), members.end(), [this](const Member& m) {
            return m.peer != nullptr && m.peer->state == ENET_PEER_STATE_CONNECTED &&
                   m.peer->connectID == creator_connect_id && m.peer->address.host == code_creator->host &&
                   m.peer->address.port == code_creator->port;
        });
        if (it != members.end()) {
            creator = it->peer;
        }
    }
    if (creator == nullptr) {
        return;
    }
    // The creator's LDN layer is in this process: its packets take the route they would from its member
    // (RoomMember::SendLdnPacket's wire form), with the same sender check, queued before what this pass sends next.
    (void)RunLdnGoodbyes([this, creator](const LDNPacket& goodbye) {
        Packet message;
        message.Write(static_cast<u8>(IdLdnPacket));
        message.Write(static_cast<u8>(goodbye.type));
        message.Write(goodbye.local_ip);
        message.Write(goodbye.remote_ip);
        message.Write(goodbye.broadcast);
        message.Write(goodbye.data);
        ForwardLdn(creator, static_cast<const u8*>(message.GetData()), message.GetDataSize());
    });
}

void Room::RoomImpl::HandleLdnPacket(const ENetEvent* event) {
    ForwardLdn(event->peer, event->packet->data, event->packet->dataLength);
}

void Room::RoomImpl::ForwardLdn(const ENetPeer* sender, const u8* data, std::size_t size) {
    // Packet::Read(array) copies its element even on a short read. Check the whole
    // routing header before inspecting either address or the broadcast flag.
    constexpr std::size_t routing_header = 2 * sizeof(IPv4Address) + 3 * sizeof(u8);
    if (size < routing_header + sizeof(u32)) {
        return;
    }
    Packet in_packet;
    in_packet.Append(data, size);

    in_packet.IgnoreBytes(sizeof(u8)); // Message type

    in_packet.IgnoreBytes(sizeof(u8)); // LAN packet type
    IPv4Address local_ip;
    in_packet.Read(local_ip); // Local IP
    if (!SourceIsSender(sender, local_ip)) {
        return;
    }

    IPv4Address remote_ip;
    in_packet.Read(remote_ip); // Remote IP

    bool broadcast;
    in_packet.Read(broadcast); // Broadcast

    u32 payload_size{};
    if (!in_packet.Read(payload_size) || payload_size != size - routing_header - sizeof(u32)) {
        return;
    }

    Packet out_packet;
    out_packet.Append(data, size);
    ENetPacket* enet_packet = enet_packet_create(out_packet.GetData(), out_packet.GetDataSize(),
                                                 ENET_PACKET_FLAG_RELIABLE);

    const auto& destination_address = remote_ip;
    if (broadcast) { // Send the data to everyone except the sender
        std::lock_guard lock(member_mutex);
        bool sent_packet = false;
        for (const auto& member : members) {
            if (member.peer != sender) {
                sent_packet = true;
                enet_peer_send(member.peer, 0, enet_packet);
            }
        }

        if (!sent_packet) {
            enet_packet_destroy(enet_packet);
        }
    } else {
        std::lock_guard lock(member_mutex);
        auto member = std::find_if(members.begin(), members.end(),
                                   [destination_address](const Member& member_entry) -> bool {
                                       return member_entry.fake_ip == destination_address;
                                   });
        if (member != members.end()) {
            enet_peer_send(member->peer, 0, enet_packet);
        } else {
            if (!code_gate) {
                LOG_ERROR(Network,
                          "Attempting to send to unknown IP address: "
                          "{}.{}.{}.{}",
                          destination_address[0], destination_address[1], destination_address[2],
                          destination_address[3]);
            }
            enet_packet_destroy(enet_packet);
        }
    }
    enet_host_flush(server);
}

void Room::RoomImpl::HandleChatPacket(const ENetEvent* event) {
    Packet in_packet;
    in_packet.Append(event->packet->data, event->packet->dataLength);

    in_packet.IgnoreBytes(sizeof(u8)); // Ignore the message type
    std::string message;
    in_packet.Read(message);
    auto CompareNetworkAddress = [event](const Member member) -> bool {
        return member.peer == event->peer;
    };

    std::lock_guard lock(member_mutex);
    const auto sending_member = std::find_if(members.begin(), members.end(), CompareNetworkAddress);
    if (sending_member == members.end()) {
        return; // Received a chat message from a unknown sender
    }

    // Limit the size of chat messages to MaxMessageSize
    message.resize((std::min)(static_cast<u32>(message.size()), MaxMessageSize));

    Packet out_packet;
    out_packet.Write(static_cast<u8>(IdChatMessage));
    out_packet.Write(sending_member->nickname);
    out_packet.Write(sending_member->nickname);
    out_packet.Write(message);

    ENetPacket* enet_packet = enet_packet_create(out_packet.GetData(), out_packet.GetDataSize(),
                                                 ENET_PACKET_FLAG_RELIABLE);
    bool sent_packet = false;
    for (const auto& member : members) {
        if (member.peer != event->peer) {
            sent_packet = true;
            enet_peer_send(member.peer, 0, enet_packet);
        }
    }

    if (!sent_packet) {
        enet_packet_destroy(enet_packet);
    }

    enet_host_flush(server);

    if (!code_gate) {
        LOG_INFO(Network, "{}: {}", sending_member->nickname, message);
    }
}

void Room::RoomImpl::HandleGameInfoPacket(const ENetEvent* event) {
    Packet in_packet;
    in_packet.Append(event->packet->data, event->packet->dataLength);

    in_packet.IgnoreBytes(sizeof(u8)); // Ignore the message type
    GameInfo game_info;
    in_packet.Read(game_info.name);
    in_packet.Read(game_info.id);
    in_packet.Read(game_info.version);

    {
        std::lock_guard lock(member_mutex);
        auto member = std::find_if(members.begin(), members.end(),
                                   [event](const Member& member_entry) -> bool {
                                       return member_entry.peer == event->peer;
                                   });
        if (member != members.end()) {
            member->game_info = game_info;

            if (!code_gate) {
                if (game_info.name.empty()) {
                    LOG_INFO(Network, "{} is not playing", member->nickname);
                } else {
                    LOG_INFO(Network, "{} is playing {} ({})", member->nickname, game_info.name,
                             game_info.version);
                }
            }
        }
    }
    BroadcastRoomInformation();
}

void Room::RoomImpl::HandleClientDisconnection(ENetPeer* client) {
    // Remove the client from the members list (a vote carrier left it already).
    std::string nickname, ip;
    RemoveMember(client, nickname, ip);

    if (code_gate) {
        CloseCodeConnection(client); // frees the seat for a replacement
    }

    // Announce the change to all clients.
    enet_peer_disconnect(client, 0);
    if (!nickname.empty())
        SendStatusMessage(IdMemberLeave, nickname, "", ip);
    BroadcastRoomInformation();
}

// Room
Room::Room() : room_impl{std::make_unique<RoomImpl>()} {}

Room::~Room() = default;

bool Room::Create(const std::string& name, const std::string& description,
                  const std::string& server_address, u16 server_port, const std::string& password,
                  const u32 max_connections, const std::string& host_username,
                  const GameInfo preferred_game,
                  const Room::BanList& ban_list, AdoptedSocket adopted_socket,
                  AdoptedSocket::Native loan, std::function<AdoptedSocket()> take_installed) {
    const bool staged = loan != AdoptedSocket::Invalid;
    if (staged != static_cast<bool>(take_installed) ||
        (staged && (adopted_socket.Valid() || !room_impl->code_gate || !room_impl->raw_intercept))) {
        room_impl->read_divert.reset();
        return false;
    }
    // In order to send the room is full message to the connecting client, we need to leave one
    // slot open so enet won't reject the incoming connection without telling us
    if (staged) {
        room_impl->server = PrepareEnetHost(loan, server_port, max_connections + 1, NumChannels, 0, 0);
    } else if (adopted_socket.Valid()) {
        // The P2P adapter's bound socket, adopted as it is (no close and rebind of the punched port). On
        // failure adopted_socket still owns it and closes it once when Create returns.
        room_impl->server =
            AdoptEnetHost(adopted_socket, server_port, max_connections + 1, NumChannels, 0, 0);
        if (room_impl->server) {
            server_port = room_impl->server->address.port;
        }
    } else {
        ENetAddress address;
        address.host = ENET_HOST_ANY;
        if (!server_address.empty()) {
            enet_address_set_host(&address, server_address.c_str());
        }
        address.port = server_port;
        room_impl->server = enet_host_create(&address, max_connections + 1, NumChannels, 0, 0);
    }
    if (!room_impl->server) {
        room_impl->allowed_peers.clear();
        room_impl->read_divert.reset();
        room_impl->raw_intercept = {};
        room_impl->code_gate.reset(); // never left set for a later ordinary room
        return false;
    }
    if (room_impl->raw_intercept) {
        // Before the first service, so the punched port never drops a late handshake PROBE.
        const bool installed =
            RawInterceptRegistry::Install(room_impl->server, std::move(room_impl->raw_intercept));
        room_impl->raw_intercept = {};
        if (!installed) {
            if (staged) {
                room_impl->server->socket = ENET_SOCKET_NULL;
            }
            enet_host_destroy(room_impl->server);
            room_impl->server = nullptr;
            room_impl->allowed_peers.clear();
            room_impl->code_gate.reset();
            return false;
        }
    }
    if (auto divert = std::exchange(room_impl->read_divert, nullptr);
        divert && !RawInterceptRegistry::InstallDivert(room_impl->server, std::move(divert))) {
        RawInterceptRegistry::Remove(room_impl->server);
        if (staged) {
            room_impl->server->socket = ENET_SOCKET_NULL;
        }
        enet_host_destroy(room_impl->server);
        room_impl->server = nullptr;
        room_impl->allowed_peers.clear();
        room_impl->code_gate.reset();
        return false;
    }
    if (room_impl->code_gate) {
        // A shared code-room socket also carries DHT and rendezvous traffic, so its reads are budgeted.
        room_impl->server->receiveLimit = CodeRoomReceiveBudget;
        room_impl->code_creator.reset();
    }

    room_impl->room_information.name = name;
    room_impl->room_information.description = description;
    room_impl->room_information.member_slots = max_connections;
    room_impl->room_information.port = server_port;
    room_impl->room_information.preferred_game = preferred_game;
    room_impl->room_information.host_username = host_username;
    room_impl->password = password;
    room_impl->username_ban_list = ban_list.first;
    room_impl->ip_ban_list = ban_list.second;

    if (room_impl->code_gate) {
        room_impl->code_gate->Linked(room_impl.get()); // before the service thread starts
    }
    std::unique_lock barrier(room_impl->start_barrier);
    try {
        room_impl->StartLoop();
    } catch (const std::system_error&) {
        if (staged) {
            room_impl->server->socket = ENET_SOCKET_NULL;
        }
        barrier.unlock();
        Destroy();
        return false;
    }
    if (staged) {
        // All fallible server setup is complete. Report on the still-live old control,
        // then detach it before releasing the new reader. Never close a borrowed socket.
        auto transferred = take_installed();
        if (transferred.Get() != loan) {
            room_impl->server->socket = ENET_SOCKET_NULL;
            barrier.unlock();
            Destroy();
            return false;
        }
        (void)transferred.Release();
    }
    room_impl->state = State::Open;
    return true;
}

Room::State Room::GetState() const {
    return room_impl->state;
}

bool Room::SetReadDivert(std::shared_ptr<DatagramInbox> inbox) {
    if (room_impl->state != State::Closed) {
        return false;
    }
    room_impl->read_divert = std::move(inbox);
    return true;
}

u64 Room::ControlWrongChannel() const {
    return room_impl->control_wrong_channel.load();
}

u64 Room::SourceMismatches() const {
    return room_impl->source_mismatch.load();
}

bool Room::SetRawIntercept(RawIntercept intercept) {
    if (room_impl->state != State::Closed) {
        return false;
    }
    room_impl->raw_intercept = std::move(intercept);
    return true;
}

void Room::ClearRawIntercept() {
    if (room_impl->state == State::Closed) {
        room_impl->raw_intercept = {}; // a hook set for a Create that never happened
    }
    if (room_impl->server) {
        RawInterceptRegistry::Remove(room_impl->server);
    }
}

bool Room::SetCodeRoomGate(std::shared_ptr<CodeRoomGate> gate) {
    if (room_impl->state != State::Closed) {
        return false; // only before Create: the room thread uses the gate without a lock
    }
    room_impl->code_gate = std::move(gate);
    return true;
}

bool Room::SetAllowedPeers(const std::vector<std::pair<std::string, u16>>& peers) {
    if (room_impl->state != State::Closed) {
        return false; // only before Create: the room thread reads the list without a lock
    }
    room_impl->allowed_peers.clear();
    for (const auto& [ip, port] : peers) {
        ENetAddress a{};
        if (enet_address_set_host_ip(&a, ip.c_str()) != 0) {
            room_impl->allowed_peers.clear();
            return false;
        }
        a.port = port;
        room_impl->allowed_peers.push_back(a);
    }
    return true;
}

const RoomInformation& Room::GetRoomInformation() const {
    return room_impl->room_information;
}

std::string Room::GetVerifyUID() const {
    std::lock_guard lock(room_impl->verify_uid_mutex);
    return room_impl->verify_uid;
}

Room::BanList Room::GetBanList() const {
    std::lock_guard lock(room_impl->ban_list_mutex);
    return {room_impl->username_ban_list, room_impl->ip_ban_list};
}

std::vector<Member> Room::GetRoomMemberList() const {
    std::vector<Member> member_list;
    std::lock_guard lock(room_impl->member_mutex);
    for (const auto& member_impl : room_impl->members) {
        Member member;
        member.nickname = member_impl.nickname;
        member.fake_ip = member_impl.fake_ip;
        member.game = member_impl.game_info;
        member_list.push_back(member);
    }
    return member_list;
}

bool Room::HasPassword() const {
    return !room_impl->password.empty();
}

void Room::SetVerifyUID(const std::string& uid) {
    std::lock_guard lock(room_impl->verify_uid_mutex);
    room_impl->verify_uid = uid;
}

void Room::Destroy() {
    room_impl->state = State::Closed;
    room_impl->room_thread.reset();
    if (room_impl->code_gate) {
        room_impl->code_gate->Linked(nullptr); // before any peer goes away
    }

    if (room_impl->server) {
        // The service thread has stopped: no callback can run, and no stale entry survives address reuse.
        RawInterceptRegistry::Remove(room_impl->server);
        enet_host_destroy(room_impl->server);
    }
    room_impl->raw_intercept = {};
    room_impl->room_information = {};
    room_impl->server = nullptr;
    {
        std::lock_guard lock(room_impl->member_mutex);
        room_impl->members.clear();
        room_impl->pool_cursor.reset();
        room_impl->released_addresses.clear();
    }
    room_impl->room_information.member_slots = 0;
    room_impl->room_information.name.clear();
    room_impl->allowed_peers.clear(); // the thread is gone; a later ordinary room admits anyone again
    room_impl->code_connections.clear();
    room_impl->code_creator.reset();
    room_impl->code_gate.reset(); // its owner stops admission; no seat outlives the room
}

} // namespace Network
