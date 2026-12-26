// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// M3b part 3b: the make-before-break stage (network/p2p/stage_3b.h) with host seams in place of the adapter: each
// pair drains with an offer and an acknowledgement each way, each leg's shadow confirms a phase once both ends'
// frames went through with the same boundary. The carrier delivers a member's frames in order and can refuse.

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "network/p2p/stage_3b.h"

namespace {

using namespace Network::P2P::M3b;

constexpr Id A{1};
constexpr Id B{2};
constexpr Id C{3}; // the candidate

/// One pair end's drain: our offer, the peer's acknowledgement of it, and our acknowledgement of the peer's offer.
struct PairEnd {
    bool live = true;
    bool began = false;
    bool offer_queued = false;
    bool peer_offer = false;
    bool ack_queued = false;
    bool acked = false;
    bool cancelled = false;
    bool installed = false;
    int frames = 0; ///< Frame calls that produced bytes.
    std::vector<Bytes> queued;
};

struct KeepLog {
    std::map<Id, PairEnd> ends;
    std::vector<Id> removed;
    bool refuse_install = false;
};

Bytes Marker(std::uint8_t kind, std::uint8_t n) {
    Bytes out(DrainSealed, n);
    out[0] = kind; // 0x0F offer, 0xAC acknowledgement
    return out;
}

class FakeKeep final : public Keep {
public:
    FakeKeep(std::shared_ptr<KeepLog> log_, std::uint8_t self_) : log{std::move(log_)}, self{self_} {}

    bool Has(const Id& m) const override {
        const auto it = log->ends.find(m);
        return it != log->ends.end() && it->second.live;
    }
    bool Begin(const Id& m) override {
        log->ends[m].began = true;
        return true;
    }
    std::optional<Bytes> Frame(const Id& m) override {
        auto& e = log->ends[m];
        if (!e.began) {
            return std::nullopt;
        }
        std::optional<Bytes> out;
        if (!e.offer_queued) {
            out = Marker(0x0F, self);
        } else if (e.peer_offer && !e.ack_queued) {
            out = Marker(0xAC, self);
        }
        if (out) {
            ++e.frames;
        }
        return out;
    }
    bool Queued(const Id& m, std::span<const std::uint8_t> sent) override {
        auto& e = log->ends[m];
        e.queued.emplace_back(sent.begin(), sent.end());
        if (sent[0] == 0x0F) {
            e.offer_queued = true;
        } else {
            e.ack_queued = true;
        }
        return true;
    }
    bool Receive(const Id& m, std::span<const std::uint8_t> wire) override {
        auto& e = log->ends[m];
        if (wire.size() != DrainSealed) {
            return false;
        }
        if (wire[0] == 0x0F) {
            e.peer_offer = true;
        } else if (wire[0] == 0xAC && e.offer_queued) {
            e.acked = true;
        } else {
            return false;
        }
        return true;
    }
    bool Drained(const Id& m) const override {
        const auto it = log->ends.find(m);
        return it != log->ends.end() && it->second.acked && it->second.ack_queued;
    }
    bool Cancel(const Id& m) override {
        auto& e = log->ends[m];
        e = PairEnd{};
        e.cancelled = true;
        return true;
    }
    bool Install(const Id& m) override {
        if (log->refuse_install) {
            return false;
        }
        log->ends[m].installed = true;
        return true;
    }
    void Remove(const Id& m) override {
        log->removed.push_back(m);
        log->ends[m].live = false;
    }
    std::optional<Boundary> BoundaryOf(std::span<const Id> members) const override {
        // Both ends of a pair compute the same boundary (the pair, not the end).
        Boundary b{};
        for (const auto& m : members) {
            b[0] ^= static_cast<std::uint8_t>(self ^ m[0]);
            ++b[1];
        }
        return b;
    }

private:
    std::shared_ptr<KeepLog> log;
    std::uint8_t self;
};

struct LegLog {
    std::array<bool, 2> sent{};
    std::array<bool, 2> opened{};
    std::array<int, 2> sealed{};
    std::array<std::optional<Boundary>, 2> boundary{};
};

class FakeLeg final : public Leg {
public:
    explicit FakeLeg(std::shared_ptr<LegLog> log_) : log{std::move(log_)} {}
    std::optional<Bytes> Seal(Phase phase, const Boundary& at) override {
        auto& slot = log->boundary[Index(phase)];
        if (slot && *slot != at) {
            return std::nullopt;
        }
        slot = at;
        ++log->sealed[Index(phase)];
        Bytes out(ShadowFrame, 0);
        out[0] = static_cast<std::uint8_t>(phase);
        out[1] = at[0];
        out[2] = at[1];
        return out;
    }
    bool Queued(Phase phase) override {
        log->sent[Index(phase)] = true;
        return true;
    }
    bool Open(Phase phase, const Boundary& at, std::span<const std::uint8_t> frame) override {
        // Both ends bind the same boundary: the leg's one shared pair.
        if (frame.size() != ShadowFrame || frame[0] != static_cast<std::uint8_t>(phase) || frame[1] != at[0] ||
            frame[2] != at[1]) {
            return false;
        }
        log->opened[Index(phase)] = true;
        return true;
    }
    bool Confirmed(Phase phase) const override {
        return log->sent[Index(phase)] && log->opened[Index(phase)];
    }

private:
    static std::size_t Index(Phase phase) {
        return phase == Phase::Ready ? 0 : 1;
    }
    std::shared_ptr<LegLog> log;
};

struct Member {
    Id id{};
    std::shared_ptr<KeepLog> keep = std::make_shared<KeepLog>();
    std::map<Id, std::shared_ptr<LegLog>> legs;
    std::unique_ptr<Stage> stage;
    std::vector<std::pair<Id, std::uint8_t>> sent; ///< (to, tag) in the carrier's order
    bool installed_all = false;
    std::optional<Boundary> report;
};

/// A room of three survivors: followers A and B, candidate C. Every pair survives; A-B drains through C.
struct Room {
    std::array<Member, 3> m;
    int refuse = 0; ///< The next n sends are refused (backpressure).
    std::deque<std::pair<Id, std::pair<Id, Bytes>>> wire; ///< (to, (from, frame)) in order

