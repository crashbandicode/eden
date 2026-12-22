// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Mutual authentication of the two peers over the punched path.
//
// Each side repeatedly sends PROBE{role, nat, nonce, mac}. A side that receives a valid PROBE from the other role
// answers ACK{role, nat, own nonce, peer nonce, mac}. A side is verified once it has received an ACK that binds
// its own fresh nonce: a replayed PROBE or ACK from an earlier session cannot do that. The room password is
// derived from the secret and both nonces, so only the two verified peers can join the Eden room.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "network/p2p/room_code.h"
#include "network/p2p/types.h"

namespace Network::P2P {

enum class MessageType : std::uint8_t {
    Probe = 1,
    Ack = 2,
};

/// True if the datagram starts with the decentralized-room magic (so it is not a DHT or ENet packet).
bool IsP2PDatagram(std::span<const std::uint8_t> data);

/// A read-only copy of a completed handshake for the responder that keeps answering on the punched port after
/// the hand-off to ENet (R576): the secret, both roles' nonces and our final ACK. Nothing in it changes.
struct FrozenHandshake {
    static constexpr std::size_t AckBytes = 56;
    ~FrozenHandshake() { Wipe(); }
    Key32 secret{};
    Role role{};
    Nonce16 peer_nonce{};
    std::array<std::uint8_t, AckBytes> ack{}; ///< Our ACK binding peer_nonce (what the punch sent last).

    /// A MAC-valid PROBE from the other role carrying the verified peer's nonce. The NAT field may vary (the
    /// peer's class can settle late). No allocation.
    bool IsPeerProbe(std::span<const std::uint8_t> data) const noexcept;
    bool IsPeerAck(std::span<const std::uint8_t> data) const noexcept;
    /// Clears the secret and the ACK.
    void Wipe() noexcept;
};

class Handshake {
public:
    Handshake(const RoomKeys& keys, Role role, NatClass local_nat, const Nonce16& nonce);

    std::vector<std::uint8_t> MakeProbe() const;

    struct Outcome {
        bool authentic = false;                        ///< The datagram carried a valid MAC.
        std::optional<std::vector<std::uint8_t>> reply; ///< ACK to send back to the sender.
        MessageType type{};                             ///< Valid when authentic.
        Nonce16 sender_nonce{};                         ///< Valid when authentic (a PROBE may be a replay).
    };

    /// Processes a datagram from the network.
    Outcome OnDatagram(std::span<const std::uint8_t> data);

    /// The peer proved knowledge of the secret bound to our nonce.
    bool PeerVerified() const {
        return peer_nonce.has_value();
    }
    /// We have acknowledged the verified peer's nonce, so the peer can verify us.
    bool Complete() const {
        return PeerVerified() && acked_peer_nonce;
    }

    NatClass PeerNat() const {
        return peer_nat;
    }
    Role GetRole() const {
        return role;
    }
    void SetLocalNat(NatClass nat) {
        local_nat = nat;
    }

    /// Eden room password shared by the two verified peers. Valid once PeerVerified().
    std::string RoomPassword() const;

    /// The read-only copy for the post-hand-off responder. Empty until Complete().
    std::optional<FrozenHandshake> Freeze() const;

private:
    std::vector<std::uint8_t> MakeAck(const Nonce16& peer) const;

    Key32 secret;
    Role role;
    NatClass local_nat;
    Nonce16 own_nonce;
    std::optional<Nonce16> peer_nonce;
    bool acked_peer_nonce = false;
    NatClass peer_nat = NatClass::Unknown;
};

} // namespace Network::P2P
