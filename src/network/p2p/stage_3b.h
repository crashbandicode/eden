// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// M3b part 3b (R787): make-before-break for the members that stay when the incumbent hands its room over with
// members that follow. Each follower proves a replacement leg (a shadow control) to the candidate on the standby
// transport (network/standby_leg.h), every surviving pair drains its old delivery prefix on that carrier, and only
// then does the member tell the incumbent it is installed (EDAE 13). The drained pairs are installed into the
// retained set only after the incumbent's verified Retire, so a cancelled attempt leaves every pair as it was.
//
// A port of SSC retain.rs (860e1e3) Stage: the same order, the same refusals. The adapter does every check; its
// objects are reached through two seams, Leg (one eden_room_m3b_shadow) and Keep (the retained set and each pair's
// drain calls, by member), so the host tests can supply their own. Header only, no adapter types.
//
// Frames handed to the carrier: [tag][sealed], tag LegReady / LegInstalled (a shadow frame, ShadowFrame bytes) or
// Drain (a pair marker, DrainSealed bytes). A sealed frame the carrier did not take is offered again as it is, never
// resealed; `*_queued` runs once, when the carrier's reliable queue took it.
//
// Privacy: nothing here logs an identity, an address or a key.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace Network::P2P::M3b {

using Id = std::array<std::uint8_t, 16>;
using Boundary = std::array<std::uint8_t, 32>;
using Bytes = std::vector<std::uint8_t>;

inline constexpr std::uint8_t LegReady = 1;
inline constexpr std::uint8_t LegInstalled = 2;
inline constexpr std::uint8_t Drain = 3;
/// A pair's sealed drain offer or acknowledgement (EDEN_ROOM_M3B_PAIR_MARKER_LEN).
inline constexpr std::size_t DrainSealed = 64;
/// A sealed shadow frame (EDEN_ROOM_M3B_SHADOW_LEN).
inline constexpr std::size_t ShadowFrame = 96;
/// The largest frame the stage hands its carrier.
inline constexpr std::size_t Carried = 1 + (ShadowFrame > DrainSealed ? ShadowFrame : DrainSealed);
/// The most pairs one member keeps: the other seven of a room of eight.
inline constexpr std::size_t MaxPairs = 7;

/// The adapter's shadow phases (eden_room_m3b_shadow_*: phase 1 Ready, 2 Installed).
enum class Phase : std::uint32_t { Ready = 1, Installed = 2 };

/// Where a frame goes: on this member's leg to `to`, or (a pair of two followers) through the candidate to `to`.
struct Carrier {
    bool relay = false;
    Id to{};
};
/// True when the carrier's reliable queue took the frame.
using Send = std::function<bool(const Carrier&, std::span<const std::uint8_t>)>;

/// One replacement leg: the adapter's shadow (eden_room_m3b_shadow).
class Leg {
public:
    virtual ~Leg() = default;
    /// Seals this end's frame for `phase` with the leg's boundary (ShadowFrame bytes), or nothing.
    virtual std::optional<Bytes> Seal(Phase phase, const Boundary& boundary) = 0;
    /// The carrier took the sealed frame of `phase`.
    virtual bool Queued(Phase phase) = 0;
    /// The peer's frame of `phase`, with this end's boundary for the leg.
    virtual bool Open(Phase phase, const Boundary& boundary, std::span<const std::uint8_t> frame) = 0;
    /// Both ends' frames of `phase` are through (sent by us and opened from the peer).
    virtual bool Confirmed(Phase phase) const = 0;
};

/// The retained set of one member and the drain of each of its surviving pairs (by the pair's other member).
class Keep {
public:
    virtual ~Keep() = default;
    /// This member has a live pair with `member`.
    virtual bool Has(const Id& member) const = 0;
    /// The pair's old prefix starts to drain: new data waits for the boundary.
    virtual bool Begin(const Id& member) = 0;
    /// The pair's next drain frame (offer or acknowledgement), sealed (DrainSealed bytes), or nothing.
    virtual std::optional<Bytes> Frame(const Id& member) = 0;
    /// The carrier took exactly `sent`.
    virtual bool Queued(const Id& member, std::span<const std::uint8_t> sent) = 0;
    virtual bool Receive(const Id& member, std::span<const std::uint8_t> wire) = 0;
    virtual bool Drained(const Id& member) const = 0;
    /// Only before retirement: the pair stays in its old term as if nothing began.
    virtual bool Cancel(const Id& member) = 0;
    /// After the verified Retire: the drained pair moves into the retained set under the next term.
    virtual bool Install(const Id& member) = 0;
    /// The member left the room: its pairs are revoked in the retained set.
    virtual void Remove(const Id& member) = 0;
    /// The 32-byte delivery boundary of these pairs, each drained (eden_room_m3b_shadow_boundary). The caller checked
    /// the inventory first.
    virtual std::optional<Boundary> BoundaryOf(std::span<const Id> members) const = 0;
};

