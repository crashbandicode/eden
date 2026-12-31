// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.3.2 admission through a room member, the guest's side (CONTRACT-admission-through-member, R1267): a guest whose
// handshake the creator accepted through a member keeps its room connection in that member's tunnel. This owns the
// core's tunnel endpoint (eden_room_m3b_guest_admission_take) and is the room member's AdmissionTunnel: ENet's
// datagrams to the room are sealed for the tunnel (endpoint_seal) and sent to the member the core names; the
// member's datagrams are opened (endpoint_open) in the member's receive intercept and handled by ENet as the room's.
// A direct by-code guest has no endpoint: its path stays plain (ENet's own datagrams, unchanged) until its seat moves to a
// lane (F3, §12 any path to any path); the lane's endpoint then carries it like a carried guest's.
//
// R1267 rules: an open that gives no result is also a forged, repeated or foreign datagram, so it is dropped and
// never ends the connection (a dead tunnel shows at the next seal or as silence); `Attached` is the one-time
// transition when the room accepts the Join; buffers never overlap. Everything runs on the member's servicing
// thread (the ENet outgoing hook, the receive intercept and the Join result); a mutex keeps a stray caller safe.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "network/admission_tunnel.h"
#include "network/p2p/session.h"
#include "network/tunnel_budget.h"

#ifdef EDEN_P2P_MEMBER_ADMISSION
struct eden_room_m3b_admission_endpoint; // eden_room_v3.h (the adapter's, network_p2p only)
struct eden_room_m3c_seat;
struct eden_room_m3c_member_resume;
struct eden_room_m2_control;

namespace Network::P2P {

class AdmissionGuest final : public Network::AdmissionTunnel {
public:
    /// Counts only: what the tunnel took, sealed, sent, opened and dropped (R1265 D).
    struct Counts {
        std::uint64_t sealed = 0;         ///< ENet datagrams the endpoint sealed.
        std::uint64_t seal_refused = 0;   ///< ... it refused (not sent; ENet resends reliable data).
        std::uint64_t sent = 0;           ///< Sealed datagrams the socket took whole.
        std::uint64_t send_failed = 0;    ///< ... it refused (would block or error).
        std::uint64_t sent_bytes = 0;     ///< UDP payload bytes of `sent`.
        std::uint64_t opened = 0;         ///< Tunnel datagrams that opened into a room ENet datagram.
        std::uint64_t open_dropped = 0;   ///< Tunnel datagrams that gave no result (forged, repeated, foreign).
        std::uint64_t received_bytes = 0; ///< UDP payload bytes of tunnel datagrams received.
        std::uint32_t attached = 0;       ///< 1 once the room accepted the Join.
        // 0.3.2 volunteering: the lease of a route through an outside volunteer (none for a member's tunnel).
        std::uint64_t renewals_sent = 0;     ///< Lease renewals (and their same-bytes repeats) sent to the volunteer.
        std::uint64_t renewal_send_failed = 0; ///< ... the socket refused.
        std::uint64_t renewal_refused = 0;   ///< Renewal seals the core refused with an error (not "none due").
        std::uint64_t renewal_acks = 0;      ///< Authenticated renewal acknowledgements consumed.
        // R25 (Ruling 1333): this direction of the carrier's window, mirrored here (tunnel_budget.h).
        std::uint64_t game_admitted = 0;      ///< Room game copies handed on to ENet.
        std::uint64_t game_dropped = 0;       ///< ... dropped before ENet (the window's game share was used).
        std::uint64_t game_dropped_bytes = 0; ///< ... their message bytes.
        std::uint64_t window_peak = 0;        ///< Highest window sum of this direction's sends (bytes, with IPv4/UDP).
    };

    /// `endpoint` is owned from here (null: a direct guest, plain until its seat moves). `room` is the room's address
    /// as this member's ENet connects to it.
    AdmissionGuest(eden_room_m3b_admission_endpoint* endpoint, const Endpoint& room,
                   std::function<void(const std::string&)> trace);
    ~AdmissionGuest() override;
    AdmissionGuest(const AdmissionGuest&) = delete;
    AdmissionGuest& operator=(const AdmissionGuest&) = delete;

    /// FFI-CHANGES-paths R3/R7, §4a/§12: what the seat's resume needs from the guest's engine. All called on the
    /// member's servicing thread, under this tunnel's lock.
    struct Resume {
        /// One volunteer-resume step with this tunnel's endpoint (the engine ticks its room handle first, so the
        /// volunteer's cookie it ingested is taken): the step (eden_room_m3c_volunteer_resume), or 0. A seat with no
        /// endpoint (a direct one) gets the lane's new endpoint in `fresh` (owned by the caller from there).
        std::function<std::uint32_t(eden_room_m3c_seat*, eden_room_m3b_admission_endpoint*, std::uint64_t now,
                                    eden_room_m3b_admission_endpoint** fresh)>
            volunteer;
        /// End the volunteer resume (the seat's path is back).
        std::function<void()> volunteer_end;
        /// A datagram for the room handle (a volunteer's cookie): true when it took it.
        std::function<bool(const Endpoint& from, const std::uint8_t* data, std::size_t size)> ingest;
        /// The room's other members' tuples a member lane may go through.
        std::function<std::vector<Endpoint>()> members;
        /// A new member lane (eden_room_m3c_member_resume_start on the room handle); null when refused.
        std::function<eden_room_m3c_member_resume*(const Endpoint& member, std::uint64_t now, std::uint8_t* out,
                                                   std::size_t capacity, std::size_t* written)>
            start_lane;
        /// R5: the creator pair's newly proven direct tuple, once (taken), or none.
        std::function<std::optional<Endpoint>()> take_direct;
        /// The seat's member control and its last roster generation.
        std::function<std::pair<const eden_room_m2_control*, std::uint64_t>()> control;
    };

