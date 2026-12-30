// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace Network {

/// The seat hold (0.3.2 one path system, as SSC's model::SEAT_HOLD_MS, commit 318da21): a by-code room connection's
/// ENet timeout, minimum and maximum, on both ends. A seat that loses its path resumes while its ENet peer still
/// exists; ENet ending the peer ends the seat at once. By-IP rooms keep ENet's stock values.
inline constexpr std::uint32_t SeatHoldMinimumMs = 10'000;
inline constexpr std::uint32_t SeatHoldMaximumMs = 30'000;

/// A remote transport tuple: IPv4 address in host byte order and UDP port.
struct CodeRoomTuple {
    std::uint32_t ipv4 = 0;
    std::uint16_t port = 0;
    friend bool operator==(const CodeRoomTuple&, const CodeRoomTuple&) = default;
};

/// Bytes of the per-connection challenge the room sends after a gated CONNECT.
inline constexpr std::size_t CodeRoomChallengeSize = 16;
/// Bytes of the Join proof (sent as 64 lowercase hexadecimal characters in the Join password field).
inline constexpr std::size_t CodeRoomProofSize = 32;
/// Optional sealed local endpoint trailer after the empty Join token.
inline constexpr std::size_t CodeRoomLocalReportSize = 38;
/// Upper bound of the authenticated Join fields (nickname length and bytes, preferred IPv4, version).
inline constexpr std::size_t CodeRoomMaxJoinFields = 512;
/// Socket reads per service turn on a code-room ENet host (room or member). Every read counts, whether ENet,
/// the intercept or nothing takes the datagram; at the limit the service call returns, so the room thread runs
/// its timers and the adapter before reading on (bundled ENet with Eden's receiveLimit patch).
inline constexpr std::uint32_t CodeRoomReceiveBudget = 32;

using CodeRoomChallenge = std::array<std::uint8_t, CodeRoomChallengeSize>;
using CodeRoomProof = std::array<std::uint8_t, CodeRoomProofSize>;
using CodeRoomLocalReport = std::array<std::uint8_t, CodeRoomLocalReportSize>;

/**
 * Admission of remote members into a code room: a room reached by a room code, where each remote member
 * proves a seat it was granted during rendezvous instead of presenting a shared password.
 *
 * The room calls every method on its own service thread, so an implementation needs no locking against
 * the room. A seat is identified by an incarnation that is never reused, so a late release for a departed
 * member cannot free the seat of its replacement.
 *
 * Join sequence for a remote member: CONNECT from a tuple for which RouteAllowed holds; the room sends a
 * fresh random challenge on that connection; the member's Join carries a proof over the challenge and the
 * Join fields; VerifyJoin checks it and consumes the proof; the room inserts the member and then calls
 * Commit. Any later departure, kick or failure after VerifyJoin calls Release with the same incarnation.
 * The local creator joins over loopback with an in-process password and never reaches the gate.
 */
/// Largest relayed pair frame after the `0x1b` type and member ID (EDMT of a 1,024-byte payload plus headroom).
inline constexpr std::size_t CodeRoomRelayMax = 2048;

/// What a running code room offers its gate for member control (room service thread only).
class CodeRoomLink {
public:
    virtual ~CodeRoomLink() = default;
    /// Sends `0x1a || frame` reliably to the member holding this seat; false when there is none or it failed.
    virtual bool SendControl(std::uint64_t seat, std::span<const std::uint8_t> frame) = 0;
    /// The room address (virtual IPv4 bytes) of the member holding this seat.
    virtual std::optional<std::array<std::uint8_t, 4>> SeatAddress(std::uint64_t seat) = 0;
    /// The transport tuple the room sees for this seat's member.
    virtual std::optional<CodeRoomTuple> SeatTuple(std::uint64_t seat) = 0;
    /// The room address of the local creator's member, once it joined.
    virtual std::optional<std::array<std::uint8_t, 4>> CreatorAddress() = 0;
    /// R1006 B9/R1007 4: the room's own round trip (ms) to this seat's member, as ENet keeps it; 0 when unknown.
    virtual std::uint32_t SeatRoundTrip(std::uint64_t seat) {
        (void)seat;
        return 0;
    }
    /// 0.3.2 (R1234): the room's own ENet reading of this seat's connection, the creator's leg to that member: round
    /// trip and its variance (ms) and reliable packet loss (basis points, 0..10000). nullopt when unknown.
    /// ENet's reliable packet loss (scaled by ENET_PEER_PACKET_LOSS_SCALE, 65536 = all lost) as the core's leg loss:
    /// basis points on its grid of 10 (RelayLegSample::valid accepts only multiples of 10), rounded up so a small loss
    /// never reads as none, at most 10000. Zero stays zero. (p2p-dht-libs FINDING 00:42Z.)
    static constexpr std::uint32_t SeatLossBasisPoints(std::uint64_t enet_loss, std::uint64_t scale = 65536) {
        if (enet_loss == 0) {
            return 0;
        }
        const std::uint64_t per_mille = (enet_loss * 1000 + scale - 1) / scale; // ceil(raw * 1000 / scale)
        return static_cast<std::uint32_t>(per_mille >= 1000 ? 10000 : per_mille * 10);
    }
    struct SeatLinkReading {
        std::uint32_t rtt_ms = 0;
        std::uint32_t rtt_variance_ms = 0;
        std::uint32_t loss_basis_points = 0;
    };
    virtual std::optional<SeatLinkReading> SeatLink(std::uint64_t seat) {
        (void)seat;
        return std::nullopt;
    }
    /// 0.3.2 (R1235): queue one carried pair message (`0x1b`, the hub's sender word, the frame) for this seat's
    /// member, as the room forwards a member's own: reliable, channel 0. False when it could not be queued.
    virtual bool SendCarried(std::uint64_t seat, const std::array<std::uint8_t, 16>& from_word,
                             std::span<const std::uint8_t> frame) {
        (void)seat;
        (void)from_word;
        (void)frame;
        return false;
    }
    /// Ends this seat's member connection (a control frame it needed could not be queued); its Release follows.
    virtual void Retire(std::uint64_t seat) = 0;
    /// A committed hand-over: the local creator's own native LDN goodbye (RunLdnGoodbyes, in this process) goes out
    /// as that member's LDN packets, routed by this room now, ahead of anything queued after it. Never waits.
    virtual void ForwardCreatorGoodbye() {}
    /// 0.3.2 (FFI-CHANGES-paths row 8): this seat's path came back; its member's pending reliable data goes out at
    /// once (enet_peer_resend_now), with no loss counted. Nothing when the seat has no live connection.
    virtual void ResendNow(std::uint64_t seat) {
        (void)seat;
    }
};

