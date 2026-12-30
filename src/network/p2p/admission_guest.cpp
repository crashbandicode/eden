// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/admission_guest.h"

#include "eden_room_v3.h"

#ifdef EDEN_P2P_MEMBER_ADMISSION

#include <array>
#include <utility>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include "network/p2p/room_v3_abi.h"

namespace Network::P2P {

namespace {

using RoomAbi::FromAbi;
using RoomAbi::SteadyMs;
using RoomAbi::ToAbi;

/// The tunnel's framing (EDRA v1): anything else is not the tunnel's.
bool IsTunnelFrame(const std::uint8_t* data, std::size_t size) {
    return size >= 5 && std::memcmp(data, "EDRA\x01", 5) == 0;
}

/// One UDP datagram on the member's own socket: the bytes sent, 0 would block, -1 error (enet_socket_send's
/// meaning).
int SendOn(std::uintptr_t native, const Endpoint& to, const std::uint8_t* data, std::size_t size) {
    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(to.ip);
    sin.sin_port = htons(to.port);
#ifdef _WIN32
    const int sent = sendto(static_cast<SOCKET>(native), reinterpret_cast<const char*>(data), static_cast<int>(size),
                            0, reinterpret_cast<const sockaddr*>(&sin), sizeof(sin));
    if (sent < 0) {
        return WSAGetLastError() == WSAEWOULDBLOCK ? 0 : -1;
    }
#else
    const auto sent = sendto(static_cast<int>(native), data, size, 0, reinterpret_cast<const sockaddr*>(&sin),
                             sizeof(sin));
    if (sent < 0) {
        return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
    }
#endif
    return static_cast<int>(sent);
}

} // namespace

AdmissionGuest::AdmissionGuest(eden_room_m3b_admission_endpoint* endpoint_, const Endpoint& room_,
                               std::function<void(const std::string&)> trace_)
    : endpoint{endpoint_}, carried{endpoint_ != nullptr}, room{room_}, trace{std::move(trace_)} {
    plain = endpoint_ == nullptr;
    Trace(carried ? "the room connection runs in a member's tunnel"
                  : "a direct seat's path: plain until it moves (F3)");
}

void AdmissionGuest::Adopt(eden_room_m3b_admission_endpoint* fresh) {
    // Under the tunnel's lock. A carried seat keeps (rebinds) its own endpoint; only a seat that had none takes one.
    if (fresh == nullptr) {
        return;
    }
    if (endpoint != nullptr) {
        eden_room_m3b_admission_endpoint_stop(fresh);
        return;
    }
    endpoint = fresh;
    plain = false;
    Trace("the direct seat's room connection rides a lane now");
}

AdmissionGuest::~AdmissionGuest() {
    std::lock_guard lock{mutex};
    EndLanes();
    EndVolunteer();
    eden_room_m3c_seat_stop(seat);
    seat = nullptr;
    eden_room_m3b_admission_endpoint_stop(endpoint);
    endpoint = nullptr;
}

void AdmissionGuest::SetSeat(eden_room_m3c_seat* seat_, Resume resume_) {
    std::lock_guard lock{mutex};
    if (seat != nullptr) {
        EndVolunteer(); // the old seat ends: its spare volunteer goes with it
    }
    eden_room_m3c_seat_stop(seat);
    seat = seat_;
    resume = std::move(resume_);
}

void AdmissionGuest::StartDirectProof(const Endpoint& to) noexcept {
    // Under the tunnel's lock (ServicePass).
    if (seat == nullptr || !native_socket || direct == to) {
        return;
    }
    std::array<std::uint8_t, EDEN_ROOM_M3C_SEAT_REPLY_MAX> out{};
    std::size_t written = 0;
    if (eden_room_m3c_seat_start_direct_proof(seat, ToAbi(to), SteadyMs(), out.data(), out.size(), &written) ==
        EDEN_DHT_OK) {
        SendSeatPath(to, out.data(), written);
        Trace("proving the creator pair's direct tuple for the room connection");
    }
}

void AdmissionGuest::SendSeatPath(const Endpoint& to, const std::uint8_t* data, std::size_t size) {
    // Under the tunnel's lock, with native_socket set.
#ifdef EDEN_P2P_PLANNED_FIXTURES
    if (silent_for_test.load()) {
        return;
    }
#endif
    (void)SendOn(*native_socket, to, data, size);
}

void AdmissionGuest::EndLanes() {
    for (auto* lane : lanes) {
        eden_room_m3c_member_resume_stop(lane);
    }
    lanes.clear();
}

/// Ruling 1407: only when the seat ends (never when its path comes back): the core drops the seat's spare volunteer.
void AdmissionGuest::EndVolunteer() noexcept {
    if (resume.volunteer_end) {
        resume.volunteer_end();
    }
}

void AdmissionGuest::EndResume() noexcept {
    // The resume calls hand out the engine's member control as a plain pointer, used after the engine's lock is
    // released (the pass and the tunnel step, both under this lock). Taking this lock waits for one under way; after
    // it no call is left that could use a control the engine then stops.
    std::lock_guard lock{mutex};
    EndLanes();
    EndVolunteer();
    resume = {};
    resuming = false;
    lanes_started = false;
    resume_ended = true;
}

bool AdmissionGuest::ServicePass(std::uint64_t now, std::uint64_t unacked_since) noexcept {
    std::lock_guard lock{mutex};
    if (seat == nullptr || resume_ended || (endpoint == nullptr && !plain) || !attached) {
        return false;
    }
    // R3: one pass call: the transport's unacknowledged time in; a proof step to resend and resume_due out.
    std::array<std::uint8_t, EDEN_ROOM_M3C_LANE_WIRE_MAX> out{};
    eden_room_m3c_seat_pass_result pass{};
    if (eden_room_m3c_seat_pass(seat, now, unacked_since != 0 ? &unacked_since : nullptr, out.data(), out.size(),
                                &pass) != EDEN_DHT_OK) {
        return false;
    }
    if (pass.send_len != 0 && native_socket) {
        SendSeatPath(FromAbi(pass.send_to), out.data(), static_cast<std::size_t>(pass.send_len));
    }
    bool resend = std::exchange(moved, false);
    // R5: the creator pair went direct: prove that tuple for the room connection.
    if (resume.take_direct) {
        if (const auto to = resume.take_direct()) {
            StartDirectProof(*to);
        }
    }
    // Ruling 1407: the seat's own volunteer, on EVERY pass while seated. Outside a due resume the core keeps one spare
    // volunteer warm and never moves the seat; once the resume is due it takes that spare at once.
    const auto volunteer_pass = [&] {
        if (!resume.volunteer) {
            return;
        }
        eden_room_m3b_admission_endpoint* fresh = nullptr;
        const auto step = resume.volunteer(seat, endpoint, now, &fresh);
        Adopt(fresh);
        if (step == 2 || step == 3) {
            Trace("resumed through a volunteer's lane");
            resend = true;
        }
    };
    if (pass.resume_due == 0) {
        if (resuming) {
            resuming = false;
            lanes_started = false;
            EndLanes(); // the spare volunteer stays (Ruling 1407): resume_end only when the seat ends
            Trace("the seat's path is back");
        }
        volunteer_pass();
        return resend;
    }
    if (!resuming) {
        resuming = true;
        Trace("the seat's path is lost: resuming through the room's lanes");
    }
    // §12 direct first (as SSC): a proof of the creator's own tuple, no helper's bytes. A direct seat proves the room's
    // tuple it joined by (a new address of its own moves the path); a carried one the creator's room endpoints from its
    // join's record (R6). The pass resends its steps; co9: asked on every pass while the resume is due, the core
    // refuses while one is under way and takes a fresh one after its give-up (1 s).
    if (!carried) {
        StartDirectProof(room);
    } else if (!creator_room.empty()) {
        StartDirectProof(creator_room.front());
    }
    // §4a: the seat's own volunteer (its warm spare first), one flight at a time.
    volunteer_pass();
    // §12: one lane through each other member per round; each pass repeats a step when due.
    if (!lanes_started && resume.members && resume.start_lane && native_socket) {
        const auto members = resume.members();
        for (const auto& member : members) {
            std::size_t written = 0;
            if (auto* lane = resume.start_lane(member, now, out.data(), out.size(), &written); lane != nullptr) {
                lanes.push_back(lane);
                SendSeatPath(member, out.data(), written);
            }
        }
        // Started once a lane went out: a stall right after the join (no member pair known yet) tries again on the
        // next pass instead of leaving this stall without any member lane.
        lanes_started = !lanes.empty();
        if (lanes_started) {
            Trace("member lanes started: " + std::to_string(lanes.size()) + " of " + std::to_string(members.size()));
        }
    }
    for (auto it = lanes.begin(); it != lanes.end();) {
        eden_dht_endpoint to{};
        std::size_t written = 0;
        std::uint32_t given_up = 0;
        if (eden_room_m3c_member_resume_pass(*it, now, out.data(), out.size(), &to, &written, &given_up) !=
                EDEN_DHT_OK ||
            given_up != 0) {
            eden_room_m3c_member_resume_stop(*it);
            it = lanes.erase(it);
            continue;
        }
        if (written != 0 && native_socket) {
            SendSeatPath(FromAbi(to), out.data(), written);
        }
        ++it;
    }
    if (lanes.empty()) {
        lanes_started = false; // co9: every lane gave up (1 s): the next pass asks the members again, fresh routes
    }
    return resend;
}

int AdmissionGuest::Send(std::uintptr_t native, const std::uint8_t* data, std::size_t size) noexcept {
    std::array<std::uint8_t, EDEN_ROOM_M3B_ADMISSION_WIRE_MAX> wire;
    eden_dht_endpoint target{};
    std::size_t written = 0;
    {
        std::lock_guard lock{mutex};
        native_socket = native;
        if (plain && !direct) {
            // F3: a direct seat on its own first path: ENet's datagram goes as it always did.
            native_socket = native;
            return SendOn(native, room, data, size);
        }
        if (direct && seat != nullptr) {
            // R5: the room connection rides the seat's own proven path to the creator.
            if (eden_room_m3c_seat_seal(seat, SteadyMs(), data, size, wire.data(), wire.size(), &written) !=
                    EDEN_DHT_OK ||
                written == 0) {
                ++counts.seal_refused;
                return 0;
            }
            target = ToAbi(*direct);
        } else
        // The core refuses anything above its 1,024 B datagram limit before copying it.
        if (endpoint == nullptr ||
            eden_room_m3b_admission_endpoint_seal(endpoint, SteadyMs(), data, size, wire.data(), wire.size(), &target,
                                                  &written) != EDEN_DHT_OK ||
            written == 0 || written > wire.size()) {
            ++counts.seal_refused;
            if (!seal_refused_traced) {
                seal_refused_traced = true;
                Trace("a datagram was not sealed (counted; ENet resends reliable data)");
            }
            return 0; // not sent: ENet treats it as lost
        }
        ++counts.sealed;
    }
    const int sent = SendOn(native, FromAbi(target), wire.data(), written);
    if (sent == static_cast<int>(written)) {
        budget.Sent(written); // the carrier charges it to this direction's window
    }
    std::lock_guard lock{mutex};
    if (sent == static_cast<int>(written)) {
        ++counts.sent;
        counts.sent_bytes += written;
        return static_cast<int>(size); // ENet counts its own datagram as sent
    }
    ++counts.send_failed;
    return sent < 0 ? -1 : 0;
}

void AdmissionGuest::Attached() noexcept {
    std::lock_guard lock{mutex};
    if (attached) {
        return; // the one-time transition (R1267 rule 3)
    }
    if (endpoint == nullptr) {
        attached = plain; // F3: a direct seat's path has no endpoint to attach
        return;
    }
    attached = true;
    const auto rc = eden_room_m3b_admission_endpoint_attached(endpoint, SteadyMs());
    counts.attached = rc == EDEN_DHT_OK ? 1 : 0;
    Trace(rc == EDEN_DHT_OK ? "attached" : "attach refused rc=" + std::to_string(rc));
}

int AdmissionGuest::Tunnel(std::uint32_t ip, std::uint16_t port, const std::uint8_t* data, std::size_t size,
                           std::uint8_t* out, std::size_t capacity, std::size_t* written, std::uint32_t* from_ip,
                           std::uint16_t* from_port) noexcept {
    if (size >= 4 && (std::memcmp(data, "SEA1", 4) == 0 || std::memcmp(data, "SEC1", 4) == 0 ||
                      std::memcmp(data, "SEH1", 4) == 0)) {
        // R5: the seat's own path to the creator: a proof step (answered here) or the creator's sealed room traffic.
        std::lock_guard lock{mutex};
        if (seat == nullptr) {
            return 0;
        }
        std::uint32_t kind = 0;
        std::size_t len = 0;
        const Endpoint from{ip, port};
        if (eden_room_m3c_seat_inbound(seat, ToAbi(from), SteadyMs(), data, size, out, capacity, &kind, &len) !=
            EDEN_DHT_OK) {
            return 0;
        }
        if (kind == 1) {
            if (native_socket) {
                SendSeatPath(from, out, len);
            }
            return 0;
        }
        if (kind == 3 && !direct) {
            direct = from;
            moved = true; // co9: as after a lane's resume, ENet resends its pending reliable data at once
            Trace("the room connection rides its own path to the creator");
        }
        *written = len;
        *from_ip = room.ip;
        *from_port = room.port;
        return 1;
    }
    if (!IsTunnelFrame(data, size)) {
        return -1;
    }
    std::lock_guard lock{mutex};
    counts.received_bytes += size;
    if (seat != nullptr) {
        // §12/§4a: while the seat resumes, a member lane's answer; while seated (Ruling 1407: its spare is kept warm
        // outside a resume too), a volunteer's cookie for the room handle.
        const Endpoint from{ip, port};
        if (resuming && !lanes.empty() && resume.control) {
            const auto [control, generation] = resume.control();
            std::array<std::uint8_t, EDEN_ROOM_M3C_LANE_WIRE_MAX> reply{};
            for (auto* lane : lanes) {
                std::size_t reply_len = 0;
                std::uint32_t step = 0;
                eden_room_m3b_admission_endpoint* fresh = nullptr;
                if (eden_room_m3c_member_resume_receive(lane, seat, endpoint, control, generation, ToAbi(from),
                                                        SteadyMs(), data, size, reply.data(), reply.size(),
                                                        &reply_len, &step, &fresh) != EDEN_DHT_OK) {
                    continue;
                }
                Adopt(fresh); // a carried seat keeps (rebinds) its own endpoint; a direct one takes the lane's
                if (step == 4 && native_socket) {
                    SendSeatPath(from, reply.data(), reply_len);
                } else if (step == 2 || step == 3) {
                    moved = true;
                    EndLanes();
                    Trace("resumed through a member's lane");
                }
                return 0;
            }
        }
        // A volunteer's cookie: EDRA header and tail only (kind 2).
        if (size == 64 && data[5] == 2 && resume.ingest && resume.ingest(from, data, size)) {
            return 0;
        }
    }
    if (endpoint == nullptr) {
        // F3: a direct seat on its plain path has no tunnel: any other EDRA (e.g. a newcomer's Hello to this member as
        // a carrier) is not this path's and goes on as before.
        counts.received_bytes -= size;
        return -1;
    }
#ifdef EDEN_P2P_VOLUNTEER
    // 0.3.2: an outside route's lease acknowledgement is typed control, never ENet's (consumed here either way when
    // it opens; one that does not open goes on to the ordinary open, which drops it if it is nothing of the tunnel's).
    if (endpoint != nullptr && size == EDEN_ROOM_M3B_VOLUNTEER_RENEWAL_WIRE &&
        eden_room_m3b_admission_endpoint_open_volunteer_renewal(endpoint, SteadyMs(), ToAbi(Endpoint{ip, port}), data,
                                                                size) == EDEN_DHT_OK) {
        ++counts.renewal_acks;
        return 0;
    }
#endif
    std::size_t opened = 0;
    // R1267 rule 1: no result is also a forged, repeated or foreign datagram: dropped, never the end of the
    // connection. The source is the datagram's actual receive source.
    if (endpoint == nullptr ||
        eden_room_m3b_admission_endpoint_open(endpoint, SteadyMs(), ToAbi(Endpoint{ip, port}), data, size, out,
                                              capacity, &opened) != EDEN_DHT_OK ||
        opened == 0 || opened > capacity) {
        ++counts.open_dropped;
        return 0;
    }
    ++counts.opened;
    *written = opened;
    *from_ip = room.ip;
    *from_port = room.port;
    return 1;
}

void AdmissionGuest::Renew() noexcept {
#ifdef EDEN_P2P_VOLUNTEER
    std::array<std::uint8_t, EDEN_ROOM_M3B_VOLUNTEER_RENEWAL_WIRE> wire{};
    eden_dht_endpoint target{};
    std::size_t written = 0;
    std::uintptr_t socket = 0;
    {
        std::lock_guard lock{mutex};
        if (endpoint == nullptr || !attached || !native_socket) {
            return;
        }
        socket = *native_socket;
        // Opportunity on every pass: the core opens a renewal only once 28 s passed since the last one and otherwise
        // repeats an unanswered one after its 2 s query timeout, at most twice.
        const auto rc = eden_room_m3b_admission_endpoint_seal_volunteer_renewal(endpoint, SteadyMs(), 1, wire.data(),
                                                                                wire.size(), &target, &written);
        if (rc == EDEN_ROOM_V3_NO_RESULT) {
            return; // nothing due, or a member's tunnel (no outside lease)
        }
        if (rc != EDEN_DHT_OK || written == 0 || written > wire.size()) {
            ++counts.renewal_refused;
            return;
        }
    }
    const int sent = SendOn(socket, FromAbi(target), wire.data(), written);
    if (sent == static_cast<int>(written)) {
        budget.Sent(written); // the volunteer charges a renewal to the same window
    }
    std::lock_guard lock{mutex};
    if (sent == static_cast<int>(written)) {
        ++counts.renewals_sent;
    } else {
        ++counts.renewal_send_failed;
    }
#endif
}

AdmissionGuest::Counts AdmissionGuest::Count() const {
    const auto game = budget.Count();
    std::lock_guard lock{mutex};
    auto out = counts;
    out.game_admitted = game.game_admitted;
    out.game_dropped = game.game_dropped;
    out.game_dropped_bytes = game.game_dropped_bytes;
    out.window_peak = game.window_peak;
    return out;
}

} // namespace Network::P2P

#endif // EDEN_P2P_MEMBER_ADMISSION
