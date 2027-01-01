// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The swap after a planned hand-over (M3), one member's side, shared by the frontends and the tests. Call it off the
// network threads (it waits for a connection). Room and Member are Network::Room and Network::RoomMember (the
// network module), as in AttachCodeRoomPairs.
//
// Make before break (M3b E2/E3): the member never leaves its old room before it is admitted to the next one. Its
// state stays Joined and IsConnected() true throughout; one ENet host reads the socket and passes the old room's
// datagrams to the member (RoomMember::YieldReads); a shadow member does the admission and CommitNext moves it in.
//
// Successor (its engine's HandOver().leased): the room is restored on the member's own socket while the member still
// holds it. The new room reads that socket at once and diverts the old room's datagrams to the member; the old
// creator is told (EDAE 7, on the old connection) and the socket becomes the room's. The member's seat in the new room
// is joined over loopback on a shadow at its kept address, then committed; the old connection then leaves.
//
// Follower (HandOver().followed): a shadow joins the successor from the same socket (it reads it; the old room's
// datagrams still reach the member) after the engine switched to the follower control. The successor greets it before
// its Join; the Join waits until the member's voting key and its report of the followed lease are queued, and asks for
// its kept address. The successor admits it on its restored seat, whatever the proof field carries. The commit then
// points the engine at the member.
//
// Privacy: nothing here logs an address, port, code or key.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>

#include "network/p2p/hub.h"
#include "network/p2p/pair_engine.h"

namespace Network::P2P {

/// One trace line per swap step with its offset (no identities), through the session's trace when it has one.
inline auto SwapMarker(const SessionOptions& options, const char* role) {
    return [trace = options.trace, role, begun = std::chrono::steady_clock::now()](const char* step,
                                                                                   const std::string& detail = {}) {
        if (trace) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                                  begun)
                                .count();
            trace(std::string{"swap role="} + role + " step=" + step + detail + " ms=" + std::to_string(ms));
        }
    };
}

/// Why a shadow was not admitted (C15), from its own record: its last Error's class (none: no error, e.g. out of
/// time), the join challenges it received and the last one's length, and its channel-0 control (return greetings
/// delivered, others dropped). Classes, counts and lengths only.
template <typename Member>
std::string NotAdmittedDetail(const std::shared_ptr<Member>& next) {
    const auto error = next->GetLastError();
    const auto counts = next->CodeRoomControlCounts();
    return std::string{" error="} + (error ? std::string{Member::ErrorName(*error)} : std::string{"none"}) +
           " challenge=" + std::to_string(counts.challenges) + "/" + std::to_string(counts.challenge_length) +
           " greeting=" + std::to_string(counts.greetings) + " not_greeting=" + std::to_string(counts.not_greeting);
}

inline std::string HandOverDottedIp(std::uint32_t ip) {
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 0xff) + "." +
           std::to_string((ip >> 8) & 0xff) + "." + std::to_string(ip & 0xff);
}