class CodeRoomGate {
public:
    virtual ~CodeRoomGate() = default;

    /// Whether this tuple may open (or keep sending on) a room connection: an attaching or active seat.
    virtual bool RouteAllowed(const CodeRoomTuple& tuple) = 0;

    /// Checks a Join proof for this tuple. join_fields are the Join's wire bytes between the message type
    /// and the password field. Returns the seat incarnation (nonzero) on success; the proof is then spent.
    virtual std::optional<std::uint64_t> VerifyJoin(const CodeRoomTuple& tuple,
                                                    const CodeRoomChallenge& challenge,
                                                    std::span<const std::uint8_t> join_fields,
                                                    const CodeRoomProof& proof) = 0;

    /// The same Join with a report trailer. The signed fields are prefix || report.
    virtual std::optional<std::uint64_t> VerifyJoinWithReport(const CodeRoomTuple&, const CodeRoomChallenge&,
                                                              std::span<const std::uint8_t>,
                                                              const CodeRoomProof&, std::size_t) {
        return std::nullopt;
    }

    /// The member of this seat is in the room (called once, after insertion and before anyone is told). False:
    /// the seat cannot be committed; the room then removes the member again and ends the connection.
    virtual bool Commit(std::uint64_t seat) = 0;

    /// The seat's member left, was removed, or failed after VerifyJoin. For a departure carrier (see Departing) it
    /// ends the carrier: its connection closed, or its time ran out.
    virtual void Release(std::uint64_t seat) = 0;
    /// A committed member's own leave notice (CodeRoomLeaveNotice on channel 1). True: the gate has already freed
    /// the seat and keeps that member's old control only to carry its departure vote, for at most
    /// DepartureCarrierMs. The room then removes the member at once and keeps its connection for control frames of
    /// that seat alone (no game data, relay or Join) until it closes or the time is up, and calls Release then.
    /// False: an ordinary departure (the room ends the connection; Release follows).
    virtual bool Departing(std::uint64_t seat) {
        (void)seat;
        return false;
    }
    /// R25 (Ruling 1333): whether the room may hand a game copy (a proxy packet of `bytes`) for the member at `to` to
    /// ENet now. False: the room drops that copy for that member (a seat whose room connection runs in a carrier's
    /// tunnel and whose window has no game room left). Room service thread; true for every other connection.
    virtual bool AdmitGameCopy(const CodeRoomTuple& to, std::size_t bytes) {
        (void)to;
        (void)bytes;
        return true;
    }
    /// The local creator joined by password from this exact loopback tuple; no other creator connection is
    /// admitted for the room's life.
    virtual void CreatorBound(const CodeRoomTuple& tuple) {
        (void)tuple;
    }