    explicit Room(bool with_leg_pair = true) {
        m[0].id = A;
        m[1].id = B;
        m[2].id = C;
        for (auto& member : m) {
            for (const auto& other : m) {
                if (other.id != member.id) {
                    member.keep->ends[other.id] = PairEnd{};
                }
            }
        }
        for (int i = 0; i < 2; ++i) {
            auto leg_log = std::make_shared<LegLog>();
            m[i].legs[C] = leg_log;
            std::vector<std::pair<Id, std::unique_ptr<Leg>>> legs;
            legs.emplace_back(C, std::make_unique<FakeLeg>(leg_log));
            std::vector<Stage::PairSpec> pairs{{C, false}, {i == 0 ? B : A, true}};
            if (!with_leg_pair) {
                pairs.erase(pairs.begin());
            }
            m[i].stage = std::make_unique<Stage>(std::move(legs),
                                                 std::make_unique<FakeKeep>(m[i].keep, m[i].id[0]), pairs);
        }
        std::vector<std::pair<Id, std::unique_ptr<Leg>>> legs;
        for (const Id& f : {A, B}) {
            auto leg_log = std::make_shared<LegLog>();
            m[2].legs[f] = leg_log;
            legs.emplace_back(f, std::make_unique<FakeLeg>(leg_log));
        }
        const std::vector<Stage::PairSpec> pairs{{A, false}, {B, false}};
        m[2].stage = std::make_unique<Stage>(std::move(legs), std::make_unique<FakeKeep>(m[2].keep, 3), pairs);
    }

    Member& Of(const Id& id) {
        return *std::find_if(m.begin(), m.end(), [&](const Member& x) { return x.id == id; });
    }

    Send SenderOf(Member& from) {
        return [this, &from](const Carrier& carrier, std::span<const std::uint8_t> frame) {
            if (refuse > 0) {
                --refuse;
                return false;
            }
            from.sent.emplace_back(carrier.to, frame[0]);
            wire.emplace_back(carrier.to, std::pair{from.id, Bytes(frame.begin(), frame.end())});
            return true;
        };
    }

    /// The receiving end, as the pair engine does: a leg's peer gets the leg boundary once drained.
    void Deliver() {
        while (!wire.empty()) {
            auto [to, item] = std::move(wire.front());
            wire.pop_front();
            auto& [from, frame] = item;
            Member& r = Of(to);
            std::optional<Boundary> at;
            if (r.stage->HasLeg(from)) {
                bool incomplete = false;
                at = r.stage->LegBoundary(from, incomplete);
            }
            if (!r.stage->Retired()) {
                (void)r.stage->Start();
            }
            (void)r.stage->Heard(from, frame, at);
        }
    }