/// A shadow member's admission (RoomMember::PrepareNext): true once Joined, false when refused or out of time.
template <typename Member>
bool WaitAdmitted(const std::shared_ptr<Member>& next, std::chrono::milliseconds limit) {
    const auto until = std::chrono::steady_clock::now() + limit;
    for (;;) {
        const auto state = next->GetState();
        if (state == Member::State::Joined || state == Member::State::Moderator) {
            return true;
        }
        if (state == Member::State::Idle || std::chrono::steady_clock::now() >= until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

/// Successor: returns the new room's hub (also the active hub), or null with `failure` set.
template <typename Room, typename Member>
std::shared_ptr<CodeRoomHub> TakeOverRoom(Room& room, const std::shared_ptr<Member>& member,
                                          const std::shared_ptr<CodeRoomPairs>& pairs, const SessionOptions& options,
                                          std::shared_ptr<StepTimeline> timeline, const std::string& nickname,
                                          Failure& failure) {
    failure = Failure::None;
    if (!member->IsConnected()) {
        failure = Failure::Cancelled;
        return nullptr;
    }
    const auto kept = member->GetFakeIpAddress();
    auto hub = pairs->OpenSuccessor(options, std::move(timeline), member->NativeSocket(), failure);
    if (!hub) {
        return nullptr;
    }
    const auto loan = member->NativeSocket();
    if (loan == AdoptedSocket::Invalid || !room.SetAllowedPeers({{"127.0.0.1", 0}}) ||
        !room.SetCodeRoomGate(hub) || !room.SetRawIntercept(hub->MakeIntercept())) {
        failure = Failure::SocketError;
        return nullptr;
    }
    // E2: the new room reads the socket from its first pass; the old room's datagrams reach the member through the
    // inbox, so the member keeps its connection (and the game its LDN session) until its own commit below.
    const auto mark = SwapMarker(options, "host");
    auto inbox = member->YieldReads();
    mark("yielded");
    if (!inbox || !room.SetReadDivert(inbox)) {
        member->ResumeReads();
        failure = Failure::SocketError;
        return nullptr;
    }
    if (!room.Create("Room by code", "", "", hub->LocalPort(), hub->CreatorPassword(), hub->Capacity(), nickname, {},
                     {}, {}, loan, [&] {
                         if (!pairs->ReportInstalled()) {
                             return AdoptedSocket{};
                         }
                         return member->ReleaseSocket();
                     })) {
        member->ResumeReads(); // nothing took the socket over
        failure = Failure::SocketError;
        return nullptr;
    }
    SetActiveHub(hub);
    mark("room");
    // E3: the member's own seat in the new room is joined on a shadow over loopback, then committed.
    auto next = member->PrepareNext(false);
    if (!next) {
        mark("no_shadow");
        failure = Failure::Cancelled;
        return hub; // the room runs; the member's old connection ends on its own
    }
    next->Join(nickname, "127.0.0.1", hub->LocalPort(), 0, kept, hub->CreatorPassword(), "", {},
               [hub](std::uint16_t port) { return hub->BindCreator(port); });
    mark("connected");
    const bool admitted = WaitAdmitted(next, std::chrono::seconds(5));
    if (admitted) {
        mark("admitted");
    } else {
        mark("not_admitted", NotAdmittedDetail(next));
    }
    if (!admitted || !member->CommitNext()) {
        member->AbortNext();
        failure = Failure::Cancelled;
        mark("aborted");
        return hub;
    }
    mark("committed");
    return hub;
}

/// Follower: true once the Join to the successor is under way (the member's state then tells the outcome).
template <typename Member>
bool ReturnToSuccessor(const std::shared_ptr<Member>& member, const std::shared_ptr<CodeRoomPairs>& pairs,
                       const SessionOptions& options, const std::string& nickname, Failure& failure) {
    failure = Failure::None;
    auto route = pairs->SuccessorRoute();
    if (!route || !member->IsConnected()) {
        failure = Failure::Cancelled;
        return false;
    }
    if (options.allow_loopback && options.test_room_tuple) {
        route = options.test_room_tuple(*route);
    }
    const auto kept = member->GetFakeIpAddress();
    // E2/E3: a shadow joins the successor from the same socket and reads it; the old room's datagrams still reach
    // this member, which stays Joined until the commit.
    const auto mark = SwapMarker(options, "guest");
    auto next = member->PrepareNext(true);
    mark(next ? "yielded" : "no_shadow");
    if (!next) {
        failure = Failure::SocketError;
        return false;
    }
    if (!pairs->PrepareReturn()) {
        member->AbortNext();
        failure = Failure::SocketError;
        return false;
    }
    // The successor admits a returning member by its report on the restored seat; the proof field is unused.
    next->SetCodeRoomProver([](const CodeRoomChallenge&, std::span<const std::uint8_t>) {
        return std::optional<CodeRoomProof>{CodeRoomProof{}};
    });
    next->SetCodeRoomJoinGate(ReturnGate(pairs));
    AttachCodeRoomPairs(next, pairs, *route);
    next->Join(nickname, HandOverDottedIp(route->ip).c_str(), route->port, 0, kept, "", "");
    mark(next->GetState() == Member::State::Joining ? "connected" : "not_connected");
    const bool admitted = WaitAdmitted(next, std::chrono::seconds(10));
    if (admitted) {
        mark("admitted");
    } else {
        mark("not_admitted", NotAdmittedDetail(next));
    }
    if (!admitted || !member->CommitNext([&] { pairs->Bind(MemberSink(member)); })) {
        member->AbortNext();
        failure = Failure::Cancelled;
        mark("aborted");
        return false;
    }
    pairs->SettleReturn();
    mark("committed");
    return true;
}

// --- the frontends' side (Ruling 704) ---------------------------------------------------------------------------
//
// The creator hands the room over from an explicit control ("Hand over room") and, with no scene gate in Eden, also
// automatically when it leaves or closes the room from the frontend. Either way the room service and the creator's
// own member stay up until the successor attached and the staying guests left for it, or 20 s passed; then the room
// closes as before. Guests follow on their own: the successor takes the room over, a follower returns to it.

/// SSC's status texts (its 08:11Z set), the same in every Eden frontend. Each replaces the room-code line while it
/// applies; SSC's hint (7) is in the docs, as Eden shows a button.
enum class HandOverText : std::uint8_t {
    Running,     ///< 1, creator
    Done,        ///< 2, creator
    NotFinished, ///< 3, creator
    NotReady,    ///< 4, creator
    YouHost,     ///< 5, the guest that took the room
    NewHost,     ///< 6, a follower, for three seconds
    NobodyFits,  ///< 3's words, for three seconds: a kept room of a size nobody who stays can host (HandOverPasses)
};

inline const char* HandOverTextOf(HandOverText text) {
    switch (text) {
    case HandOverText::Running:
        return "Handing the room over\u2026 stay in the room";
    case HandOverText::Done:
        return "Room handed over \u00b7 you can leave";
    case HandOverText::NotFinished:
    case HandOverText::NobodyFits:
        return "Hand-over did not finish \u00b7 the room closes when you leave";
    case HandOverText::NotReady:
        return "Not ready to hand over \u00b7 try again in a moment";
    case HandOverText::YouHost:
        return "You host this room now";
    case HandOverText::NewHost:
        return "Room has a new host";
    }
    return "";
}

/// Why a guest's hand-over ended without a successor, in SSC's words for its `p2p succession` line:
/// state (the creator's live snapshot never arrived), change (the removal never committed), split (this member voted
/// for another asker that got no majority; its vote holds it), votes (it asked itself and got no majority), route
/// (nobody it could follow asked: no proved route to every staying guest).
inline const char* SuccessionFailureReason(const CodeRoomPairs::HandOverView& view) {
    if (!view.snapshot && !view.removal_voted) { // the planned flow holds its frozen snapshot apart from `snapshot`
        return "state";
    }
    if (!view.removal_committed) {
        return "change";
    }
    if (view.voted_next) {
        return "split";
    }
    return view.asked ? "votes" : "route";
}

/// A remote close can beat the guest timeout. Local Leave and reuse revoke the visit first.
inline bool UnfinishedSuccession(const CodeRoomPairs::HandOverView& view, bool same_visit) {
    return same_visit && (view.cohort || view.removal_voted) && !view.leased && !view.followed;
}

/// One log line (SSC's events.log wording; no identities) and one status text, on any thread.
using HandOverLog = std::function<void(const std::string&)>;
using HandOverStatus = std::function<void(HandOverText)>;

inline constexpr auto HandOverWindow = std::chrono::seconds(20);

// Before the freeze, bound the precheck from the request. Afterwards use the service thread's
// actual deadline plus one existing precheck poll to observe its verdict, even on a concurrent Leave.
inline auto HandOverWaitLimit(const CodeRoomHub& hub, std::chrono::steady_clock::time_point begun) {
    using namespace std::chrono;
    const auto deadline = hub.PlannedDeadlineMs();
    return deadline ? steady_clock::time_point{milliseconds{deadline}} + milliseconds(20)
                    : begun + HandOverWindow;
}

inline bool KeepAfterConcurrentHandOver(const std::shared_ptr<CodeRoomHub>& hub,
                                       const std::atomic<bool>& running, const std::atomic<bool>& kept) {
    using namespace std::chrono;
    const auto begun = steady_clock::now();
    while (hub && running.load() && hub->Admission() != HubAdmission::Stopped) {
        const auto until = HandOverWaitLimit(*hub, begun);
        const auto now = steady_clock::now();
        if (now >= until) {
            // The service thread can publish cancellation before the status callback returns.
            return hub->HandOver() == HubHandOver::Cancelled;
        }
        std::this_thread::sleep_until((std::min)(until, now + milliseconds(50)));
    }
    return hub && hub->Admission() != HubAdmission::Stopped && kept.load();
}

enum class CreatorHandOver : std::uint8_t {
    NotStarted, ///< Nothing to hand over (no hand-over in this build, a creator alone, or a second time).
    NotReady,   ///< The precheck refused; nothing froze and the room carries on.
    Done,       ///< The successor reported installation. Follower joins are scored separately.
    Failed,     ///< Fenced since the freeze, without a successor in time: the room should close.
    /// The planned flow cancelled before Retire (no direct Leave qualifier, a fallen leg, a roster change, no
    /// reports in time): the room, its members and admission are kept and the creator stays. Its caller decides:
    /// the hand-over control keeps the room; the creator's Leave closes it (LeaveKeepsRoom, R48).
    Cancelled,
};

/// The creator's Leave Room (desktop and Android close workers): whether the room by code stays after the creator's
/// hand-over ended in `result`. R48: never. A creator that clicked Leave leaves; whatever the hand-over ended in, the
/// creator then closes the room for everyone with the normal room-closed notice, as an SSC host does. A hand-over that
/// went through (Done) already moved the room to its successor, so the close ends only the creator's own part. A
/// Cancelled hand-over keeps the room only where nobody asked to leave (the hand-over control, R837 2(c)).
inline bool LeaveKeepsRoom([[maybe_unused]] CreatorHandOver result) {
    return false;
}

/// The creator's hand-over texts while it leaves (the same close workers): nobody could take the room, so it closes;
/// "try again in a moment" is for the hand-over control only.
inline HandOverStatus LeaveStatus(HandOverStatus status) {
    return [show = std::move(status)](HandOverText text) {
        show(text == HandOverText::NotReady ? HandOverText::NotFinished : text);
    };
}

/// Which hand-over HandOverRoom asks for. Production uses the planned flow (R837 2(c)); the M3a leased flow, which
/// ends a room when nobody qualifies, stays only for the tests that cover it.
enum class HandOverFlow : std::uint8_t {
    Planned,
    LeasedTestsOnly,
};

/// Creator: asks for the hand-over and waits until it is done, failed or cancelled, at most the window. Blocks; call
/// it off the GUI and network threads. The caller then leaves and closes the room as before, except after NotReady
/// (it may stay) and Cancelled (the hub kept the room; a Leave still closes it: LeaveKeepsRoom).
template <typename Member>
CreatorHandOver HandOverRoom(const std::shared_ptr<CodeRoomHub>& hub, const std::shared_ptr<Member>& creator,
                             const HandOverLog& log, const HandOverStatus& status,
                             HandOverFlow flow = HandOverFlow::Planned) {
    using namespace std::chrono;
    const auto begun = steady_clock::now();
    const auto members = creator ? creator->GetMemberCount() : 0;
    const bool planned = flow == HandOverFlow::Planned;
    // A build without the verified planned flow has no production hand-over: the leased flow is never its fallback.
    if (planned && (!PlannedAvailable() || !PlannedVerifyAvailable())) {
        return CreatorHandOver::NotStarted;
    }
    if (!hub || members < 2 || !hub->BeginHandOver(planned)) {
        return CreatorHandOver::NotStarted;
    }
    const auto ms = [&] {
        return std::to_string(duration_cast<milliseconds>(steady_clock::now() - begun).count());
    };
    // The service thread prechecks on its next pass.
    while (hub->HandOver() == HubHandOver::Checking && hub->Admission() != HubAdmission::Stopped &&
           steady_clock::now() - begun < HandOverWindow) {
        std::this_thread::sleep_for(milliseconds(20));
    }
    if (hub->HandOver() == HubHandOver::Refused) {
        status(HandOverText::NotReady);
        log("p2p handover state=refused ms=" + ms());
        return CreatorHandOver::NotReady;
    }
    // The creator's own native goodbye goes out at the commit (the hub's FinishRetire), never while this can cancel.
    log("p2p handover begun=1 members=" + std::to_string(members));
    status(HandOverText::Running);
    log("p2p handover state=running ms=" + ms());
    auto last = planned ? HubHandOver::Collecting : HubHandOver::Leasing;
    bool reported = false;
    for (;;) {
        const auto until = HandOverWaitLimit(*hub, begun);
        const auto now = steady_clock::now();
        const auto stage = hub->HandOver();
        if (stage == HubHandOver::Failed || hub->Admission() == HubAdmission::Stopped) {
            break;
        }
        if (stage == HubHandOver::Cancelled) {
            // Before Retire: the hub lifted the freeze and restored admission; the creator keeps hosting.
            status(hub->NobodyFits() ? HandOverText::NobodyFits : HandOverText::NotReady);
            log((now - begun >= HandOverWindow ? "p2p handover state=cancelled at=window ms="
                                              : "p2p handover state=cancelled ms=") + ms());
            return CreatorHandOver::Cancelled;
        }
        last = stage;
        // Progress is the taker's install report alone. Keep the old paths alive for the bounded drain.
        if (stage == HubHandOver::Attached) {
            if (!reported) {
                reported = true;
                status(HandOverText::Done);
                log("p2p handover state=done ms=" + ms());
            }
            if (creator->GetMemberCount() <= 1) {
                break;
            }
        }
        if (now >= until) {
            break;
        }
        std::this_thread::sleep_until((std::min)(until, now + milliseconds(50)));
    }
    if (reported) {
        return CreatorHandOver::Done;
    }
    const char* at = "change";
    switch (last) {
    case HubHandOver::Leasing:
        at = "lease";
        break;
    case HubHandOver::Removed:
        at = "taker";
        break;
    case HubHandOver::Collecting:
    case HubHandOver::Prepared:
        at = "prepare"; // a cancellation that was not confirmed: fenced
        break;
    case HubHandOver::PlannedRetired:
        at = "retired"; // the joint removal or the successor's lease, after Retire
        break;
    default:
        break;
    }
    status(HandOverText::NotFinished);
    log(std::string{"p2p handover state=failed at="} + at + " ms=" + ms());
    return CreatorHandOver::Failed;
}

/// Guest: carries the member through one planned hand-over of its room by code, as the successor or a follower, and
/// returns once it is in the successor's room, the room ended, or the member left. True: it is a guest of the new host,
/// and the next change of the host needs the next call (FollowHandOvers).
template <typename Room, typename Member>
bool FollowHandOver(Room& room, const std::shared_ptr<Member>& member, const std::shared_ptr<CodeRoomPairs>& pairs,
                    const SessionOptions& options, std::shared_ptr<StepTimeline> timeline, const std::string& nickname,
                    const HandOverLog& log, const HandOverStatus& status) {
    using namespace std::chrono;
    const auto in_room = [&] {
        const auto state = member->GetState();
        return state == Member::State::Joined || state == Member::State::Moderator;
    };
    const auto wait = [&](auto done, seconds limit) {
        const auto until = steady_clock::now() + limit;
        while (!done() && steady_clock::now() < until) {
            std::this_thread::sleep_for(milliseconds(50));
        }
        return done();
    };
    const auto current = [&] { return member->OwnsCodeVisit(pairs.get()); };
    if (!pairs || !wait([&] { return current() && in_room(); }, seconds(60))) {
        return false;
    }
    // When this member first saw the creator's cohort (leased flow) or the planned removal (planned flow).
    std::optional<steady_clock::time_point> began;
    const auto ms = [&] {
        return began ? std::to_string(duration_cast<milliseconds>(steady_clock::now() - *began).count())
                     : std::string{"0"};
    };
    while (current() && member->IsConnected()) {
        const auto view = pairs->HandOver();
        if ((view.cohort || view.removal_voted || view.leased || view.followed) && !began) {
            began = steady_clock::now();
        }
        if (view.leased) {
            Failure failure = Failure::None;
            const bool moved = member->SwapCodeVisit(pairs.get(), [&] {
                return TakeOverRoom(room, member, pairs, options, timeline, nickname, failure) != nullptr;
            });
            if (moved && failure == Failure::None && wait(in_room, seconds(5))) {
                status(HandOverText::YouHost);
                log("p2p succession role=host ms=" + ms());
            } else {
                log("p2p succession role=host state=failed reason=room failure=" +
                    std::to_string(static_cast<int>(failure)));
            }
            return false; // the host of the room now: nobody to follow
        }
        if (view.followed) {
            // As the successor leaves this room for its own (the old creator sees it go once it attached), this
            // member leaves from the same tuple; ENet's connect retries cover a successor still creating its room.
            const auto here = member->GetMemberCount();
            wait([&] { return member->GetMemberCount() < here || !member->IsConnected(); }, seconds(3));
            Failure failure = Failure::None;
            const bool moved = member->SwapCodeVisit(pairs.get(), [&] {
                return ReturnToSuccessor(member, pairs, options, nickname, failure);
            });
            if (moved && wait(in_room, seconds(10)) && current()) {
                status(HandOverText::NewHost);
                log("p2p succession role=guest ms=" + ms());
                return true;
            } else {
                log("p2p succession role=guest state=failed reason=return failure=" +
                    std::to_string(static_cast<int>(failure)));
                // C15: the old room is retired; staying on it shows a stale room. Leave it as when a room closes
                // (the frontends' existing lost-connection state), unless the user already moved on.
                member->LeaveCodeVisit(pairs.get(), Member::Error::LostConnection);
            }
            return false;
        }
        if (view.ended) {
            break;
        }
        std::this_thread::sleep_for(milliseconds(50));
    }
    // The creator starts its deadline at freeze, before the guest installs the removal.
    // Score either exit once, even if the retired creator closed before view.ended.
    const auto final_view = pairs->HandOver();
    if (UnfinishedSuccession(final_view, current())) {
        log("p2p succession state=failed reason=" + std::string{SuccessionFailureReason(final_view)} + " ms=" + ms());
    }
    return false;
}

/// Guest: FollowHandOver for the member's whole stay, however often the room changes its host. Blocks; run it on a
/// thread of its own after the Join (the room and the member outlive it).
template <typename Room, typename Member>
void FollowHandOvers(Room& room, const std::shared_ptr<Member>& member, const std::shared_ptr<CodeRoomPairs>& pairs,
                     const SessionOptions& options, const std::shared_ptr<StepTimeline>& timeline,
                     const std::string& nickname, const HandOverLog& log, const HandOverStatus& status) {
    while (FollowHandOver(room, member, pairs, options, timeline, nickname, log, status)) {
    }
}

} // namespace Network::P2P