    /// R3: the seat's session (eden_room_m3c_seat_take), owned from here, and the engine's resume calls.
    void SetSeat(eden_room_m3c_seat* seat, Resume resume);

    /// The engine's member control is about to stop (its return to a successor, or its end): the seat's resume ends
    /// here. Waits for a pass or tunnel step under way, then drops the lanes and the engine's calls, so nothing uses
    /// that control afterwards. Call it WITHOUT the engine's lock held (the resume calls take that lock inside this
    /// tunnel's own).
    void EndResume() noexcept;

    bool ServicePass(std::uint64_t now_ms, std::uint64_t unacked_since_ms) noexcept override;


    /// FFI-CHANGES-paths R6: the creator's room endpoints from the record of the room this guest joined (record
    /// order, at most four; empty = none). Its pair with the creator takes them as direct candidates.
    void SetCreatorRoom(std::vector<Endpoint> endpoints) {
        creator_room = std::move(endpoints);
    }
    const std::vector<Endpoint>& CreatorRoom() const {
        return creator_room;
    }

    std::uint32_t PeerIp() const override {
        return room.ip;
    }
    std::uint16_t PeerPort() const override {
        return room.port;
    }
    int Send(std::uintptr_t native, const std::uint8_t* data, std::size_t size) noexcept override;
    void Attached() noexcept override;
    bool AdmitGameCopy(std::size_t bytes) noexcept override {
        return plain.load() || budget.AdmitGame(bytes); // a direct seat on its own path spends no helper's window
    }

    /// Whether this guest came in through a member or a volunteer (its `room` is that helper's tuple). A direct
    /// guest's room is the creator's own tuple, also after its seat moved to a lane.
    bool Carried() const override {
        return carried;
    }

    /// The receive intercept's tunnel step (RawIntercept::on_tunnel): -1 not the tunnel's (no EDRA framing), 0
    /// dropped, 1 opened into `out` as the room's datagram (from the room's address).
    int Tunnel(std::uint32_t ip, std::uint16_t port, const std::uint8_t* data, std::size_t size, std::uint8_t* out,
               std::size_t capacity, std::size_t* written, std::uint32_t* from_ip,
               std::uint16_t* from_port) noexcept;

    /// 0.3.2 volunteering: on each idle pass of the member's servicing thread. For a route through an outside volunteer
    /// the core starts a lease renewal every 28 s and repeats an unanswered one with the same bytes at most twice
    /// (Rulings 1273 A, 1275 A); a member's tunnel has no such lease and the core says so (nothing sent). It sends on
    /// the member's socket as ENet last used it, so it does nothing before the first ENet datagram.
    void Renew() noexcept;

    Counts Count() const;

    /// Test builds only (EDEN_P2P_PLANNED_FIXTURES): while true, the seat's own link is silent: its proofs and member
    /// lanes go nowhere (as on a dead Wi-Fi), the core's state advancing as if they were sent and lost.
    void SetSilentForTest(bool silent) noexcept {
        silent_for_test.store(silent);
    }

private:
    /// The seat's own sends (its proof and member lanes), unless the test silenced them.
    void SendSeatPath(const Endpoint& to, const std::uint8_t* data, std::size_t size);
    std::atomic<bool> silent_for_test{false};
    void Trace(const std::string& line) const {
        if (trace) {
            trace("admission tunnel: " + line);
        }
    }

    mutable std::mutex mutex;
    eden_room_m3b_admission_endpoint* endpoint = nullptr;
    const bool carried;              ///< Came in through a helper (an endpoint from the start).
    std::atomic<bool> plain{false};  ///< F3: a direct seat still on its own first path (no endpoint, no direct proof).
    /// F3: a lane's new endpoint for a seat that had none (a direct one): adopted, and the path is no longer plain.
    void Adopt(eden_room_m3b_admission_endpoint* fresh);
    const Endpoint room;
    std::vector<Endpoint> creator_room; ///< R6: set once, before the pair engine adopts its pairs.
    eden_room_m3c_seat* seat = nullptr; ///< R3: the seat's session (stopped with the tunnel).
    Resume resume;
    bool resuming = false;              ///< The seat's resume is due (its path is lost).
    bool lanes_started = false;         ///< This resume's member lanes went out.
    bool resume_ended = false;          ///< EndResume: the engine's control is gone; no pass resumes any more.
    bool moved = false;                 ///< A member lane's grant moved the seat: resend at the next pass.
    std::optional<Endpoint> direct;     ///< R5: the creator's tuple the room connection rides after its proof.
    std::vector<eden_room_m3c_member_resume*> lanes;
    void EndLanes();
    void EndVolunteer() noexcept; ///< Ruling 1407: the seat's spare volunteer goes, only when the seat ends.
    /// R5: prove `to` for the room connection (one proof; the core refuses another while one is under way).
    void StartDirectProof(const Endpoint& to) noexcept;
    std::function<void(const std::string&)> trace;
    Counts counts;
    bool attached = false;
    bool seal_refused_traced = false;
    /// The member's socket as ENet's last send used it (the tunnel's own socket for the renewal); unset before.
    std::optional<std::uintptr_t> native_socket;
    /// R25: the up direction of the carrier's window (its own lock; never taken under `mutex`'s callers' locks).
    Network::TunnelBudget budget;
};

} // namespace Network::P2P
#endif // EDEN_P2P_MEMBER_ADMISSION