    /// One worker pass for each member (SSC carry): start, pump, and once drained, Installed on the legs and the
    /// report boundary.
    void Pass() {
        for (auto& member : m) {
            Stage& s = *member.stage;
            if (s.Retired() || !s.Start()) {
                continue;
            }
            const Send send = SenderOf(member);
            if (!s.Pump(send)) {
                (void)s.Decline();
                continue;
            }
            if (s.reported || !s.Drained()) {
                continue;
            }
            bool incomplete = false;
            const auto all = s.ReportBoundary(incomplete);
            if (incomplete) {
                (void)s.Decline();
                continue;
            }
            if (!all) {
                continue;
            }
            if (s.Install(send, incomplete)) {
                member.report = all;
                s.reported = true;
            }
        }
        Deliver();
    }

    bool AllReported() const {
        return std::all_of(m.begin(), m.end(), [](const Member& x) { return x.stage->reported; });
    }
};

} // namespace

TEST_CASE("M3b stage: three survivors drain, exchange Ready, then Installed, report and commit", "[p2p][m3b][stage]") {
    Room room;
    for (int i = 0; i < 20 && !room.AllReported(); ++i) {
        room.Pass();
    }
    REQUIRE(room.AllReported());
    for (int i = 0; i < 5; ++i) {
        room.Pass(); // the last Installed frames arrive
    }
    for (auto& member : room.m) {
        INFO("member " << int(member.id[0]));
        CHECK(member.stage->Drained());
        CHECK(member.stage->Confirmed());
        REQUIRE(member.report.has_value());
        CHECK((*member.report)[1] == 2); // the report boundary covers both of its pairs
        for (auto& [other, end] : member.keep->ends) {
            CHECK(end.began);
            // Every drain frame was queued exactly as sealed: one offer and one acknowledgement.
            REQUIRE(end.queued.size() == 2);
            CHECK(end.frames == 2);
        }
        // Order: every Ready after this member's drain frames to that leg's peer, and Installed after Ready.
        for (const auto& [peer, leg] : member.legs) {
            const auto ready = std::find(member.sent.begin(), member.sent.end(), std::pair{peer, LegReady});
            const auto installed = std::find(member.sent.begin(), member.sent.end(), std::pair{peer, LegInstalled});
            REQUIRE(ready != member.sent.end());
            REQUIRE(installed != member.sent.end());
            CHECK(ready < installed);
            const auto last_drain =
                std::find(member.sent.rbegin(), member.sent.rend(), std::pair{peer, Drain}).base();
            CHECK(last_drain <= ready);
            CHECK(leg->sealed[0] == 1); // sealed once
            CHECK(leg->sealed[1] == 1);
        }
    }
    // A follower's pair with the other follower went through the candidate (Relay), never on its leg.
    const auto& a = room.Of(A);
    CHECK(std::count(a.sent.begin(), a.sent.end(), std::pair{B, Drain}) == 2);
    // Retire after the report, then commit: every pair moves into the next term.
    for (auto& member : room.m) {
        CHECK(member.stage->Retire(true));
        CHECK(member.stage->Commit());
        CHECK_FALSE(member.stage->Commit()); // once
        for (auto& [other, end] : member.keep->ends) {
            CHECK(end.installed);
        }
        CHECK_FALSE(member.stage->Draining(member.id == A ? B : A));
    }
    // After the retirement a drain frame is late and refused.
    CHECK_FALSE(room.Of(A).stage->Heard(C, Bytes(1 + DrainSealed, Drain), std::nullopt));
}

TEST_CASE("M3b stage: a refused frame is offered again exactly as sealed", "[p2p][m3b][stage]") {
    Room room;
    room.refuse = 7;
    for (int i = 0; i < 30 && !room.AllReported(); ++i) {
        room.Pass();
        if (i % 3 == 0) {
            room.refuse = 1;
        }
    }
    REQUIRE(room.AllReported());
    for (auto& member : room.m) {
        for (auto& [other, end] : member.keep->ends) {
            CHECK(end.frames == 2); // each frame sealed once despite refusals
            REQUIRE(end.queued.size() == 2);
            CHECK(end.queued[0] == Marker(0x0F, member.id[0]));
            CHECK(end.queued[1] == Marker(0xAC, member.id[0]));
        }
        for (const auto& [peer, leg] : member.legs) {
            CHECK(leg->sealed[0] == 1);
        }
    }
}

