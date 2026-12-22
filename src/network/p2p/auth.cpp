// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/auth.h"

#include <algorithm>
#include <cstring>

#include "monocypher.h"

namespace Network::P2P {

namespace {
constexpr std::uint8_t Magic[4] = {'E', 'D', 'P', '2'};
constexpr std::uint8_t Version = 1;
constexpr std::size_t HeaderSize = 8; // magic(4) version type role nat
constexpr std::size_t MacSize = 16;
constexpr std::size_t ProbeSize = HeaderSize + 16 + MacSize;
constexpr std::size_t AckSize = HeaderSize + 16 + 16 + MacSize;

void Mac(const Key32& secret, std::span<const std::uint8_t> body, std::uint8_t out[MacSize]) {
    KeyedHash(secret, "handshake mac", body.data(), body.size(), out, MacSize);
}

bool MacValid(const Key32& secret, std::span<const std::uint8_t> datagram) {
    std::uint8_t expected[MacSize];
    const auto body = datagram.first(datagram.size() - MacSize);
    Mac(secret, body, expected);
    return crypto_verify16(expected, datagram.data() + body.size()) == 0;
}

std::vector<std::uint8_t> Header(MessageType type, Role role, NatClass nat) {
    std::vector<std::uint8_t> out(Magic, Magic + 4);
    out.push_back(Version);
    out.push_back(static_cast<std::uint8_t>(type));
    out.push_back(static_cast<std::uint8_t>(role));
    out.push_back(static_cast<std::uint8_t>(nat));
    return out;
}

void AppendMac(const Key32& secret, std::vector<std::uint8_t>& out) {
    std::uint8_t mac[MacSize];
    Mac(secret, out, mac);
    out.insert(out.end(), mac, mac + MacSize);
}
} // namespace

bool IsP2PDatagram(std::span<const std::uint8_t> data) {
    return data.size() >= HeaderSize && std::memcmp(data.data(), Magic, 4) == 0;
}

Handshake::Handshake(const RoomKeys& keys, Role role_, NatClass local_nat_, const Nonce16& nonce)
    : secret{keys.secret}, role{role_}, local_nat{local_nat_}, own_nonce{nonce} {}

std::vector<std::uint8_t> Handshake::MakeProbe() const {
    auto out = Header(MessageType::Probe, role, local_nat);
    out.insert(out.end(), own_nonce.begin(), own_nonce.end());
    AppendMac(secret, out);
    return out;
}

std::vector<std::uint8_t> Handshake::MakeAck(const Nonce16& peer) const {
    auto out = Header(MessageType::Ack, role, local_nat);
    out.insert(out.end(), own_nonce.begin(), own_nonce.end());
    out.insert(out.end(), peer.begin(), peer.end());
    AppendMac(secret, out);
    return out;
}

Handshake::Outcome Handshake::OnDatagram(std::span<const std::uint8_t> data) {
    Outcome outcome;
    if (!IsP2PDatagram(data) || data[4] != Version) {
        return outcome;
    }
    const auto type = static_cast<MessageType>(data[5]);
    const auto sender_role = static_cast<Role>(data[6]);
    const auto sender_nat = static_cast<NatClass>(data[7]);
    if (sender_role == role || (sender_role != Role::Host && sender_role != Role::Guest)) {
        return outcome; // our own reflection or garbage
    }
    const std::size_t expected = type == MessageType::Probe ? ProbeSize
                                 : type == MessageType::Ack ? AckSize
                                                            : 0;
    if (expected == 0 || data.size() != expected || !MacValid(secret, data)) {
        return outcome;
    }
    outcome.authentic = true;

    Nonce16 sender_nonce;
    std::copy_n(data.begin() + HeaderSize, 16, sender_nonce.begin());
    outcome.type = type;
    outcome.sender_nonce = sender_nonce;

    if (type == MessageType::Ack) {
        Nonce16 echoed;
        std::copy_n(data.begin() + HeaderSize + 16, 16, echoed.begin());
        if (echoed != own_nonce) {
            outcome.authentic = false; // a valid ACK from an earlier session: replay
            return outcome;
        }
        if (peer_nonce) {
            if (*peer_nonce != sender_nonce) {
                outcome.authentic = false; // a second, different peer: ignore
            }
            // Already verified: no reply, or the two sides would bounce ACKs forever. If our earlier ACK
            // was lost, the peer keeps probing and the PROBE path below answers it.
            return outcome;
        }
        peer_nonce = sender_nonce;
        peer_nat = sender_nat;
        // First verification: answer once with an ACK binding the peer's nonce so it can verify us too.
        acked_peer_nonce = true;
        outcome.reply = MakeAck(sender_nonce);
        return outcome;
    }

    // PROBE: answer with an ACK binding the sender's nonce. Once a peer is verified, only that peer is answered.
    if (peer_nonce && *peer_nonce != sender_nonce) {
        outcome.authentic = false;
        return outcome;
    }
    if (peer_nonce) {
        acked_peer_nonce = true;
    }
    outcome.reply = MakeAck(sender_nonce);
    return outcome;
}

static_assert(FrozenHandshake::AckBytes == AckSize);

std::optional<FrozenHandshake> Handshake::Freeze() const {
    if (!Complete()) {
        return std::nullopt;
    }
    FrozenHandshake frozen;
    frozen.secret = secret;
    frozen.role = role;
    frozen.peer_nonce = *peer_nonce;
    const auto ack = MakeAck(*peer_nonce);
    std::copy_n(ack.begin(), AckSize, frozen.ack.begin());
    return frozen;
}

bool FrozenHandshake::IsPeerProbe(std::span<const std::uint8_t> data) const noexcept {
    if (data.size() != ProbeSize || !IsP2PDatagram(data) || data[4] != Version ||
        static_cast<MessageType>(data[5]) != MessageType::Probe) {
        return false;
    }
    const auto sender_role = static_cast<Role>(data[6]);
    if (sender_role == role || (sender_role != Role::Host && sender_role != Role::Guest)) {
        return false;
    }
    if (!std::equal(peer_nonce.begin(), peer_nonce.end(), data.begin() + HeaderSize)) {
        return false; // another nonce: a stale session or a replay
    }
    return MacValid(secret, data);
}

bool FrozenHandshake::IsPeerAck(std::span<const std::uint8_t> data) const noexcept {
    // The frozen outbound ACK carries our nonce first. The peer echoes it second.
    return data.size() == AckSize && IsP2PDatagram(data) && data[4] == Version &&
           static_cast<MessageType>(data[5]) == MessageType::Ack &&
           static_cast<Role>(data[6]) == (role == Role::Host ? Role::Guest : Role::Host) &&
           std::equal(peer_nonce.begin(), peer_nonce.end(), data.begin() + HeaderSize) &&
           std::equal(ack.begin() + HeaderSize, ack.begin() + HeaderSize + peer_nonce.size(),
                      data.begin() + HeaderSize + peer_nonce.size()) &&
           MacValid(secret, data);
}

void FrozenHandshake::Wipe() noexcept {
    crypto_wipe(secret.data(), secret.size());
    crypto_wipe(ack.data(), ack.size());
}

std::string Handshake::RoomPassword() const {
    if (!peer_nonce) {
        return {};
    }
    const Nonce16& host_nonce = role == Role::Host ? own_nonce : *peer_nonce;
    const Nonce16& guest_nonce = role == Role::Host ? *peer_nonce : own_nonce;
    std::uint8_t material[32];
    std::copy(host_nonce.begin(), host_nonce.end(), material);
    std::copy(guest_nonce.begin(), guest_nonce.end(), material + 16);
    std::uint8_t digest[16];
    KeyedHash(secret, "room password", material, sizeof(material), digest, sizeof(digest));
    static constexpr char Hex[] = "0123456789abcdef";
    std::string out;
    for (const std::uint8_t b : digest) {
        out.push_back(Hex[b >> 4]);
        out.push_back(Hex[b & 15]);
    }
    return out;
}

} // namespace Network::P2P