/// The pair inventory a boundary call needs is not this stage's: the hand-over is declined.
struct Incomplete {};

/// This member's part of the make-before-break: its legs and its pairs' drain.
class Stage {
public:
    struct PairSpec {
        Id member{};
        bool relayed = false; ///< A pair of two followers: its drain goes through the candidate.
    };

    /// `legs`: the legs this member proved (the candidate's to each follower, or a follower's one to the candidate).
    /// `pairs`: every other survivor this member keeps a pair with.
    Stage(std::vector<std::pair<Id, std::unique_ptr<Leg>>> legs_, std::unique_ptr<Keep> keep_,
          std::span<const PairSpec> pairs_, bool bounded_ = true)
        : keep{std::move(keep_)}, bounded{bounded_} {
        for (auto& [member, leg] : legs_) {
            legs.push_back(Staged{member, std::move(leg)});
        }
        for (const auto& spec : pairs_) {
            pairs.push_back(Pair{spec.member, spec.relayed});
        }
    }

    bool reported = false;  ///< Installed went into the old control's outbox.
    bool committed = false; ///< The pairs live in the next term (or the room route), never cancelled again.

    bool Bounded() const {
        return bounded;
    }
    bool Declined() const {
        return declined;
    }
    bool Retired() const {
        return retired;
    }

    /// The members this member's legs reach: whom its standby leg hears.
    std::vector<Id> Peers() const {
        std::vector<Id> out;
        for (const auto& staged : legs) {
            out.push_back(staged.member);
        }
        return out;
    }

    bool HasLeg(const Id& member) const {
        return FindLeg(member) != nullptr;
    }

    /// The boundary of the leg to `member`: exactly their shared pair, present and drained. Nothing while that pair
    /// drains; Incomplete when the leg has no such pair.
    std::optional<Boundary> LegBoundary(const Id& member, bool& incomplete) const {
        incomplete = false;
        const Pair* pair = nullptr;
        for (const auto& p : pairs) {
            if (p.member == member && !p.relayed) {
                pair = &p;
            }
        }
        if (pair == nullptr || !keep->Has(member)) {
            incomplete = true;
            return std::nullopt;
        }
        if (!pair->began || !keep->Drained(member)) {
            return std::nullopt;
        }
        const std::array<Id, 1> one{member};
        return keep->BoundaryOf(one);
    }

    /// The boundary of this member's Installed report: every pair it keeps, each present and drained, at most
    /// MaxPairs. The empty set only where nothing is staged at all. Nothing while a pair drains.
    std::optional<Boundary> ReportBoundary(bool& incomplete) const {
        incomplete = false;
        if (pairs.size() > MaxPairs || (pairs.empty() && !legs.empty())) {
            incomplete = true;
            return std::nullopt;
        }
        for (const auto& staged : legs) {
            if (std::none_of(pairs.begin(), pairs.end(), [&](const Pair& p) { return p.member == staged.member; })) {
                incomplete = true;
                return std::nullopt;
            }
        }
        std::vector<Id> all;
        for (const auto& pair : pairs) {
            if (!keep->Has(pair.member)) {
                incomplete = true;
                return std::nullopt;
            }
            if (!pair.began || !keep->Drained(pair.member)) {
                return std::nullopt;
            }
            all.push_back(pair.member);
        }
        return keep->BoundaryOf(all);
    }

    /// The inventory did not fit: before retirement every pair goes back to its old term, no Installed is sent, and
    /// the incumbent cancels with the room serving. Once only.
    bool Decline() {
        if (declined || retired || reported) {
            return false;
        }
        Cancel();
        declined = true;
        return true;
    }

    /// Only a begun drain blocks new data on the pair.
    bool Draining(const Id& member) const {
        return !committed &&
               std::any_of(pairs.begin(), pairs.end(), [&](const Pair& p) { return p.began && p.member == member; });
    }