TEST_CASE("M3b stage: a peer's Ready before our drain is kept once and opened with our boundary",
          "[p2p][m3b][stage]") {
    Room room;
    Stage& a = *room.Of(A).stage;
    REQUIRE(a.Start());
    // C's Ready arrives before A drained its pair with C: kept, not opened.
    Bytes ready(1 + ShadowFrame, 0);
    ready[0] = LegReady;
    ready[1] = static_cast<std::uint8_t>(Phase::Ready);
    ready[2] = static_cast<std::uint8_t>(A[0] ^ C[0]);
    ready[3] = 1;
    bool incomplete = false;
    CHECK_FALSE(a.LegBoundary(C, incomplete).has_value());
    CHECK_FALSE(incomplete);
    CHECK(a.Heard(C, ready, std::nullopt));
    CHECK_FALSE(room.Of(A).legs[C]->opened[0]);
    for (int i = 0; i < 20 && !room.AllReported(); ++i) {
        room.Pass();
    }
    CHECK(room.Of(A).legs[C]->opened[0]);
}

TEST_CASE("M3b stage: an inventory without the leg's pair declines once, before anything is sent on the leg",
          "[p2p][m3b][stage]") {
    Room room{false}; // followers keep no pair with the candidate they have a leg to
    for (int i = 0; i < 10; ++i) {
        room.Pass();
    }
    for (int i = 0; i < 2; ++i) {
        Member& f = room.m[i];
        CHECK(f.stage->Declined());
        CHECK_FALSE(f.stage->reported);
        CHECK(std::none_of(f.sent.begin(), f.sent.end(),
                           [](const auto& s) { return s.second == LegReady || s.second == LegInstalled; }));
        // Every begun pair went back to its old term; nothing starts again.
        for (auto& [other, end] : f.keep->ends) {
            CHECK_FALSE(end.began);
        }
        CHECK_FALSE(f.stage->Start());
        CHECK_FALSE(f.stage->Decline());
    }
}

TEST_CASE("M3b stage: cancel before Retire keeps the old term; Retire needs the report", "[p2p][m3b][stage]") {
    Room room;
    room.Pass();
    Stage& a = *room.Of(A).stage;
    CHECK(a.Draining(B));
    CHECK_FALSE(a.Retire(true)); // nothing reported yet: never fenced
    a.Cancel();
    CHECK_FALSE(a.Draining(B));
    CHECK(room.Of(A).keep->ends[B].cancelled);
    CHECK(room.Of(A).keep->ends[C].cancelled);
    CHECK_FALSE(a.Commit());
}

TEST_CASE("M3b stage: a verified Retire fences even when retention fails", "[p2p][m3b][stage]") {
    Room room;
    for (int i = 0; i < 20 && !room.AllReported(); ++i) {
        room.Pass();
    }
    REQUIRE(room.AllReported());
    Member& a = room.Of(A);
    CHECK_FALSE(a.stage->Retire(false));
    REQUIRE(a.stage->Retired());
    a.stage->Cancel();
    CHECK_FALSE(a.keep->ends[B].cancelled);
    CHECK_FALSE(a.stage->Retire(true));
    CHECK_FALSE(a.stage->Commit());
    CHECK(a.stage->KeepData().size() == 2);
    CHECK_FALSE(a.keep->ends[B].installed);
    CHECK_FALSE(a.stage->Draining(B));
}

TEST_CASE("M3b stage: a member that left is revoked; a pair the retained set refuses uses the room route",
          "[p2p][m3b][stage]") {
    Room room;
    for (int i = 0; i < 20 && !room.AllReported(); ++i) {
        room.Pass();
    }
    REQUIRE(room.AllReported());
    Member& c = room.Of(C);
    c.keep->refuse_install = true;
    CHECK(c.stage->Retire(true));
    const auto lost = c.stage->KeepData();
    CHECK(lost.size() == 2);
    CHECK(c.stage->committed);
    CHECK(c.stage->KeepData().empty()); // once
    Member& a = room.Of(A);
    a.stage->Removed(B);
    CHECK(a.keep->removed == std::vector<Id>{B});
    CHECK_FALSE(a.stage->Heard(B, Bytes(1 + DrainSealed, Drain), std::nullopt));
}
