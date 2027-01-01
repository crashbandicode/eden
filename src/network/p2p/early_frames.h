// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Game packets of a pair whose introduction is still on its way (0.3.4). The host introduces two members on ENet
// channel 1, and their frames come through it on channel 0: when loss delays the one, the other goes on. The first
// packets of the pair are kept here, sealed, until the introduction is there, and are then opened in their order like
// fresh ones (GuestPairs::OpenEarly). The same rules and bounds as SSC's pairs/early.rs.
//
// Nothing here opens, answers or believes a frame: only the pair's session can. Kept is one pair for each member, from
// its first packet on and without a gap, because the session takes nothing after one. So a frame with an invented pair
// number costs its own sender's place and no more. Nothing here logs an identity, an address or a key.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace Network::P2P {

class EarlyFrames {
public:
    using Id = std::array<std::uint8_t, 16>;
    /// The most that one player sent another in the recorded rooms was 304 packets a second, over four seconds;
    /// otherwise it was up to 106. An introduction that is lost comes again after about 50 ms, lost twice after 150,
    /// four times after 750: 512 packets are 1.6 seconds at the most.
    static constexpr std::size_t Frames = 512;
    static constexpr std::size_t Bytes = 128 * 1024;     ///< One member's packets.
    static constexpr std::size_t RoomBytes = 256 * 1024; ///< All members' together, whatever they send.
    static constexpr std::size_t Members = 7;
    static constexpr std::uint64_t KeepMs = 3000; ///< An introduction that takes longer is not waited for.

    struct Frame {
        Id member;
        std::span<const std::uint8_t> bytes; ///< Valid until the next call.
    };

    /// The pair number in the public header of a pair frame that carries a game packet; none for any other frame.
    static std::optional<Id> PairOf(std::span<const std::uint8_t> frame) {
        constexpr std::array<std::uint8_t, 6> magic{'E', 'D', 'M', 'T', 2, 1};
        if (frame.size() <= Header || !std::equal(magic.begin(), magic.end(), frame.begin())) {
            return std::nullopt;
        }
        Id pair{};
        std::copy_n(frame.begin() + 8, pair.size(), pair.begin());
        return pair;
    }

    bool Empty() const {
        return kept.empty();
    }

    /// Whether packets of exactly this pair wait here: a newer one must not pass them.
    bool Holds(const Id& member, const Id& pair) const {
        return std::any_of(kept.begin(), kept.end(),
                           [&](const Kept& k) { return k.member == member && k.pair == pair; });
    }

    /// Keeps `frame` of `member` when it is the next packet of its pair and fits. Whether it did.
    bool Keep(const Id& member, std::span<const std::uint8_t> frame, std::uint64_t now) {
        Expire(now);
        const auto pair = PairOf(frame);
        if (!pair) {
            return false;
        }
        std::uint64_t sequence = 0;
        for (std::size_t i = 24; i < 32; ++i) {
            sequence = sequence << 8 | frame[i];
        }
        auto at = std::find_if(kept.begin(), kept.end(), [&](const Kept& k) { return k.member == member; });
        if (at != kept.end() && at->pair != *pair) {
            if (sequence != 1) {
                return false;
            }
            kept.erase(at); // the member was introduced anew: what it sent on a pair before that is of no use
            at = kept.end();
        }
        std::size_t room = 0;
        for (const auto& k : kept) {
            room += k.bytes.size();
        }
        const std::size_t count = at == kept.end() ? 0 : at->sizes.size();
        const std::size_t own = at == kept.end() ? 0 : at->bytes.size();
        if (sequence != count + 1 || count >= Frames || own + frame.size() > Bytes ||
            room + frame.size() > RoomBytes || (at == kept.end() && kept.size() >= Members)) {
            return false;
        }
        if (at == kept.end()) {
            at = kept.insert(kept.end(), Kept{member, *pair, now, {}, {}, 0, 0});
        }
        at->sizes.push_back(frame.size());
        at->bytes.insert(at->bytes.end(), frame.begin(), frame.end());
        return true;
    }

    /// The next packet of a pair that `known(member, pair)` says this member has now. A pair that was read to its end
    /// is gone on the next call.
    template <typename Known>
    std::optional<Frame> Next(Known&& known) {
        std::erase_if(kept, [](const Kept& k) { return k.read == k.sizes.size(); });
        const auto at = std::find_if(kept.begin(), kept.end(), [&](const Kept& k) { return known(k.member, k.pair); });
        if (at == kept.end()) {
            return std::nullopt;
        }
        const auto size = at->sizes[at->read++];
        const Frame next{at->member, std::span<const std::uint8_t>{at->bytes}.subspan(at->offset, size)};
        at->offset += size;
        return next;
    }

    /// What waited too long goes, the whole pair with it: nothing can follow a gap.
    void Expire(std::uint64_t now) {
        std::erase_if(kept, [now](const Kept& k) { return now > k.since + KeepMs; });
    }
    void Left(const Id& member) {
        std::erase_if(kept, [&](const Kept& k) { return k.member == member; });
    }
    void Clear() {
        kept.clear();
    }

    /// How many packets wait, and their bytes.
    std::array<std::size_t, 2> Waiting() const {
        std::array<std::size_t, 2> all{};
        for (const auto& k : kept) {
            all[0] += k.sizes.size();
            all[1] += k.bytes.size();
        }
        return all;
    }

private:
    static constexpr std::size_t Header = 40; ///< Magic, version, kind, side, flags, pair, sequence, term.

    struct Kept {
        Id member;
        Id pair;
        std::uint64_t since;
        std::vector<std::size_t> sizes;
        std::vector<std::uint8_t> bytes;
        std::size_t read;
        std::size_t offset;
    };
    std::vector<Kept> kept;
};

} // namespace Network::P2P