    /// Starts on the first carrier turn in either direction (a reliable offer may arrive before our first send).
    /// No leg sends anything on a partial start; never without a defined boundary, never after a decline.
    bool Start() {
        if (retired || !bounded || declined) {
            return false;
        }
        for (auto& pair : pairs) {
            if (pair.began) {
                continue;
            }
            if (!keep->Has(pair.member) || !keep->Begin(pair.member)) {
                Cancel();
                return false;
            }
            pair.began = true;
        }
        return true;
    }

    /// Once per pass: each pair's drain frames, each sent as sealed; then, on every leg whose pair has drained, the
    /// peer's early frames and this end's Ready, both with the leg's boundary. False (Incomplete) when a leg has no
    /// pair of its own to bound it: nothing more is sent.
    bool Pump(const Send& send) {
        for (auto& pair : pairs) {
            if (!keep->Has(pair.member)) {
                continue;
            }
            if (!pair.pending) {
                auto sealed = keep->Frame(pair.member);
                if (!sealed) {
                    continue;
                }
                Bytes framed{Drain};
                framed.insert(framed.end(), sealed->begin(), sealed->end());
                pair.pending = std::move(framed);
            }
            if (send(Carrier{pair.relayed, pair.member}, *pair.pending)) {
                (void)keep->Queued(pair.member, std::span{*pair.pending}.subspan(1));
                pair.pending.reset();
            }
        }
        for (auto& staged : legs) {
            bool incomplete = false;
            const auto at = LegBoundary(staged.member, incomplete);
            if (incomplete) {
                return false;
            }
            if (!at) {
                continue;
            }
            for (const Phase phase : {Phase::Ready, Phase::Installed}) {
                // Opened once with the boundary; a frame that does not open is dropped.
                if (auto& early = staged.early[Slot(phase)]) {
                    (void)staged.leg->Open(phase, *at, *early);
                    early.reset();
                }
            }
            if (staged.sent) {
                continue;
            }
            if (!staged.ready) {
                auto sealed = staged.leg->Seal(Phase::Ready, *at);
                if (!sealed) {
                    continue;
                }
                Bytes framed{LegReady};
                framed.insert(framed.end(), sealed->begin(), sealed->end());
                staged.ready = std::move(framed);
            }
            if (send(Carrier{false, staged.member}, *staged.ready)) {
                staged.sent = staged.leg->Queued(Phase::Ready);
                staged.ready.reset();
            }
        }
        return true;
    }

    /// A frame of the replacement carrier from `from` (a leg's peer or, relayed, a follower), with the leg's
    /// boundary once drained. Whether it was this stage's.
    bool Heard(const Id& from, std::span<const std::uint8_t> frame, std::optional<Boundary> boundary) {
        if (frame.empty()) {
            return false;
        }
        const std::uint8_t tag = frame[0];
        const auto body = frame.subspan(1);
        Phase phase;
        switch (tag) {
        case LegReady:
            phase = Phase::Ready;
            break;
        case LegInstalled:
            phase = Phase::Installed;
            break;
        case Drain:
            // After the retirement a pair's drain is over: only a leg's Installed is late.
            return !retired &&
                   std::any_of(pairs.begin(), pairs.end(),
                               [&](const Pair& p) { return p.member == from && p.began; }) &&
                   keep->Has(from) && keep->Receive(from, body);
        default:
            return false;
        }
        Staged* staged = FindLeg(from);
        if (staged == nullptr) {
            return false;
        }
        if (boundary) {
            return staged->leg->Open(phase, *boundary, body);
        }
        // Before this end drained the leg's pair: kept, the first of each kind only.
        auto& early = staged->early[Slot(phase)];
        if (!early) {
            early = Bytes(body.begin(), body.end());
        }
        return true;
    }

    /// Every leg saw Ready both ways and every pair drained: the member may report Installed.
    bool Drained() const {
        return std::all_of(legs.begin(), legs.end(),
                           [](const Staged& s) { return s.leg->Confirmed(Phase::Ready); }) &&
               std::all_of(pairs.begin(), pairs.end(), [&](const Pair& p) {
                   return p.began && keep->Has(p.member) && keep->Drained(p.member);
               });
    }