    /// The room's link for member control and pair relays while it runs (nullptr when it stops). Its calls
    /// belong to the room's service thread: make them from Commit, Joined, Release or RelayTarget only.
    virtual void Linked(CodeRoomLink* link) {
        (void)link;
    }
    /// The seat's member has been told it joined (after Commit); control frames sent now follow its JoinSuccess.
    virtual void Joined(std::uint64_t seat) {
        (void)seat;
    }
    /// A member's `0x1b` frame for the member ID `to`: the destination seat, with the sender's own member ID
    /// written into `from` (never the ID the sender supplied); nullopt drops the frame.
    virtual std::optional<std::uint64_t> RelayTarget(std::uint64_t from_seat, std::span<const std::uint8_t, 16> to,
                                                     std::array<std::uint8_t, 16>& from) {
        (void)from_seat;
        (void)to;
        (void)from;
        return std::nullopt;
    }
    /// R1250 A: a member's `0x1b` frame for the member ID `to` when that is the room's creator, which plays as a pair
    /// member (creator links): true when the gate took it for the creator's own pair engine, false to treat it as
    /// RelayTarget does.
    virtual bool RelayToCreator(std::uint64_t from_seat, std::span<const std::uint8_t, 16> to,
                                std::span<const std::uint8_t> frame) {
        (void)from_seat;
        (void)to;
        (void)frame;
        return false;
    }
    /// The room disconnected this seat's member because a relayed frame could not be queued for it.
    virtual void RelayFailed(std::uint64_t seat) {
        (void)seat;
    }
    /// The room queued a member's `0x1b` pair frame (without the type byte and destination ID) from `from_seat` for
    /// `to_seat`, as RelayTarget named it: the hub's own observation that it carries the pair.
    virtual void RelayCarried(std::uint64_t from_seat, std::uint64_t to_seat, std::span<const std::uint8_t> frame) {
        (void)from_seat;
        (void)to_seat;
        (void)frame;
    }
    /// 0.3.2 (R1234): before the room queues a member's `0x1b` pair frame for `to_seat`, with the hub's word for its
    /// sender (`from_word`, as RelayTarget named it). False: the room does not queue the original. For a pair STREAM
    /// frame the hub hands it to the core, which submits the authorized chair copy itself (the hub sends that with
    /// CodeRoomLink::SendCarried) or refuses it. Every other pair frame is admitted as before.
    virtual bool RelayAdmit(std::uint64_t from_seat, std::uint64_t to_seat, const std::array<std::uint8_t, 16>& from_word,
                            std::span<const std::uint8_t> frame) {
        (void)from_seat;
        (void)to_seat;
        (void)from_word;
        (void)frame;
        return true;
    }
    /// A committed member's own `0x1a` frame (without the type byte) on its seat's channel, e.g. its voting key.
    /// The hub opens it with that seat's control; framing alone grants nothing.
    virtual void ControlFrom(std::uint64_t seat, std::span<const std::uint8_t> frame) {
        (void)seat;
        (void)frame;
    }

    // A handed-over room (M3): members of the predecessor come back to the successor from their own tuples, which
    // the room already holds as seats. Each is greeted before its Join and reports itself before it may join.

    /// Frames (without the `0x1a` type) the room sends right behind the challenge on a new connection from this
    /// tuple, in order: a returning member's roster and address map. Empty for an ordinary connection.
    virtual std::vector<std::vector<std::uint8_t>> Greeting(const CodeRoomTuple& tuple) {
        (void)tuple;
        return {};
    }
    /// A successor keeps the original address range even before its local Join.
    virtual std::optional<std::array<std::uint8_t, 4>> RestoredCreatorAddress() const {
        return std::nullopt;
    }
    /// A `0x1a` frame (without the type byte) on channel 0 of a gated connection that is not a member yet: a
    /// returning member's voting key and its report of the lease it followed. Framing alone grants nothing.
    virtual void ControlBefore(const CodeRoomTuple& tuple, const CodeRoomChallenge&, std::span<const std::uint8_t> frame) {
        (void)tuple;
        (void)frame;
    }
    /// Whether this room address is held for a member that has not come back yet, and `joining` (the tuple asking
    /// for it; zero when the room picks an address itself) is not that member: never given to anyone else.
    virtual bool AddressReserved(const std::array<std::uint8_t, 4>& address, const CodeRoomTuple& joining) {
        (void)address;
        (void)joining;
        return false;
    }
    /// 0.3.2 admission through a member: whether a carried seat (a guest whose room connection runs in a member's
    /// tunnel) exists now. On the room's thread, once per pass: only then does the room's ENet ask CarriedSend.
    virtual bool CarriedSeats() {
        return false;
    }
    /// One outgoing ENet datagram of the room to `to` (host order), on the room's thread: when `to` is a carried
    /// seat's ENet address, sealed for its tunnel and sent on `native` (the room's socket), returning as
    /// enet_socket_send does (bytes sent, 0 not sent, negative error); -2 when `to` is no carried seat (the room
    /// then sends it as ENet would).
    virtual int CarriedSend(std::uintptr_t native, std::uint32_t ip, std::uint16_t port, const std::uint8_t* data,
                            std::size_t size) {
        (void)native;
        (void)ip;
        (void)port;
        (void)data;
        (void)size;
        return -2;
    }
};

/**
 * The member side of a code-room Join: computes the proof for a challenge over the exact Join fields this
 * member sends. Returns nothing when no proof can be made (the Join then ends with an error).
 */
using CodeRoomProver = std::function<std::optional<CodeRoomProof>(
    const CodeRoomChallenge& challenge, std::span<const std::uint8_t> join_fields)>;

} // namespace Network