    /// Installed on every leg, each sealed once with its leg's boundary and offered again as sealed. True when
    /// every leg's carrier took it; Incomplete (false, `incomplete`) as for Pump.
    bool Install(const Send& send, bool& incomplete) {
        incomplete = false;
        bool all = true;
        for (auto& staged : legs) {
            if (staged.installed_sent) {
                continue;
            }
            if (!staged.installed) {
                const auto at = LegBoundary(staged.member, incomplete);
                if (incomplete) {
                    return false;
                }
                std::optional<Bytes> sealed;
                if (at) {
                    sealed = staged.leg->Seal(Phase::Installed, *at);
                }
                if (!sealed) {
                    all = false;
                    continue;
                }
                Bytes framed{LegInstalled};
                framed.insert(framed.end(), sealed->begin(), sealed->end());
                staged.installed = std::move(framed);
            }
            if (send(Carrier{false, staged.member}, *staged.installed)) {
                staged.installed_sent = staged.leg->Queued(Phase::Installed);
                staged.installed.reset();
            }
            all = all && staged.installed_sent;
        }
        return all;
    }

    /// Every leg confirmed Installed both ways.
    bool Confirmed() const {
        return std::all_of(legs.begin(), legs.end(),
                           [](const Staged& s) { return s.leg->Confirmed(Phase::Installed); });
    }

    Leg* LegTo(const Id& member) {
        Staged* staged = FindLeg(member);
        return staged ? staged->leg.get() : nullptr;
    }

    /// Verified Retire fences this stage. Return whether the retained set accepted it too.
    bool Retire(bool retained_accepted) {
        // Called only after receipt verification. Failure of local retention
        // means room route, never permission to go back to the old term.
        if (!reported || retired) {
            return false;
        }
        retired = true;
        retain_pairs = retained_accepted;
        return retain_pairs;
    }

    /// Only after the follower / successor checks of the old term: every begun pair moves into the next term.
    bool Commit() {
        if (!retired || !retain_pairs || committed || !Confirmed()) {
            return false;
        }
        if (std::any_of(pairs.begin(), pairs.end(),
                        [&](const Pair& p) { return !p.began || !keep->Has(p.member); })) {
            return false;
        }
        return KeepData().empty();
    }

    /// No controller will be installed here: the signed Retire already required every survivor's Installed over
    /// the complete drain. Finishes that data boundary even if a final shadow confirmation was lost; never
    /// activates a leg. Returns the members whose pair the retained set could not take (they use the room route).
    std::vector<Id> KeepData() {
        std::vector<Id> lost;
        if (committed) {
            return lost;
        }
        for (const auto& pair : pairs) {
            if (pair.began && keep->Has(pair.member) && !(retired && retain_pairs && keep->Install(pair.member))) {
                lost.push_back(pair.member);
            }
        }
        committed = true;
        return lost;
    }

    /// The attempt was cancelled before retirement: every pair that began stays in its old term.
    void Cancel() {
        if (retired) {
            return;
        }
        for (auto& pair : pairs) {
            if (!pair.began) {
                continue;
            }
            if (keep->Has(pair.member)) {
                (void)keep->Cancel(pair.member);
            }
            pair.began = false;
            pair.pending.reset();
        }
    }

    /// A member left during the attempt: its pairs are revoked in the retained set.
    void Removed(const Id& member) {
        std::erase_if(pairs, [&](const Pair& p) { return p.member == member; });
        keep->Remove(member);
    }

private:
    struct Pair {
        Id member{};
        bool relayed = false;
        bool began = false;
        std::optional<Bytes> pending; ///< A sealed frame the carrier did not take.
    };
    struct Staged {
        Id member{};
        std::unique_ptr<Leg> leg;
        std::optional<Bytes> ready;
        bool sent = false;
        std::optional<Bytes> installed;
        bool installed_sent = false;
        std::array<std::optional<Bytes>, 2> early; ///< The peer's Ready and Installed before our boundary.
    };

    static std::size_t Slot(Phase phase) {
        return phase == Phase::Ready ? 0 : 1;
    }

    Staged* FindLeg(const Id& member) {
        for (auto& staged : legs) {
            if (staged.member == member) {
                return &staged;
            }
        }
        return nullptr;
    }
    const Staged* FindLeg(const Id& member) const {
        for (const auto& staged : legs) {
            if (staged.member == member) {
                return &staged;
            }
        }
        return nullptr;
    }

    std::vector<Staged> legs;
    std::unique_ptr<Keep> keep;
    std::vector<Pair> pairs;
    bool retired = false;
    bool retain_pairs = false;
    bool bounded = true;
    bool declined = false;
};

} // namespace Network::P2P::M3b
