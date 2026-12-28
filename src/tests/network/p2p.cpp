// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <future>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "network/p2p/auth.h"
#include "network/p2p/bootstrap_dns.h"
#include "network/p2p/dht_backend.h"
#include "network/p2p/direct_path.h"
#include "network/p2p/lan.h"
#include "network/p2p/nat_probe.h"
#include "network/p2p/punch.h"
#include "network/p2p/room_code.h"
#include "network/p2p/session.h"
#include "network/p2p/sha1.h"

#include <chrono>
#include <thread>

using namespace Network::P2P;

namespace {

Nonce16 MakeNonce(std::uint8_t seed) {
    Nonce16 n{};
    for (std::size_t i = 0; i < n.size(); ++i) {
        n[i] = static_cast<std::uint8_t>(seed * 31 + i);
    }
    return n;
}

constexpr std::uint32_t Ip(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
    return (std::uint32_t{a} << 24) | (std::uint32_t{b} << 16) | (std::uint32_t{c} << 8) | d;
}

std::vector<std::uint8_t> Bytes(std::string_view s) {
    return {s.begin(), s.end()};
}

std::vector<std::uint8_t> Bep42Reply(std::uint32_t ip, std::uint16_t port) {
    std::string msg = "d2:ip6:";
    msg += static_cast<char>(ip >> 24);
    msg += static_cast<char>(ip >> 16);
    msg += static_cast<char>(ip >> 8);
    msg += static_cast<char>(ip);
    msg += static_cast<char>(port >> 8);
    msg += static_cast<char>(port);
    msg += "1:rd2:id20:abcdefghij0123456789e1:t2:aa1:y1:re";
    return Bytes(msg);
}

} // namespace

#ifndef EDEN_P2P_ROOM_V3
// Without the secure room there is no code grammar; every helper refuses, so Host and Join end with
// BackendUnavailable before any network work.
TEST_CASE("P2P room codes are refused without the adapter", "[network][p2p]") {
    REQUIRE_FALSE(GenerateRoomCode().has_value());
    REQUIRE_FALSE(NormalizeRoomCode("ABCDEFGH").has_value());
    REQUIRE_FALSE(DisplayRoomCode("ABCDEFGH").has_value());
    REQUIRE(RoomCodeEntryText("abcdefgh", true) == "ABCDEFGH"); // upper case only; never formatted
}
#else
namespace {
// Test data only: the expected output alphabet. Eden's sources hold no copy (the adapter's grammar is the one).
constexpr std::string_view CrockfordAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
}

TEST_CASE("P2P room codes are eight random Crockford Base32 symbols", "[network][p2p]") {
    std::set<std::string> seen;
    for (int i = 0; i < 200; ++i) {
        const auto code = GenerateRoomCode();
        REQUIRE(code.has_value());
        REQUIRE(code->size() == RoomCodeLength);
        REQUIRE(std::all_of(code->begin(), code->end(),
                            [](char c) { return CrockfordAlphabet.find(c) != std::string_view::npos; }));
        // A generated code is already canonical and displays as XXXX-XXXX.
        REQUIRE(NormalizeRoomCode(*code) == *code);
        REQUIRE(DisplayRoomCode(*code) == code->substr(0, 4) + "-" + code->substr(4));
        seen.insert(*code);
    }
    REQUIRE(seen.size() >= 199);
}

TEST_CASE("P2P room code normalization", "[network][p2p]") {
    // Case, hyphens and ASCII spaces in any place; one canonical form.
    for (const std::string_view input : {"ABCDEFGH", "abcd-efgh", "ABCD-EFGH", " A-bC --DE FgH ", "abcd efgh"}) {
        REQUIRE(NormalizeRoomCode(input) == "ABCDEFGH");
    }
    // O reads as 0, I and L as 1; leading zeroes stay.
    REQUIRE(NormalizeRoomCode("0OI1lLzZ") == "001111ZZ");
    REQUIRE(NormalizeRoomCode("0oI1-LlZZ") == "001111ZZ");
    REQUIRE(NormalizeRoomCode("oooo1111") == "00001111");
    REQUIRE(NormalizeRoomCode("1234-5678") == "12345678");
    // Wrong length, U, punctuation, control and non-ASCII separators are refused.
    for (const std::string_view input :
         {"", " ---- ", "ABCDEFG", "ABCDEFGHI", "ABCDEF-GJK", "ABCDEFGU", "ABCDEFGu", "ABCDEF_G", "ABCDEF/G",
          "ABCD\tEFGH", "ABCD\nEFGH", "ABCD\xff" "EFGH", "ABCD\xc2\xa0" "EFGH", "ABCD\xe2\x80\x93" "EFGH"}) {
        REQUIRE_FALSE(NormalizeRoomCode(input).has_value());
    }
    REQUIRE_FALSE(NormalizeRoomCode(std::string_view{"ABCD\0EFGH", 9}).has_value());
}

TEST_CASE("P2P room code display", "[network][p2p]") {
    REQUIRE(DisplayRoomCode("ABCDEFGH") == "ABCD-EFGH");
    REQUIRE(DisplayRoomCode("00001111") == "0000-1111");
    // Display takes eight symbols the adapter accepts (it re-validates them); anything else gives no text.
    for (const std::string_view input : {"ABCD-EFGH", "ABCDEFGU", "ABCDEF_G", "ABCDEFG", ""}) {
        REQUIRE_FALSE(DisplayRoomCode(input).has_value());
    }
    // Round trip: the shown form normalizes back to the canonical code.
    REQUIRE(NormalizeRoomCode(*DisplayRoomCode("Z9Y8X7W6")) == "Z9Y8X7W6");
}

TEST_CASE("P2P room code entry field keeps the edit and formats a complete code", "[network][p2p]") {
    // Partial edits: ASCII upper case only, everything else as typed.
    REQUIRE(RoomCodeEntryText("ab", true) == "AB");
    REQUIRE(RoomCodeEntryText("abcd-", true) == "ABCD-");
    REQUIRE(RoomCodeEntryText("abcd efg", true) == "ABCD EFG");
    // A complete accepted code (typed or pasted, more than nine raw characters with spaces, aliases) is shown in the
    // adapter's display form.
    REQUIRE(RoomCodeEntryText("abcdefgh", true) == "ABCD-EFGH");
    REQUIRE(RoomCodeEntryText(" ab cd - ef gh ", true) == "ABCD-EFGH");
    REQUIRE(RoomCodeEntryText("abcd-efgo", true) == "ABCD-EFG0");
    REQUIRE(RoomCodeEntryText("iiii llll", true) == "1111-1111");
    // Invalid text is kept intact for the error on Join, never stripped or truncated into a different code.
    REQUIRE(RoomCodeEntryText("ABCD-EFGHJ", true) == "ABCD-EFGHJ"); // a ninth symbol
    REQUIRE(RoomCodeEntryText("abcd_efgh", true) == "ABCD_EFGH");
    REQUIRE(RoomCodeEntryText("abcd.efgh", true) == "ABCD.EFGH");
    REQUIRE(RoomCodeEntryText("abcdefgu", true) == "ABCDEFGU");
    REQUIRE(RoomCodeEntryText("Code: abcd-efgh", true) == "CODE: ABCD-EFGH");
    // Non-ASCII is never case-expanded ("ß" stays one character; "é" stays lower case) and stays invalid.
    REQUIRE(RoomCodeEntryText("abcd-efg\xc3\x9f", true) == "ABCD-EFG\xc3\x9f");
    REQUIRE(RoomCodeEntryText("abcd-ef\xc3\xa9h", true) == "ABCD-EF\xc3\xa9H");
    REQUIRE_FALSE(NormalizeRoomCode("ABCD-EFG\xc3\x9f").has_value());
    // A deletion never reformats: backspace over the hyphen of "ABCD-EFGH" leaves "ABCDEFGH" (still a valid entry).
    REQUIRE(RoomCodeEntryText("ABCDEFGH", false) == "ABCDEFGH");
    REQUIRE(NormalizeRoomCode("ABCDEFGH") == "ABCDEFGH");
    // Embedded NUL is passed through with its length and refused.
    REQUIRE(RoomCodeEntryText(std::string_view{"ABCD\0EFGH", 9}, true) == std::string("ABCD\0EFGH", 9));
}
#endif // EDEN_P2P_ROOM_V3

TEST_CASE("P2P nickname suggested from the profile name", "[network][p2p]") {
    REQUIRE(NicknameFromProfileName("Player.One_2-b") == "Player.One_2-b");
    REQUIRE(NicknameFromProfileName("Eden") == "Eden");
    // Characters outside the allowed set are dropped (non-ASCII bytes included); surrounding spaces trimmed.
    REQUIRE(NicknameFromProfileName("J\xc3\xa9r\xc3\xb4me!") == "Jrme");
    REQUIRE(NicknameFromProfileName("  Sam Lee  ") == "Sam Lee");
    REQUIRE(NicknameFromProfileName("a@b#c$d") == "abcd");
    // Cut to 20; a trailing space left by the cut is trimmed.
    REQUIRE(NicknameFromProfileName("abcdefghijklmnopqrstuvwxyz") == "abcdefghijklmnopqrst");
    REQUIRE(NicknameFromProfileName("abcdefghijklmnopqrs tuv") == "abcdefghijklmnopqrs");
    // Fewer than 4 allowed characters: no suggestion.
    REQUIRE(NicknameFromProfileName("") == "");
    REQUIRE(NicknameFromProfileName("ab!") == "");
    REQUIRE(NicknameFromProfileName("\xe5\xa4\xaa\xe9\x83\x8e") == "");
    REQUIRE(NicknameFromProfileName(std::string_view{"ab\0cd", 5}) == "abcd");
}

TEST_CASE("P2P code to key derivation", "[network][p2p]") {
    const auto a1 = DeriveRoomKeys("12345678", TestKdfParams);
    const auto a2 = DeriveRoomKeys("12345678", TestKdfParams);
    const auto b = DeriveRoomKeys("12345679", TestKdfParams);

    SECTION("deterministic") {
        REQUIRE(a1.secret == a2.secret);
        for (int k = 0; k < 2; ++k) {
            REQUIRE(a1.host_ids[k] == a2.host_ids[k]);
            REQUIRE(a1.guest_ids[k] == a2.guest_ids[k]);
        }
    }
    SECTION("codes are separated") {
        REQUIRE(a1.secret != b.secret);
        REQUIRE(a1.host_ids[0] != b.host_ids[0]);
    }
    SECTION("the four DHT ids are distinct and do not reveal the secret") {
        std::set<Id20> ids{a1.host_ids[0], a1.host_ids[1], a1.guest_ids[0], a1.guest_ids[1]};
        for (int r = 0; r < 2; ++r) {
            for (int w = 0; w < RoomKeys::LanWords; ++w) {
                ids.insert(a1.lan_ids[r][w]);
            }
        }
        REQUIRE(ids.size() == 10);
        REQUIRE(a1.LanIdFor(Role::Guest, 2) == a1.lan_ids[1][2]);
        for (const auto& id : ids) {
            REQUIRE(std::memcmp(id.data(), a1.secret.data(), id.size()) != 0);
        }
        REQUIRE(a1.IdFor(Role::Host, AnnounceKind::Symmetric) == a1.host_ids[1]);
        REQUIRE(a1.IdFor(Role::Guest, AnnounceKind::Punchable) == a1.guest_ids[0]);
    }
    SECTION("parameters change the key") {
        const auto heavier = DeriveRoomKeys("12345678", KdfParams{128, 1});
        REQUIRE(heavier.secret != a1.secret);
    }
}

TEST_CASE("P2P address scope", "[network][p2p]") {
    REQUIRE(ScopeOf(Ip(81, 2, 69, 1)) == AddressScope::PublicUnicast);
    REQUIRE(ScopeOf(Ip(8, 8, 8, 8)) == AddressScope::PublicUnicast);
    REQUIRE(ScopeOf(Ip(10, 1, 2, 3)) == AddressScope::Private);
    REQUIRE(ScopeOf(Ip(172, 16, 0, 1)) == AddressScope::Private);
    REQUIRE(ScopeOf(Ip(172, 32, 0, 1)) == AddressScope::PublicUnicast);
    REQUIRE(ScopeOf(Ip(192, 168, 0, 42)) == AddressScope::Private);
    REQUIRE(ScopeOf(Ip(100, 64, 0, 1)) == AddressScope::Private);
    REQUIRE(ScopeOf(Ip(100, 128, 0, 1)) == AddressScope::PublicUnicast);
    REQUIRE(ScopeOf(Ip(127, 0, 0, 1)) == AddressScope::Loopback);
    for (const auto ip : {Ip(0, 1, 2, 3), Ip(169, 254, 1, 1), Ip(192, 0, 2, 1), Ip(198, 18, 0, 1),
                          Ip(198, 51, 100, 1), Ip(203, 0, 113, 1), Ip(224, 0, 0, 1),
                          Ip(239, 255, 255, 250), Ip(240, 0, 0, 1), Ip(255, 255, 255, 255)}) {
        REQUIRE(ScopeOf(ip) == AddressScope::Special);
    }
}

TEST_CASE("P2P punch machine refuses out-of-scope endpoints", "[network][p2p]") {
    const auto keys = DeriveRoomKeys("55667788", TestKdfParams);
    Handshake host{keys, Role::Host, NatClass::Unknown, MakeNonce(11)};
    Handshake guest{keys, Role::Guest, NatClass::Unknown, MakeNonce(12)};
    PunchConfig cfg;
    cfg.accept_private = false;
    PunchMachine m{host, cfg};
    const Endpoint bad[] = {{Ip(192, 168, 0, 5), 4000}, {Ip(255, 255, 255, 255), 4000},
                            {Ip(127, 0, 0, 1), 4000}, {Ip(198, 51, 100, 7), 4000}};
    m.AddCandidates(bad, 0);
    REQUIRE(m.Candidates().empty());
    REQUIRE(m.GetState() == PunchMachine::State::Waiting);
    // An authentic probe from a private source is not answered while the LAN path is off.
    REQUIRE(m.OnDatagram({Ip(192, 168, 0, 5), 4000}, guest.MakeProbe(), 0).empty());
    REQUIRE(m.Candidates().empty());
    // A public one is.
    REQUIRE_FALSE(m.OnDatagram({Ip(81, 2, 69, 9), 4000}, guest.MakeProbe(), 0).empty());
    REQUIRE(m.Candidates().size() == 1);
}

TEST_CASE("P2P punch deadline waits for the discovery window", "[network][p2p]") {
    // Same NAT without hairpinning: the first path (the peer's public mapping) never answers; the LAN path
    // arrives later. The deadline must not end punching while discovery is still open.
    const auto keys = DeriveRoomKeys("24681357", TestKdfParams);
    Handshake guest{keys, Role::Guest, NatClass::EndpointIndependent, MakeNonce(21)};
    Handshake host{keys, Role::Host, NatClass::EndpointIndependent, MakeNonce(22)};
    PunchConfig cfg;
    cfg.deadline_ms = 1'000;
    cfg.max_ms = 120'000;
    PunchMachine m{guest, cfg};
    m.SetDiscoveryOpenUntil(60'000);

    const Endpoint unworkable[] = {{Ip(81, 2, 69, 1), 4000}};
    m.AddCandidates(unworkable, 1'000);
    REQUIRE(m.GetState() == PunchMachine::State::Punching);
    m.Tick(10'000);
    REQUIRE(m.GetState() == PunchMachine::State::Punching); // past the deadline, inside the window

    SECTION("a late working path still connects") {
        const Endpoint lan{Ip(192, 168, 1, 40), 5000};
        const Endpoint lan_list[] = {lan};
        m.AddCandidates(lan_list, 50'000);
        // The host answers our probe to its LAN address.
        Handshake::Outcome first;
        for (const auto& o : m.Tick(50'000)) {
            if (o.to == lan) {
                first = host.OnDatagram(o.data);
            }
        }
        REQUIRE(first.reply.has_value());
        for (const auto& o : m.OnDatagram(lan, *first.reply, 50'010)) {
            host.OnDatagram(o.data);
        }
        REQUIRE(m.GetState() == PunchMachine::State::Lingering);
        REQUIRE(m.PeerEndpoint() == lan);
    }
    SECTION("nothing more: it times out when the window closes") {
        m.Tick(59'999);
        REQUIRE(m.GetState() == PunchMachine::State::Punching);
        m.Tick(60'000);
        REQUIRE(m.GetState() == PunchMachine::State::TimedOut);
    }
    SECTION("the hard cap still applies") {
        PunchConfig capped = cfg;
        capped.max_ms = 5'000;
        PunchMachine c{guest, capped};
        c.SetDiscoveryOpenUntil(60'000);
        c.AddCandidates(unworkable, 1'000);
        c.Tick(6'000);
        REQUIRE(c.GetState() == PunchMachine::State::TimedOut);
    }
}

TEST_CASE("P2P SHA-1 and the B0 target", "[network][p2p]") {
    const auto hex = [](const std::array<std::uint8_t, 20>& d) {
        static constexpr char digits[] = "0123456789abcdef";
        std::string s;
        for (const auto b : d) {
            s += digits[b >> 4];
            s += digits[b & 15];
        }
        return s;
    };
    const auto sha = [&](std::string_view text) {
        return hex(Sha1({reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}));
    };
    // FIPS 180 examples.
    REQUIRE(sha("") == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    REQUIRE(sha("abc") == "a9993e364706816aba3e25717850c26c9cd0d89d");
    REQUIRE(sha("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
            "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    REQUIRE(sha(std::string(1000, 'a')) == sha(std::string(1000, 'a')));
    // B0: SHA-1 of the versioned prefix and the digits; leading zeroes count.
    REQUIRE(hex(B0Target("01234567")) == sha("EDEN-P2P-B0-v1:01234567"));
    REQUIRE(B0Target("01234567") != B0Target("1234567"));
    REQUIRE(B0Target("01234567") != B0Target("01234568"));
}

TEST_CASE("P2P bootstrap names resolve off the loop", "[network][p2p]") {
    BootstrapResolver resolver;
    // Literal addresses (no network needed) and malformed entries, which fail at once.
    const std::vector<std::string> names{"127.0.0.1:6881", "no-port", ":1", "127.0.0.2:"};
    REQUIRE(resolver.Start(names, 5'000) == 1);
    std::vector<BootstrapResolver::Answer> answers;
    for (int i = 0; i < 500 && !resolver.Done(); ++i) {
        for (auto& a : resolver.Take()) {
            answers.push_back(std::move(a));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(resolver.Done());
    REQUIRE(answers.size() == 4);
    std::sort(answers.begin(), answers.end(), [](const auto& a, const auto& b) { return a.index < b.index; });
    REQUIRE(answers[0].ok);
    REQUIRE(answers[0].addresses.size() == 1);
    REQUIRE(answers[0].addresses[0] == Endpoint{0x7F000001u, 6881});
    REQUIRE(!answers[1].ok);
    REQUIRE(!answers[2].ok);
    REQUIRE(!answers[3].ok);
    REQUIRE(resolver.Take().empty()); // each name is reported once

    // A zero deadline settles every name on the first Take, without waiting for the helper.
    BootstrapResolver late;
    late.Start({"127.0.0.1:6881"}, 0);
    const auto expired = late.Take();
    REQUIRE(late.Done());
    REQUIRE(expired.size() == 1);
}

TEST_CASE("P2P DHT backend selection", "[network][p2p]") {
    std::string chosen;
    const std::string_view fallback = MainlineDhtAvailable() ? "mainline" : "jech";
    // jech only on explicit request
    REQUIRE(MakeDhtBackend("jech", chosen) != nullptr);
    REQUIRE(chosen == "jech");
    // the default and unknown names: mainline whenever it is built in
    REQUIRE(SessionOptions{}.dht_backend.empty());
    REQUIRE(MakeDhtBackend("", chosen) != nullptr);
    REQUIRE(chosen == fallback);
    REQUIRE(MakeDhtBackend("unknown", chosen) != nullptr);
    REQUIRE(chosen == fallback);
    // an explicit mainline request never turns into jech
    if (MainlineDhtAvailable()) {
        REQUIRE(MakeDhtBackend("mainline", chosen) != nullptr);
        REQUIRE(chosen == "mainline");
    } else {
        REQUIRE(MakeDhtBackend("mainline", chosen) == nullptr);
        REQUIRE(chosen.empty());
        REQUIRE(ResolveDhtBackend("mainline").empty());
    }
}

TEST_CASE("P2P discovery timeout distinguishes a missing record from an unusable route", "[network][p2p]") {
    REQUIRE(DiscoveryTimeout(Role::Guest, 0, 0) == Failure::CodeNotFound);
    REQUIRE(DiscoveryTimeout(Role::Host, 0, 0) == Failure::CodeExpired);
    REQUIRE(DiscoveryTimeout(Role::Host, 1, 1) == Failure::CodeExpired);

    // Both strict-NAT rows ended with zero active candidates, despite earlier public values.
    REQUIRE(DiscoveryTimeout(Role::Guest, 12, 0) == Failure::NoDirectRoute);
    REQUIRE(DiscoveryTimeout(Role::Guest, 1, 0) == Failure::NoDirectRoute);
    REQUIRE(DiscoveryTimeout(Role::Guest, 0, 1) == Failure::NoDirectRoute);
    REQUIRE(DiscoveryTimeout(Role::Guest, 1, 1) == Failure::NoDirectRoute);
    REQUIRE(std::string{Describe(Failure::NoDirectRoute)} == "No direct path to a player");
    // The host's room lifetime ending is not a display rotation.
    REQUIRE(std::string{Describe(Failure::CodeExpired)} == "The room expired.");
}

TEST_CASE("P2P unverified discovery does not claim a live room", "[network][p2p]") {
    REQUIRE(std::string{Describe(Failure::NoSecureAnswer)} == "Could not connect. Check code, version and network.");
    REQUIRE(std::string{Describe(Failure::NoSecureAnswer)} != Describe(Failure::CodeInvalidOrExpired));
}

TEST_CASE("P2P guest endings use SSC's texts word for word", "[network][p2p]") {
    REQUIRE(std::string{Describe(Failure::InvalidCode)} == "Enter the 8-character room code");
    REQUIRE(std::string{Describe(Failure::CodeInvalidOrExpired)} == "Room not found. Check code and version.");
    REQUIRE(std::string{Describe(Failure::CodeNotFound)} == "Room not found. Check code and version.");
    REQUIRE(std::string{Describe(Failure::NoSecureAnswer)} == "Could not connect. Check code, version and network.");
    REQUIRE(std::string{Describe(Failure::NoDirectRoute)} == "No direct path to a player");
    REQUIRE(std::string{Describe(Failure::PunchTimeout)} == "No direct path to a player");
    REQUIRE(std::string{Describe(Failure::DhtUnreachable)} == "Could not reach the DHT");
}

TEST_CASE("P2P countdown shows minutes and seconds", "[network][p2p]") {
    REQUIRE(CountdownText(300) == "5:00");
    REQUIRE(CountdownText(299) == "4:59");
    REQUIRE(CountdownText(60) == "1:00");
    REQUIRE(CountdownText(59) == "0:59");
    REQUIRE(CountdownText(7) == "0:07");
    REQUIRE(CountdownText(1) == "0:01");
    REQUIRE(CountdownText(3600) == "60:00");
}

TEST_CASE("P2P code display maps worker snapshots and fails closed", "[network][p2p]") {
    using State = CodeDisplay::State;
    const std::array<std::uint8_t, 8> digits{'A', 'B', '3', '4', 'X', 'Y', '7', 'Z'};
    const std::array<std::uint8_t, 8> zeros{};

    // Current: the code, its shown form and the ceiling seconds, all from the one snapshot.
    const auto current = CodeDisplayFromWorker(2, 27, digits);
    REQUIRE(current.state == State::Current);
    REQUIRE(current.HasCode());
    REQUIRE(current.code == "AB34XY7Z");
    REQUIRE(current.shown == "AB34-XY7Z");
    REQUIRE(current.remaining_seconds == std::optional<std::uint32_t>{27});
    // A current code always shows at least one second.
    REQUIRE(CodeDisplayFromWorker(2, 0, digits).remaining_seconds == std::optional<std::uint32_t>{1});
    REQUIRE(CodeDisplayFromWorker(2, 30, digits).remaining_seconds == std::optional<std::uint32_t>{30});

    // Refreshing and inactive carry no code and no seconds, whatever bytes the worker left behind.
    for (const std::uint32_t state : {0u, 1u, 3u, 0xffffffffu}) {
        const auto shown = CodeDisplayFromWorker(state, 12, digits);
        REQUIRE(shown.state == (state == 1 ? State::Refreshing : State::Inactive));
        REQUIRE_FALSE(shown.HasCode());
        REQUIRE(shown.code.empty());
        REQUIRE(shown.shown.empty());
        REQUIRE_FALSE(shown.remaining_seconds.has_value());
    }
    // A "current" snapshot that is not already a canonical code (outside the alphabet, lower case, an O that
    // would need mapping, zero bytes) is never shown or copied.
    auto outside = digits;
    outside[7] = 'U';
    auto lower = digits;
    lower[0] = 'a';
    auto mapped = digits;
    mapped[1] = 'O';
    for (const auto& bytes : {outside, lower, mapped, zeros}) {
        const auto shown = CodeDisplayFromWorker(2, 12, bytes);
        REQUIRE(shown.state == State::Refreshing);
        REQUIRE_FALSE(shown.HasCode());
        REQUIRE(shown.code.empty());
        REQUIRE(shown.shown.empty());
        REQUIRE_FALSE(shown.remaining_seconds.has_value());
    }

    // Ceiling seconds, as an authenticator shows them.
    REQUIRE(CeilSeconds(0) == 0);
    REQUIRE(CeilSeconds(1) == 1);
    REQUIRE(CeilSeconds(999) == 1);
    REQUIRE(CeilSeconds(1'000) == 1);
    REQUIRE(CeilSeconds(1'001) == 2);
    REQUIRE(CeilSeconds(29'001) == 30);
    REQUIRE(CeilSeconds(30'000) == 30);
    REQUIRE(CeilSeconds(~std::uint64_t{0}) == UINT32_MAX);

    REQUIRE(std::string{Describe(Failure::CodeInvalidOrExpired)} == "Room not found. Check code and version.");
}

TEST_CASE("Product room options ignore legacy protocol and fault switches", "[network][p2p][r1-product]") {
    struct Setting {
        const char* name;
        std::optional<std::string> previous;

        explicit Setting(const char* variable) : name{variable} {
            if (const char* value = std::getenv(name)) {
                previous = value;
            }
        }
        int Set(const char* value) const {
#ifdef _WIN32
            return _putenv_s(name, value ? value : "");
#else
            return value ? setenv(name, value, 1) : unsetenv(name);
#endif
        }
        ~Setting() {
            Set(previous ? previous->c_str() : nullptr);
        }
    };
    const Setting mode{"EDEN_P2P_MODE"}, v2{"EDEN_P2P_V2"}, handoff{"EDEN_P2P_HANDOFF"};
    const Setting backend{"EDEN_P2P_DHT"}, fault{"EDEN_P2P_TEST_DROP_FINAL_ACK"};
    REQUIRE(mode.Set("b0") == 0);
    REQUIRE(v2.Set("0") == 0);
    REQUIRE(handoff.Set("linger") == 0);
    REQUIRE(backend.Set("jech") == 0);
    REQUIRE(fault.Set("1") == 0);

    SessionOptions options;
    options.ApplyTestEnvironment();
    CHECK_FALSE(options.baseline_b0);
    CHECK(options.punch.v2);
    CHECK(options.punch.handoff_on_complete);
    CHECK(options.dht_backend.empty());
    CHECK_FALSE(options.test_drop_final_ack);
}

TEST_CASE("P2P session code display follows the session (legacy scheme)", "[network][p2p]") {
    using State = CodeDisplay::State;
    SessionOptions options;
    options.allow_legacy_for_tests = true;
    options.dht_backend = "jech"; // the legacy EDP2 path: one fixed code (the secure room is p2p_room_v3.cpp)
    options.kdf = TestKdfParams;
    options.allow_loopback = true;
    options.same_nat_path = false;
    options.bootstrap_nodes = {"127.0.0.1:9"}; // nobody answers; the session waits until cancelled

    std::promise<Failure> host_done;
    std::atomic<bool> inactive_at_done{false};
    std::atomic<Session*> host_ptr{nullptr};
    auto host = Session::Host(options, nullptr, [&](std::optional<Connection>, Failure f) {
        // The caller hears the result only after the code has stopped. (Unset pointer: an unexpected early
        // failure, which the Cancelled check below reports.)
        if (const auto* s = host_ptr.load()) {
            inactive_at_done = s->CodeDisplaySnapshot().state == State::Inactive;
        }
        host_done.set_value(f);
    });
    host_ptr = host.get();
    // The host's code is shown at once, with no countdown: the current scheme does not rotate. The copy value
    // is the displayed code.
    const auto shown = host->CodeDisplaySnapshot();
    REQUIRE(shown.state == State::Current);
    REQUIRE(shown.HasCode());
    REQUIRE(shown.code == host->Code());
    REQUIRE(shown.shown == shown.code.substr(0, 4) + "-" + shown.code.substr(4));
    REQUIRE_FALSE(shown.remaining_seconds.has_value());

    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // the worker is running, the code still shown
    REQUIRE(host->CodeDisplaySnapshot().code == shown.code);

    host->Cancel();
    auto result = host_done.get_future();
    REQUIRE(result.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
    REQUIRE(result.get() == Failure::Cancelled);
    REQUIRE(inactive_at_done);
    const auto after = host->CodeDisplaySnapshot();
    REQUIRE(after.state == State::Inactive);
    REQUIRE_FALSE(after.HasCode());
    REQUIRE(after.code.empty());
    host.reset(); // releases the DHT socket before the guest starts

    // A guest never shows a code.
    std::promise<Failure> guest_done;
    auto guest = Session::Join("1234 5678", options, nullptr,
                               [&](std::optional<Connection>, Failure f) { guest_done.set_value(f); });
    REQUIRE(guest->CodeDisplaySnapshot().state == State::Inactive);
    REQUIRE(guest->CodeDisplaySnapshot().code.empty());
    guest->Cancel();
    auto guest_result = guest_done.get_future();
    REQUIRE(guest_result.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
    REQUIRE(guest->CodeDisplaySnapshot().state == State::Inactive);
}

TEST_CASE("P2P LAN-word ids wait for the main record's first acknowledgement", "[network][p2p]") {
    REQUIRE_FALSE(LanWordsAdmitted(std::uint32_t{0})); // main record not yet stored anywhere
    REQUIRE(LanWordsAdmitted(std::uint32_t{1}));
    REQUIRE(LanWordsAdmitted(std::uint32_t{8}));
    REQUIRE(LanWordsAdmitted(std::nullopt)); // backend without acknowledgement counts (jech): no wait

    // The jech backend reports no counts; the default interface answers nullopt.
    std::string chosen;
    const auto jech = MakeDhtBackend("jech", chosen);
    REQUIRE(jech != nullptr);
    REQUIRE_FALSE(jech->Publication(Id20{}).has_value());
}

TEST_CASE("P2P an unavailable explicit backend fails instead of switching", "[network][p2p]") {
    if (MainlineDhtAvailable()) {
        SUCCEED("mainline is built in; the failure path is covered by builds without it");
        return;
    }
    SessionOptions options;
    options.dht_backend = "mainline";
    options.allow_loopback = true;
    std::promise<Failure> done;
    auto session = Session::Host(options, nullptr,
                                 [&](std::optional<Connection>, Failure f) { done.set_value(f); });
    auto result = done.get_future();
    REQUIRE(result.wait_for(std::chrono::seconds(30)) == std::future_status::ready);
    REQUIRE(result.get() == Failure::BackendUnavailable);
}

TEST_CASE("P2P host waits again after an unverified hint expires", "[network][p2p]") {
    // A junk entry under the guest's id (stale, forged, or from before the guest started) must not end the
    // host's room. Measured in c561a: three hosts failed this way, one 30 s before the guest started.
    const auto keys = DeriveRoomKeys("24681357", TestKdfParams);
    Handshake host{keys, Role::Host, NatClass::EndpointIndependent, MakeNonce(31)};
    Handshake guest{keys, Role::Guest, NatClass::EndpointIndependent, MakeNonce(32)};
    PunchConfig cfg;
    cfg.deadline_ms = 1'000;
    cfg.max_ms = 120'000;
    const Endpoint junk[] = {{Ip(81, 2, 69, 1), 4000}};

    SECTION("without a retry window it times out as before") {
        PunchMachine m{host, cfg};
        m.AddCandidates(junk, 1'000);
        m.Tick(2'000);
        REQUIRE(m.GetState() == PunchMachine::State::TimedOut);
    }
    SECTION("after the retry window it times out") {
        PunchMachine m{host, cfg};
        m.SetHintRetryUntil(1'500);
        m.AddCandidates(junk, 1'000);
        m.Tick(2'000);
        REQUIRE(m.GetState() == PunchMachine::State::TimedOut);
    }
    SECTION("inside the window the hint is dropped and the real guest still connects") {
        PunchMachine m{host, cfg};
        m.SetHintRetryUntil(100'000);
        m.AddCandidates(junk, 1'000);
        REQUIRE(m.GetState() == PunchMachine::State::Punching);
        m.Tick(2'000);
        REQUIRE(m.GetState() == PunchMachine::State::Waiting);
        REQUIRE(m.ExpiredHints() == 1);
        REQUIRE(m.Candidates().empty());
        m.AddCandidates(junk, 3'000); // the same hint again: not probed again
        REQUIRE(m.GetState() == PunchMachine::State::Waiting);
        REQUIRE(m.Tick(3'100).empty());

        // The guest arrives from the expired endpoint itself: an authentic datagram proves it.
        const Endpoint g = junk[0];
        auto out = m.OnDatagram(g, guest.MakeProbe(), 50'000);
        for (int i = 0; i < 4 && m.GetState() != PunchMachine::State::Lingering; ++i) {
            std::vector<Outgoing> next;
            for (const auto& o : out) {
                if (o.to != g) {
                    continue;
                }
                const auto r = guest.OnDatagram(o.data);
                if (r.reply) {
                    auto more = m.OnDatagram(g, *r.reply, 50'010 + static_cast<std::uint64_t>(i));
                    next.insert(next.end(), more.begin(), more.end());
                }
            }
            out = std::move(next);
        }
        REQUIRE(m.GetState() == PunchMachine::State::Lingering);
        REQUIRE(m.PeerEndpoint() == g);
    }
}

TEST_CASE("P2P LAN endpoint words", "[network][p2p]") {
    const auto keys = DeriveRoomKeys("13572468", TestKdfParams);
    const auto other = DeriveRoomKeys("13572469", TestKdfParams);
    const Endpoint lan{Ip(192, 168, 0, 42), 51234};
    int encoded = 0;
    for (const Role role : {Role::Host, Role::Guest}) {
        const auto words = EncodeLanEndpoint(keys, role, lan);
        if (!words) {
            continue; // a word masked to 0 (probability ~3/65536)
        }
        ++encoded;
        REQUIRE(DecodeLanEndpoint(keys, role, *words) == lan);
        // Masked: the announced ports are not the plain address words.
        REQUIRE((*words)[2] != lan.port);
        // Another code (or the other role) does not decode it.
        REQUIRE_FALSE(DecodeLanEndpoint(other, role, *words) == lan);
        const Role flipped = role == Role::Host ? Role::Guest : Role::Host;
        REQUIRE_FALSE(DecodeLanEndpoint(keys, flipped, *words) == lan);
    }
    REQUIRE(encoded >= 1);
}

TEST_CASE("P2P BEP 42 ip field", "[network][p2p]") {
    const auto ep = ParseBep42Ip(Bep42Reply(Ip(203, 0, 113, 7), 40000));
    REQUIRE(ep.has_value());
    REQUIRE(ep->ip == Ip(203, 0, 113, 7));
    REQUIRE(ep->port == 40000);

    REQUIRE_FALSE(ParseBep42Ip(Bytes("d1:rd2:id20:abcdefghij0123456789e1:t2:aa1:y1:re")));
    // Only the top-level key counts.
    REQUIRE_FALSE(ParseBep42Ip(Bytes("d1:rd2:ip6:abcdefe1:t2:aa1:y1:re")));
    // Wrong length (IPv6 form is ignored).
    REQUIRE_FALSE(ParseBep42Ip(Bytes("d2:ip4:abcd1:y1:re")));
    // Truncated input.
    REQUIRE_FALSE(ParseBep42Ip(Bytes("d2:ip6:abc")));
    REQUIRE_FALSE(ParseBep42Ip(Bytes("")));

    SECTION("transaction id and message type, for matching a response to our query") {
        const auto meta = ParseKrpcMeta(Bep42Reply(Ip(203, 0, 113, 7), 40000));
        REQUIRE(meta.has_value());
        REQUIRE(meta->type == 'r');
        REQUIRE(meta->tid_size == 2);
        REQUIRE(meta->tid[0] == 'a');
        REQUIRE(meta->tid[1] == 'a');
        REQUIRE(meta->ip.has_value());

        const auto query = ParseKrpcMeta(Bytes("d1:ad2:id20:abcdefghij0123456789e1:q4:ping1:t4:wxyz1:y1:qe"));
        REQUIRE(query.has_value());
        REQUIRE(query->type == 'q');
        REQUIRE(query->tid_size == 4);
        REQUIRE_FALSE(query->ip.has_value());

        // A transaction id longer than 8 bytes is not recorded, so such a response can never match.
        const auto long_tid = ParseKrpcMeta(Bytes("d1:t9:abcdefghi1:y1:re"));
        REQUIRE(long_tid.has_value());
        REQUIRE(long_tid->tid_size == 0);
        // Not a complete dictionary.
        REQUIRE_FALSE(ParseKrpcMeta(Bytes("d1:t2:aa1:y1:r")).has_value());
    }
    SECTION("detail for traces: query name, info_hash, values") {
        const auto q = ParseKrpcDetail(Bytes(
            "d1:ad2:id20:abcdefghij01234567899:info_hash20:ABCDEFGHIJKLMNOPQRSTe1:q9:get_peers1:t2:aa1:y1:qe"));
        REQUIRE(q.has_value());
        REQUIRE(q->meta.type == 'q');
        REQUIRE(q->query == "get_peers");
        REQUIRE(q->info_hash.has_value());
        REQUIRE((*q->info_hash)[0] == 'A');
        REQUIRE((*q->info_hash)[19] == 'T');

        // values: two 6-byte compact entries (203.0.113.7:40000 = cb 00 71 07 9c 40; 10.0.0.1:513 = 0a 00 00 01 02 01).
        REQUIRE(q->token_size == -1);
        std::string r = "d1:rd2:id20:abcdefghij01234567895:nodes0:5:token3:xyz6:valuesl6:";
        r += std::string{"\xcb\x00\x71\x07\x9c\x40", 6};
        r += "6:";
        r += std::string{"\x0a\x00\x00\x01\x02\x01", 6};
        r += "ee1:t2:aa1:y1:re";
        const auto resp = ParseKrpcDetail(Bytes(r));
        REQUIRE(resp.has_value());
        REQUIRE(resp->meta.type == 'r');
        REQUIRE(resp->has_nodes);
        REQUIRE(resp->token_size == 3);
        REQUIRE(resp->values.size() == 2);
        REQUIRE(resp->values[0] == Endpoint{Ip(203, 0, 113, 7), 40000});
        REQUIRE(resp->values[1] == Endpoint{Ip(10, 0, 0, 1), 513});
        REQUIRE_FALSE(ParseKrpcDetail(Bytes("d1:t2:aa1:y1:r")).has_value());
    }
}

TEST_CASE("P2P NAT classification", "[network][p2p]") {
    const Endpoint n1{Ip(1, 1, 1, 1), 6881}, n2{Ip(2, 2, 2, 2), 6881}, n3{Ip(3, 3, 3, 3), 6881},
        n4{Ip(4, 4, 4, 4), 6881};
    const Endpoint pub{Ip(198, 51, 100, 9), 50000};

    SECTION("fewer than three responding nodes: could not determine, not endpoint-independent") {
        NatObserver o;
        REQUIRE(o.Classify() == NatClass::Unknown);
        o.AddSample(n1, pub);
        o.AddSample(n2, pub);
        // Two agreeing nodes are not enough evidence.
        REQUIRE(o.Classify() == NatClass::Unknown);
        REQUIRE(o.Classify() != NatClass::EndpointIndependent);
        REQUIRE_FALSE(o.PublicEndpoint().has_value());
        REQUIRE(std::string{ToString(NatClass::Unknown)} == "could not determine");
        // The unknown class never makes a pair hopeless.
        REQUIRE_FALSE(IsHopeless(NatClass::Unknown, NatClass::Unknown));
    }
    SECTION("endpoint independent") {
        NatObserver o;
        o.AddSample(n1, pub);
        o.AddSample(n2, pub);
        o.AddSample(n3, pub);
        REQUIRE(o.Classify() == NatClass::EndpointIndependent);
        REQUIRE(o.PublicEndpoint() == pub);
    }
    SECTION("repeated node counts once") {
        NatObserver o;
        o.AddSample(n1, pub);
        o.AddSample(n1, Endpoint{pub.ip, 1});
        o.AddSample(n1, pub);
        REQUIRE(o.DistinctNodes() == 1);
    }
    SECTION("one outlier does not break a majority") {
        NatObserver o;
        o.AddSample(n1, pub);
        o.AddSample(n2, pub);
        o.AddSample(n3, pub);
        o.AddSample(n4, Endpoint{pub.ip, 50001});
        REQUIRE(o.Classify() == NatClass::EndpointIndependent);
    }
    SECTION("symmetric") {
        NatObserver o;
        o.AddSample(n1, Endpoint{pub.ip, 50000});
        o.AddSample(n2, Endpoint{pub.ip, 50001});
        o.AddSample(n3, Endpoint{pub.ip, 50002});
        REQUIRE(o.Classify() == NatClass::EndpointDependent);
    }
    SECTION("inconsistent addresses") {
        NatObserver o;
        o.AddSample(n1, Endpoint{Ip(198, 51, 100, 9), 50000});
        o.AddSample(n2, Endpoint{Ip(198, 51, 100, 10), 50000});
        o.AddSample(n3, Endpoint{Ip(198, 51, 100, 11), 50000});
        REQUIRE(o.Classify() == NatClass::Inconsistent);
    }
    REQUIRE(IsHopeless(NatClass::EndpointDependent, NatClass::EndpointDependent));
    REQUIRE_FALSE(IsHopeless(NatClass::EndpointDependent, NatClass::Inconsistent)); // mixed = unknown
    REQUIRE_FALSE(IsHopeless(NatClass::Inconsistent, NatClass::Inconsistent));
    REQUIRE_FALSE(IsHopeless(NatClass::EndpointDependent, NatClass::EndpointIndependent));
    REQUIRE_FALSE(IsHopeless(NatClass::Unknown, NatClass::EndpointDependent));
}

TEST_CASE("P2P peer authentication", "[network][p2p]") {
    const auto keys = DeriveRoomKeys("24681357", TestKdfParams);
    Handshake host{keys, Role::Host, NatClass::EndpointIndependent, MakeNonce(1)};
    Handshake guest{keys, Role::Guest, NatClass::EndpointDependent, MakeNonce(2)};

    SECTION("mutual verification and equal room passwords") {
        const auto probe = guest.MakeProbe();
        REQUIRE(IsP2PDatagram(probe));
        auto r1 = host.OnDatagram(probe);
        REQUIRE(r1.authentic);
        REQUIRE(r1.reply.has_value());
        // The host has seen the guest's nonce but not yet an echo of its own.
        REQUIRE_FALSE(host.Complete());

        auto r2 = guest.OnDatagram(*r1.reply);
        REQUIRE(r2.authentic);
        REQUIRE(guest.PeerVerified());
        REQUIRE(r2.reply.has_value());

        // The guest's ACK echoes the host's nonce: the host verifies the guest and answers once.
        auto r3 = host.OnDatagram(*r2.reply);
        REQUIRE(r3.authentic);
        REQUIRE(host.Complete());
        REQUIRE(guest.Complete());
        REQUIRE(r3.reply.has_value());
        // No ping-pong: a verified side does not answer further ACKs.
        auto r4 = guest.OnDatagram(*r3.reply);
        REQUIRE(r4.authentic);
        REQUIRE_FALSE(r4.reply.has_value());
        REQUIRE_FALSE(host.OnDatagram(*r2.reply).reply.has_value());

        REQUIRE(host.PeerNat() == NatClass::EndpointDependent);
        REQUIRE(guest.PeerNat() == NatClass::EndpointIndependent);
        REQUIRE(host.RoomPassword() == guest.RoomPassword());
        REQUIRE(host.RoomPassword().size() == 32);
    }
    SECTION("a wrong code is rejected") {
        const auto other = DeriveRoomKeys("24681358", TestKdfParams);
        Handshake intruder{other, Role::Guest, NatClass::Unknown, MakeNonce(3)};
        REQUIRE_FALSE(host.OnDatagram(intruder.MakeProbe()).authentic);
        REQUIRE_FALSE(host.PeerVerified());
    }
    SECTION("tampering is rejected") {
        for (std::size_t i = 0; i < guest.MakeProbe().size(); ++i) {
            auto probe = guest.MakeProbe();
            probe[i] ^= 0x01;
            REQUIRE_FALSE(host.OnDatagram(probe).authentic);
        }
        auto truncated = guest.MakeProbe();
        truncated.pop_back();
        REQUIRE_FALSE(host.OnDatagram(truncated).authentic);
    }
    SECTION("a reflected probe from our own role is rejected") {
        REQUIRE_FALSE(host.OnDatagram(host.MakeProbe()).authentic);
    }
    SECTION("an ACK that does not echo our nonce is rejected") {
        Handshake host2{keys, Role::Host, NatClass::Unknown, MakeNonce(9)};
        const auto ack_for_other_host = host2.OnDatagram(guest.MakeProbe()).reply;
        REQUIRE(ack_for_other_host.has_value());
        // The guest accepts that ACK (it echoes the guest's nonce) ...
        REQUIRE(guest.OnDatagram(*ack_for_other_host).authentic);
        // ... but the original host never accepts an ACK aimed at host2's nonce.
        Handshake guest2{keys, Role::Guest, NatClass::Unknown, MakeNonce(4)};
        const auto ack_from_guest2 = guest2.OnDatagram(host2.MakeProbe()).reply;
        REQUIRE(ack_from_guest2.has_value());
        REQUIRE_FALSE(host.OnDatagram(*ack_from_guest2).authentic);
    }
    SECTION("a probe alone does not verify; a second peer is refused once verified") {
        const auto ack = host.OnDatagram(guest.MakeProbe()).reply;
        REQUIRE(ack.has_value());
        REQUIRE_FALSE(host.PeerVerified());
        const auto guest_ack = guest.OnDatagram(*ack).reply;
        REQUIRE(guest_ack.has_value());
        REQUIRE(host.OnDatagram(*guest_ack).authentic);
        REQUIRE(host.PeerVerified());
        Handshake guest2{keys, Role::Guest, NatClass::Unknown, MakeNonce(5)};
        REQUIRE_FALSE(host.OnDatagram(guest2.MakeProbe()).authentic);
    }
    SECTION("foreign datagrams are not ours") {
        REQUIRE_FALSE(IsP2PDatagram(Bytes("d1:ad2:id20:abcdefghij0123456789e1:q4:ping1:t2:aa1:y1:qe")));
    }
}

namespace {

// A tiny NAT model for the punch machine. Each side has one public endpoint per destination (the same one
// unless it is symmetric) and a filter: a datagram from outside is accepted only when the side has sent to
// that source before (port-restricted) or to that source's address (address-restricted).
struct Side {
    Endpoint announced;
    bool symmetric = false;
    bool address_restricted = false;
    std::set<std::pair<std::uint32_t, std::uint16_t>> opened;
    std::uint16_t next_port = 0;
    std::map<std::pair<std::uint32_t, std::uint16_t>, std::uint16_t> mappings;

    Endpoint MappedFor(const Endpoint& to) {
        if (!symmetric) {
            return announced;
        }
        const auto key = std::make_pair(to.ip, to.port);
        auto it = mappings.find(key);
        if (it == mappings.end()) {
            it = mappings.emplace(key, static_cast<std::uint16_t>(announced.port + 1000 + next_port++))
                     .first;
        }
        return {announced.ip, it->second};
    }
    bool Accepts(const Endpoint& from, const Endpoint& at) const {
        // A symmetric NAT's announced port is the mapping towards the DHT nodes; only per-destination
        // mappings let the peer in.
        if (symmetric &&
            std::none_of(mappings.begin(), mappings.end(),
                         [&](const auto& m) { return m.second == at.port; })) {
            return false;
        }
        if (address_restricted) {
            return std::any_of(opened.begin(), opened.end(),
                               [&](const auto& o) { return o.first == from.ip; });
        }
        return opened.contains({from.ip, from.port});
    }
};

struct Net {
    std::uint32_t lcg = 12345;
    int loss_percent = 0;
    bool Drop() {
        lcg = lcg * 1103515245u + 12345u;
        return static_cast<int>((lcg >> 16) % 100) < loss_percent;
    }
};

struct Run {
    bool connected_a = false;
    bool connected_b = false;
    std::uint64_t ms = 0;
    std::optional<Endpoint> peer_a, peer_b;
    std::size_t datagrams = 0;
};

// junk_b: unverified public candidates B already holds before A's entry arrives (a full list).
Run Simulate(Side a, Side b, int loss, std::uint64_t b_delay_ms, PunchConfig cfg = {}, int junk_b = 0) {
    const auto keys = DeriveRoomKeys("11223344", TestKdfParams);
    Handshake ha{keys, Role::Host, NatClass::Unknown, MakeNonce(7)};
    Handshake hb{keys, Role::Guest, NatClass::Unknown, MakeNonce(8)};
    PunchMachine ma{ha, cfg};
    PunchMachine mb{hb, cfg};
    Net net{.loss_percent = loss};
    Run run;

    struct Flight {
        std::uint64_t at;
        bool to_b;
        Endpoint from, dest;
        std::vector<std::uint8_t> data;
    };
    std::vector<Flight> flights;
    const auto send = [&](Side& side, bool to_b, const std::vector<Outgoing>& out, std::uint64_t now) {
        for (const auto& o : out) {
            ++run.datagrams;
            side.opened.insert({o.to.ip, o.to.port});
            const auto from = side.MappedFor(o.to);
            if (!net.Drop()) {
                flights.push_back({now + 20, to_b, from, o.to, o.data});
            }
        }
    };

    const std::uint64_t end = cfg.deadline_ms + cfg.linger_ms + 2000;
    for (std::uint64_t now = 0; now <= end; now += 5) {
        if (now == 0) {
            const Endpoint cand[] = {b.announced};
            ma.AddCandidates(cand, now);
        }
        if (now == b_delay_ms) {
            std::vector<Endpoint> cand;
            for (int j = 0; j < junk_b; ++j) {
                cand.push_back({Ip(93, 184, 0, static_cast<std::uint8_t>(10 + j)), 6881});
            }
            cand.push_back(a.announced);
            mb.AddCandidates(cand, now);
        }
        std::vector<Flight> due;
        std::erase_if(flights, [&](Flight& f) {
            if (f.at <= now) {
                due.push_back(std::move(f));
                return true;
            }
            return false;
        });
        for (auto& f : due) {
            Side& dst = f.to_b ? b : a;
            if (!dst.Accepts(f.from, f.dest)) {
                continue;
            }
            if (f.to_b) {
                send(b, false, mb.OnDatagram(f.from, f.data, now), now);
            } else {
                send(a, true, ma.OnDatagram(f.from, f.data, now), now);
            }
        }
        send(a, true, ma.Tick(now), now);
        send(b, false, mb.Tick(now), now);
        if (ma.GetState() == PunchMachine::State::Connected &&
            mb.GetState() == PunchMachine::State::Connected) {
            break;
        }
        run.ms = now;
    }
    run.connected_a = ma.GetState() == PunchMachine::State::Connected;
    run.connected_b = mb.GetState() == PunchMachine::State::Connected;
    run.peer_a = ma.PeerEndpoint();
    run.peer_b = mb.PeerEndpoint();
    REQUIRE((!run.connected_a || ha.RoomPassword() == hb.RoomPassword()));
    return run;
}

} // namespace

TEST_CASE("P2P punching state machine", "[network][p2p]") {
    // Ordinary public-range values (simulation only; documentation ranges are refused as Special).
    const Side a{.announced = {Ip(81, 2, 69, 1), 40000}};
    const Side b{.announced = {Ip(89, 160, 20, 2), 50000}};

    SECTION("port-restricted cone on both sides, simultaneous") {
        const auto r = Simulate(a, b, 0, 0);
        REQUIRE(r.connected_a);
        REQUIRE(r.connected_b);
        REQUIRE(r.peer_a == b.announced);
        REQUIRE(r.peer_b == a.announced);
        REQUIRE(r.ms < 1500);
    }
    SECTION("the second peer starts late") {
        const auto r = Simulate(a, b, 0, 3000);
        REQUIRE(r.connected_a);
        REQUIRE(r.connected_b);
    }
    SECTION("30 percent loss") {
        const auto r = Simulate(a, b, 30, 200);
        REQUIRE(r.connected_a);
        REQUIRE(r.connected_b);
    }
    SECTION("symmetric against address-restricted learns the new port") {
        Side sa = a;
        sa.symmetric = true;
        Side sb = b;
        sb.address_restricted = true;
        const auto r = Simulate(sa, sb, 0, 0);
        REQUIRE(r.connected_a);
        REQUIRE(r.connected_b);
        REQUIRE(r.peer_b.has_value());
        REQUIRE(r.peer_b->port != a.announced.port);
    }
    SECTION("symmetric on both sides times out") {
        Side sa = a;
        sa.symmetric = true;
        Side sb = b;
        sb.symmetric = true;
        PunchConfig cfg;
        cfg.deadline_ms = 2000;
        const auto r = Simulate(sa, sb, 0, 0, cfg);
        REQUIRE_FALSE(r.connected_a);
        REQUIRE_FALSE(r.connected_b);
    }
    SECTION("no path at all times out") {
        PunchConfig cfg;
        cfg.deadline_ms = 1000;
        const auto r = Simulate(a, b, 100, 0, cfg);
        REQUIRE_FALSE(r.connected_a);
        REQUIRE_FALSE(r.connected_b);
    }
    SECTION("a full candidate list still takes the verified new port of a symmetric NAT") {
        // B holds 7 junk hints plus A's announced mapping (8 = full). A is symmetric, so A's probes come from
        // a new port that is in no list; that verified source must replace a junk hint, not be dropped.
        Side sa = a;
        sa.symmetric = true;
        Side sb = b;
        sb.address_restricted = true;
        const auto r = Simulate(sa, sb, 0, 0, {}, 7);
        REQUIRE(r.connected_a);
        REQUIRE(r.connected_b);
        REQUIRE(r.peer_b->port != a.announced.port);
    }
}

TEST_CASE("P2P punch linger survives lost final ACKs", "[network][p2p]") {
    const auto keys = DeriveRoomKeys("11223344", TestKdfParams);
    Handshake ha{keys, Role::Host, NatClass::Unknown, MakeNonce(7)};
    Handshake hb{keys, Role::Guest, NatClass::Unknown, MakeNonce(8)};
    PunchConfig cfg = SessionOptions{}.punch; // the linger (300 ms quiet), max linger 5 s
    REQUIRE(cfg.handoff_on_complete);         // shipped default: event hand-off
    cfg.handoff_on_complete = false;          // this fixture pins the legacy linger (EDEN_P2P_HANDOFF=linger)
    REQUIRE(cfg.linger_ms > 2 * cfg.interval_ms); // a peer still probing always keeps the linger alive
    PunchMachine ma{ha, cfg};
    PunchMachine mb{hb, cfg};
    const Endpoint ea{Ip(81, 2, 69, 1), 40000}, eb{Ip(89, 160, 20, 2), 50000};
    ma.AddCandidates(std::span{&eb, 1}, 0);
    mb.AddCandidates(std::span{&ea, 1}, 0);

    // A's probe reaches B; B's ACK completes A. B's own probe reaches A, but A's ACK to it is lost.
    const auto pa = ma.Tick(0);
    REQUIRE(pa.size() == 1);
    const auto ack_b = mb.OnDatagram(ea, pa[0].data, 10);
    REQUIRE(ack_b.size() == 1);
    (void)ma.OnDatagram(eb, ack_b[0].data, 20);
    REQUIRE(ma.GetState() == PunchMachine::State::Lingering);
    const std::uint64_t done = 20;

    // B keeps probing every 100 ms; every answer from A is lost until `until`.
    const auto exchange = [&](std::uint64_t from_ms, std::uint64_t until, bool deliver_after) {
        for (std::uint64_t t = from_ms; t <= until; t += 100) {
            for (const auto& o : mb.Tick(t)) {
                for (const auto& reply : ma.OnDatagram(eb, o.data, t + 10)) {
                    if (deliver_after && t >= until) {
                        (void)mb.OnDatagram(ea, reply.data, t + 20);
                    }
                }
            }
            (void)ma.Tick(t + 15);
        }
    };

    SECTION("A answers for as long as B probes, so B completes after 2.5 s of loss") {
        exchange(100, 1500, false);
        // The old fixed one-second linger would have closed A here.
        REQUIRE(ma.GetState() == PunchMachine::State::Lingering);
        exchange(1600, 2600, true);
        REQUIRE(mb.GetState() != PunchMachine::State::Punching);
        // B stops probing once complete; A ends its linger after linger_ms of quiet.
        (void)ma.Tick(2700);
        REQUIRE(ma.GetState() == PunchMachine::State::Lingering);
        (void)ma.Tick(2650 + cfg.linger_ms);
        REQUIRE(ma.GetState() == PunchMachine::State::Connected);
    }
    SECTION("the linger is capped even if B never hears an ACK") {
        exchange(100, done + cfg.max_linger_ms - 100, false);
        REQUIRE(ma.GetState() == PunchMachine::State::Lingering);
        exchange(done + cfg.max_linger_ms, done + cfg.max_linger_ms + 200, false);
        REQUIRE(ma.GetState() == PunchMachine::State::Connected);
        REQUIRE(mb.GetState() == PunchMachine::State::Punching);
    }
}

TEST_CASE("P2P event hand-off answers a lost final ACK from the ENet socket", "[network][p2p]") {
    // Either side may be the one that completes first (and whose final ACK is lost).
    const bool host_first = GENERATE(true, false);
    const Role role_a = host_first ? Role::Host : Role::Guest;
    const Role role_b = host_first ? Role::Guest : Role::Host;
    const auto keys = DeriveRoomKeys("11223344", TestKdfParams);
    Handshake ha{keys, role_a, NatClass::Unknown, MakeNonce(7)};
    Handshake hb{keys, role_b, NatClass::Unknown, MakeNonce(8)};
    PunchConfig cfg = SessionOptions{}.punch;
    cfg.handoff_on_complete = true;
    PunchMachine ma{ha, cfg};
    // A legacy guest may allow the host to finish first. Exercise recovery
    // for that case too. Two event peers always let the guest select.
    cfg.handoff_on_complete = !host_first;
    PunchMachine mb{hb, cfg};
    const Endpoint ea{Ip(81, 2, 69, 1), 40000}, eb{Ip(89, 160, 20, 2), 50000};
    ma.AddCandidates(std::span{&eb, 1}, 0);
    mb.AddCandidates(std::span{&ea, 1}, 0);

    // A's probe reaches B; B's ACK completes A, which is Connected at once (no linger). A's final ACK is lost.
    const auto pa = ma.Tick(0);
    REQUIRE(pa.size() == 1);
    const auto ack_b = mb.OnDatagram(ea, pa[0].data, 10);
    REQUIRE(ack_b.size() == 1);
    const auto final_ack = ma.OnDatagram(eb, ack_b[0].data, 20);
    REQUIRE(final_ack.size() == 1); // still produced, so the session sends it before closing the socket
    REQUIRE(ma.GetState() == PunchMachine::State::Connected);
    REQUIRE(ha.Complete());
    REQUIRE(mb.GetState() == PunchMachine::State::Punching);

    const auto frozen = ha.Freeze();
    REQUIRE(frozen.has_value());
    REQUIRE(!hb.Freeze().has_value()); // B is not complete
    auto responder = std::make_shared<DirectPathResponder>(*frozen, eb, 10'000, 3);
    void* ctx = responder.get();
    const auto offer = [&](const Endpoint& from, std::span<const std::uint8_t> data,
                           std::span<const std::uint8_t>& reply) {
        const std::uint8_t* r = nullptr;
        std::size_t n = 0;
        const bool consumed = DirectPathResponder::OnDatagram(ctx, from.ip, from.port, data.data(),
                                                              data.size(), &r, &n);
        reply = r != nullptr ? std::span<const std::uint8_t>{r, n} : std::span<const std::uint8_t>{};
        return consumed;
    };
    std::span<const std::uint8_t> reply;

    // Ordinary (ENet) traffic passes through untouched.
    const std::vector<std::uint8_t> enet_like{0x80, 0x00, 0x12, 0x34, 1, 2, 3, 4, 5, 6};
    REQUIRE(!offer(eb, enet_like, reply));
    REQUIRE(reply.empty());

    // B's next PROBE from another tuple: consumed, not answered.
    // Two recovery PROBEs fall into the rebind gap before ENet can respond.
    REQUIRE(mb.Tick(100).size() == 1);
    REQUIRE(mb.Tick(200).size() == 1);
    const auto pb = mb.Tick(300);
    REQUIRE(pb.size() == 1);
    REQUIRE(offer(Endpoint{eb.ip, static_cast<std::uint16_t>(eb.port + 1)}, pb[0].data, reply));
    REQUIRE(reply.empty());
    // B's ACK (a replay of the earlier one) from the right tuple: consumed, not answered.
    REQUIRE(offer(eb, ack_b[0].data, reply));
    REQUIRE(reply.empty());
    // A PROBE from a different session (other nonce): consumed, not answered.
    Handshake stale{keys, role_b, NatClass::Unknown, MakeNonce(9)};
    REQUIRE(offer(eb, stale.MakeProbe(), reply));
    REQUIRE(reply.empty());
    // A probe with a broken MAC: not answered.
    auto forged = pb[0].data;
    forged.back() ^= 1;
    REQUIRE(offer(eb, forged, reply));
    REQUIRE(reply.empty());

    // B's real PROBE from the verified tuple: answered with A's ACK, which completes B.
    REQUIRE(offer(eb, pb[0].data, reply));
    REQUIRE(reply.size() == FrozenHandshake::AckBytes);
    (void)mb.OnDatagram(ea, std::vector<std::uint8_t>(reply.begin(), reply.end()), 330);
    REQUIRE(hb.Complete());
    REQUIRE(hb.RoomPassword() == ha.RoomPassword());

    // Bounded: two more replies reach the cap of 3; later probes are consumed silently.
    REQUIRE(offer(eb, pb[0].data, reply));
    REQUIRE(!reply.empty());
    REQUIRE(offer(eb, pb[0].data, reply));
    REQUIRE(!reply.empty());
    REQUIRE(offer(eb, pb[0].data, reply));
    REQUIRE(reply.empty());
    const auto stats = responder->GetStats();
    REQUIRE(stats.replies == 3);
    REQUIRE(stats.ignored == 5);
    REQUIRE(stats.peer_ack == 1);
    REQUIRE(stats.ignored_probe == 4);
    REQUIRE(stats.wrong_tuple == 1);
    REQUIRE(stats.inactive == 1);
    REQUIRE(stats.other_ack == 0);
    REQUIRE(stats.other_type == 0);
    auto bad_ack = ack_b[0].data;
    bad_ack.back() ^= 1;
    REQUIRE(!frozen->IsPeerAck(bad_ack));
    REQUIRE(!frozen->IsPeerAck(final_ack[0].data));

    SECTION("retired: no answer") {
        auto r2 = std::make_shared<DirectPathResponder>(*frozen, eb);
        ctx = r2.get();
        r2->Retire();
        DirectPathResponder::OnIdle(ctx);
        REQUIRE(offer(eb, pb[0].data, reply));
        REQUIRE(reply.empty());
    }
    SECTION("expired without traffic: no answer, flagged") {
        auto r3 = std::make_shared<DirectPathResponder>(*frozen, eb, 0);
        ctx = r3.get();
        DirectPathResponder::OnIdle(ctx);
        REQUIRE(r3->GetStats().expired);
        REQUIRE(offer(eb, pb[0].data, reply));
        REQUIRE(reply.empty());
    }
}

TEST_CASE("P2P event hand-off chooses one route when paths cross", "[network][p2p]") {
    const auto keys = RoomKeys{};
    Handshake host{keys, Role::Host, NatClass::Unknown, MakeNonce(7)};
    Handshake guest{keys, Role::Guest, NatClass::Unknown, MakeNonce(8)};
    PunchConfig cfg{};
    cfg.handoff_on_complete = true;
    PunchMachine h{host, cfg}, g{guest, cfg};
    const Endpoint hosts[] = {{Ip(10, 0, 0, 1), 1}, {Ip(81, 2, 69, 1), 2}};
    const Endpoint guests[] = {{Ip(10, 0, 0, 2), 3}, {Ip(89, 160, 20, 2), 4}};
    h.AddCandidates(guests, 0);
    g.AddCandidates(hosts, 0);
    const auto hp = h.Tick(0);
    const auto gp = g.Tick(0);
    REQUIRE(hp.size() == 2);
    REQUIRE(gp.size() == 2);
    const auto guest_probe = g.OnDatagram(hosts[0], hp[0].data, 1);
    const auto host_ack = h.OnDatagram(guests[1], gp[1].data, 2);
    REQUIRE(guest_probe.size() == 1);
    REQUIRE(host_ack.size() == 1);
    const auto other_ack = h.OnDatagram(guests[0], guest_probe[0].data, 3);
    REQUIRE(other_ack.size() == 1);
    REQUIRE(!host.Complete());
    const auto guest_ack = g.OnDatagram(hosts[1], host_ack[0].data, 4);
    REQUIRE(guest_ack.size() == 1);
    REQUIRE(g.OnDatagram(hosts[0], other_ack[0].data, 5).empty());
    (void)h.OnDatagram(guests[1], guest_ack[0].data, 6);
    REQUIRE(h.PeerEndpoint() == guests[1]);
    REQUIRE(g.PeerEndpoint() == hosts[1]);
    REQUIRE(host.RoomPassword() == guest.RoomPassword());
}

// ---- V2 candidate validation ----
namespace {
Endpoint HintEp(int i) {
    return Endpoint{Ip(81, 3, static_cast<std::uint8_t>(i / 256), static_cast<std::uint8_t>(i % 256)),
                    static_cast<std::uint16_t>(1000 + i)};
}
PunchConfig V2Config() {
    PunchConfig cfg{};
    cfg.v2 = true;
    return cfg;
}
/// Ticks every `step` ms in (from, until] and returns the first time a probe went to `target` (0 if never).
std::uint64_t FirstProbeTime(PunchMachine& m, const Endpoint& target, std::uint64_t from, std::uint64_t until,
                             std::uint64_t step = 10) {
    for (std::uint64_t t = from; t <= until; t += step) {
        for (const auto& o : m.Tick(t)) {
            if (o.to == target) {
                return t;
            }
        }
    }
    return 0;
}
} // namespace

TEST_CASE("P2P V2 first probes: fake-clock wait bound with real refill and FIFO ties", "[network][p2p]") {
    const auto keys = DeriveRoomKeys("11223344", TestKdfParams);
    Handshake hs{keys, Role::Host, NatClass::Unknown, MakeNonce(1)};
    const PunchConfig cfg = V2Config();
    REQUIRE(cfg.first_credits == 8);
    REQUIRE(cfg.first_refill_per_s == 2);

    SECTION("eight ahead at empty first-send credit: the ninth arrival waits nine credits, 4.5 s") {
        PunchMachine m{hs, cfg};
        for (int i = 0; i < 8; ++i) {
            REQUIRE(m.AddHint(HintEp(i), 1, 0) == PunchMachine::InsertResult::Inserted);
        }
        REQUIRE(m.Tick(0).size() == 8); // the full bucket: eight first probes at once
        for (int i = 8; i < 16; ++i) {
            REQUIRE(m.AddHint(HintEp(i), 1, 0) == PunchMachine::InsertResult::Inserted);
        }
        const Endpoint honest = HintEp(99);
        REQUIRE(m.AddHint(honest, 1, 0) == PunchMachine::InsertResult::Inserted);
        // FIFO ties: same-time arrivals go in insertion order, one per 500 ms of refill.
        REQUIRE(FirstProbeTime(m, HintEp(8), 0, 600) == 500);
        REQUIRE(FirstProbeTime(m, honest, 600, 6000) == 4500);
        const auto s = m.GetV2Stats();
        REQUIRE(s.first_probes == 17);
    }
    SECTION("reviewer example: eight at zero, sixteen plus the honest one at +3 s: honest at +8.5 s") {
        PunchMachine m{hs, cfg};
        for (int i = 0; i < 8; ++i) {
            (void)m.AddHint(HintEp(i), 1, 0);
        }
        REQUIRE(m.Tick(0).size() == 8);
        // Retries of the first eight run on their own budget meanwhile.
        for (std::uint64_t t = 10; t < 3000; t += 10) {
            (void)m.Tick(t);
        }
        for (int i = 8; i < 24; ++i) {
            (void)m.AddHint(HintEp(i), 1, 3000);
        }
        const Endpoint honest = HintEp(99);
        (void)m.AddHint(honest, 1, 3000);
        REQUIRE(FirstProbeTime(m, honest, 3000, 12000) == 8500); // six credits at +3 s, then 2/s strict FIFO
        const auto s = m.GetV2Stats();
        REQUIRE(s.first_probes == 25);
        REQUIRE(s.retries > 0);
    }
    SECTION("corroborated hints overtake singles at most three in a row") {
        PunchMachine m{hs, cfg};
        for (int i = 0; i < 8; ++i) {
            (void)m.AddHint(HintEp(i), 1, 0);
        }
        REQUIRE(m.Tick(0).size() == 8); // empty bucket from here
        const Endpoint single = HintEp(50);
        (void)m.AddHint(single, 1, 0);
        for (int i = 60; i < 66; ++i) {
            (void)m.AddHint(HintEp(i), 2, 0);
        }
        // Three corroborated (500, 1000, 1500), then the single (2000), then the rest.
        REQUIRE(FirstProbeTime(m, single, 0, 5000) == 2000);
    }
}

TEST_CASE("P2P V2 eviction keeps fresh arrivals and lets a corroborated hint return", "[network][p2p]") {
    const auto keys = DeriveRoomKeys("11223344", TestKdfParams);
    Handshake hs{keys, Role::Guest, NatClass::Unknown, MakeNonce(2)};
    const PunchConfig cfg = V2Config();
    PunchMachine m{hs, cfg};
    for (int i = 0; i < 8; ++i) {
        (void)m.AddHint(HintEp(i), 1, 0);
    }
    REQUIRE(m.Tick(0).size() == 8); // active slots full, first-probe credit empty
    for (int i = 100; i < 100 + static_cast<int>(cfg.v2_pending_max); ++i) {
        REQUIRE(m.AddHint(HintEp(i), 1, 0) == PunchMachine::InsertResult::Inserted);
    }
    REQUIRE(m.TakeEvicted().empty());

    // Pending full: a fresh arrival always gets in; the oldest never-probed hint is evicted and reported, so
    // the DHT layer can deliver it again.
    const Endpoint fresh = HintEp(500);
    REQUIRE(m.AddHint(fresh, 1, 0) == PunchMachine::InsertResult::Inserted);
    const auto evicted = m.TakeEvicted();
    REQUIRE(evicted.size() == 1);
    REQUIRE(evicted[0] == HintEp(100));
    REQUIRE(m.GetV2Stats().overload_drops == 1);
    REQUIRE(m.AddHint(fresh, 1, 0) == PunchMachine::InsertResult::Duplicate);

    // A queued single upgraded by a second independent report moves ahead of the singles.
    REQUIRE(m.AddHint(HintEp(150), 2, 0) == PunchMachine::InsertResult::Upgraded);
    // The evicted endpoint, independently corroborated later, comes back (it was never tried).
    REQUIRE(m.AddHint(HintEp(100), 2, 0) == PunchMachine::InsertResult::Inserted);
    (void)m.TakeEvicted(); // its return evicted the next oldest never-probed hint
    REQUIRE(FirstProbeTime(m, HintEp(150), 0, 600) == 500);
    REQUIRE(FirstProbeTime(m, HintEp(100), 600, 1100) == 1000);

    // Preempted retries never spend first-probe credit and never block a fresh first probe: every first probe
    // so far came out of the first-probe budget only, at its refill rate.
    const auto s = m.GetV2Stats();
    REQUIRE(s.first_probes == 10);
    REQUIRE(s.preempted >= 2);
    REQUIRE(s.first_probes + s.retries + s.verified_probes == s.probes_sent);
}

TEST_CASE("P2P V2 a replayed PROBE is not proof of a return path", "[network][p2p]") {
    const auto keys = DeriveRoomKeys("11223344", TestKdfParams);
    Handshake hs{keys, Role::Host, NatClass::Unknown, MakeNonce(3)};
    const PunchConfig cfg = V2Config();
    PunchMachine m{hs, cfg};
    Handshake g1{keys, Role::Guest, NatClass::Unknown, MakeNonce(41)};
    const auto probe = g1.MakeProbe();
    const Endpoint s1 = HintEp(1);
    const auto probes_to = [&](const Endpoint& target, std::uint64_t from, std::uint64_t until) {
        int n = 0;
        for (std::uint64_t t = from; t <= until; t += 100) {
            for (const auto& o : m.Tick(t)) {
                n += o.to == target ? 1 : 0;
            }
        }
        return n;
    };

    // A lone PROBE: answered, its source gets priority probing, but it is not completion.
    REQUIRE(m.OnDatagram(s1, probe, 0).size() == 1);
    REQUIRE(m.GetState() == PunchMachine::State::Punching);
    REQUIRE(probes_to(s1, 100, 1000) >= 9);
    REQUIRE(!hs.Complete());
    // The priority window ends after 10 s without completion; the same PROBE replayed later is answered within
    // the rate but does not bring the source back.
    REQUIRE(probes_to(s1, 1100, 10'500) > 0);
    REQUIRE(probes_to(s1, 10'600, 12'000) == 0);
    REQUIRE(m.OnDatagram(s1, probe, 12'100).size() == 1);
    REQUIRE(probes_to(s1, 12'200, 14'000) == 0);

    // Slot eviction: more PROBE sources than verified slots; the evicted one replaying its PROBE stays out.
    std::vector<Handshake> guests;
    guests.reserve(6);
    for (int i = 0; i < 5; ++i) {
        guests.emplace_back(keys, Role::Guest, NatClass::Unknown, MakeNonce(static_cast<std::uint8_t>(50 + i)));
        (void)m.OnDatagram(HintEp(10 + i), guests.back().MakeProbe(), 20'000 + i);
    }
    REQUIRE(probes_to(HintEp(10), 20'100, 21'000) == 0); // the oldest of five lost its slot
    REQUIRE(probes_to(HintEp(14), 21'100, 22'000) >= 9);
    (void)m.OnDatagram(HintEp(10), guests[0].MakeProbe(), 22'100);
    REQUIRE(probes_to(HintEp(10), 22'200, 23'000) == 0);

    // Reply bounds: per source and in aggregate, PROBE replies included.
    int replies = 0;
    for (int i = 0; i < 30; ++i) {
        replies += static_cast<int>(m.OnDatagram(HintEp(200), probe, 30'000 + i).size());
    }
    REQUIRE(replies == static_cast<int>(cfg.replies_per_source_per_s) - 1);
    replies = 0;
    for (int i = 0; i < 200; ++i) {
        replies += static_cast<int>(m.OnDatagram(HintEp(300 + i), probe, 40'000).size());
    }
    REQUIRE(replies == static_cast<int>(cfg.replies_per_s) - 1);
    // An unverified event guest answers a PROBE with its own PROBE: those are bounded the same way.
    Handshake gh{keys, Role::Guest, NatClass::Unknown, MakeNonce(4)};
    PunchConfig gcfg = cfg;
    gcfg.handoff_on_complete = true;
    PunchMachine gm{gh, gcfg};
    Handshake hp{keys, Role::Host, NatClass::Unknown, MakeNonce(5)};
    const auto host_probe = hp.MakeProbe();
    replies = 0;
    for (int i = 0; i < 200; ++i) {
        const auto out = gm.OnDatagram(HintEp(300 + i), host_probe, 50'000);
        replies += static_cast<int>(out.size());
    }
    REQUIRE(replies == static_cast<int>(cfg.replies_per_s) - 1);
    // Nothing above handed off: completion needs an ACK echoing our current nonce.
    REQUIRE(m.GetState() == PunchMachine::State::Punching);
    REQUIRE(gm.GetState() == PunchMachine::State::Punching);
    REQUIRE(m.GetV2Stats().replies_dropped > 0);
}

TEST_CASE("P2P V2 reserves the completing reply and rejects a late ACK", "[network][p2p]") {
    const RoomKeys keys{};
    Handshake guest{keys, Role::Guest, NatClass::Unknown, MakeNonce(1)};
    Handshake host{keys, Role::Host, NatClass::Unknown, MakeNonce(2)};
    auto cfg = V2Config();
    cfg.handoff_on_complete = true;
    PunchMachine m{guest, cfg};
    m.SetRoomDeadline(5000);
    const auto opening = host.MakeProbe();
    const auto ack = host.OnDatagram(guest.MakeProbe());
    REQUIRE(ack.reply.has_value());
    SECTION("reserve a slot across both caps") {
        for (int i = 0; i < 100; ++i) {
            (void)m.OnDatagram(HintEp(1 + i / 10), opening, 1);
        }
        REQUIRE(m.GetV2Stats().replies == cfg.replies_per_s - 1);
        REQUIRE(!guest.Complete());
        const auto out = m.OnDatagram(HintEp(1), *ack.reply, 2);
        REQUIRE(out.size() == 1);
        REQUIRE(m.GetV2Stats().replies == cfg.replies_per_s);
        REQUIRE(m.GetState() == PunchMachine::State::Connected);
        REQUIRE(host.OnDatagram(out[0].data).authentic);
        REQUIRE(host.Complete());
    }
    SECTION("deadline between poll and tick") {
        REQUIRE(m.OnDatagram(HintEp(1), *ack.reply, 5000).empty());
        REQUIRE(m.GetState() == PunchMachine::State::TimedOut);
        REQUIRE(!guest.Complete());
    }
}

TEST_CASE("P2P V2 replay cannot renew priority by filling history", "[network][p2p]") {
    const RoomKeys keys{};
    Handshake host{keys, Role::Host, NatClass::Unknown, MakeNonce(1)};
    Handshake guest{keys, Role::Guest, NatClass::Unknown, MakeNonce(2)};
    auto cfg = V2Config();
    cfg.v2_seen_max = 2;
    PunchMachine m{host, cfg};
    const auto probe = guest.MakeProbe();
    for (int i = 1; i <= 3; ++i) {
        (void)m.OnDatagram(HintEp(i), probe, 0);
    }
    (void)m.Tick(cfg.verified_window_ms);
    REQUIRE(m.OnDatagram(HintEp(1), probe, cfg.verified_window_ms + 1).size() == 1);
    REQUIRE(m.Tick(cfg.verified_window_ms + 2).empty());
    REQUIRE(!host.Complete());
}

TEST_CASE("P2P V2 the room deadline alone ends punching", "[network][p2p]") {
    const auto keys = DeriveRoomKeys("11223344", TestKdfParams);
    Handshake hs{keys, Role::Guest, NatClass::Unknown, MakeNonce(6)};
    PunchMachine m{hs, V2Config()};
    m.SetRoomDeadline(200'000);
    (void)m.AddHint(HintEp(1), 1, 0);
    for (std::uint64_t t = 0; t <= 150'000; t += 1000) {
        (void)m.Tick(t); // well past the old 30 s deadline and 120 s cap
    }
    REQUIRE(m.GetState() != PunchMachine::State::TimedOut);
    // The hint expired into tried; a later delivery of it is not probed again.
    REQUIRE(m.AddHint(HintEp(1), 1, 150'000) == PunchMachine::InsertResult::Tried);
    (void)m.Tick(200'000);
    REQUIRE(m.GetState() == PunchMachine::State::TimedOut);
}

// ---- A side whose punch window expired re-arms on fresh evidence ----

TEST_CASE("P2P value deliveries: one per lookup burst, re-reports paced", "[network][p2p]") {
    ValueDeliveries d;
    using Kind = ValueDeliveries::Kind;
    const std::uint64_t v = 42;
    SECTION("re-reports off: one delivery per lookup") {
        REQUIRE(d.OnReport(v, 1, 1, 0, 0) == Kind::Admit);
        REQUIRE(d.OnReport(v, 2, 1, 0, 10) == Kind::Upgrade);
        for (std::uint64_t t = 20; t < 60'000; t += 500) {
            REQUIRE(d.OnReport(v, 8, 1, 0, t) == Kind::None);
        }
    }
    SECTION("a lookup's burst of eight reporters delivers once, plus the corroboration upgrade") {
        int deliveries = 0;
        for (std::size_t n = 1; n <= 8; ++n) {
            deliveries += d.OnReport(v, n, 1, 1000, n * 10) != Kind::None ? 1 : 0;
        }
        REQUIRE(deliveries == 2); // admit at one reporter, upgrade at two
        // The next lookup still finds the record: one re-report per interval, however many nodes answer.
        int rereports = 0;
        for (std::uint64_t t = 100; t < 10'100; t += 10) {
            const auto kind = d.OnReport(v, 8, 1, 1000, t);
            REQUIRE(kind != Kind::Admit);
            rereports += kind == Kind::Rereport ? 1 : 0;
        }
        REQUIRE(rereports == 10);
    }
    SECTION("below the reporter floor nothing is delivered; a forgotten value admits again") {
        REQUIRE(d.OnReport(v, 1, 2, 1000, 0) == Kind::None);
        REQUIRE(d.OnReport(v, 2, 2, 1000, 5) == Kind::Admit);
        d.Forget(v);
        REQUIRE(d.OnReport(v, 2, 2, 1000, 6) == Kind::Admit);
    }
}

TEST_CASE("P2P an expired hint re-arms on a re-report, without bursts or unfair first probes",
          "[network][p2p]") {
    const RoomKeys keys{};
    Handshake hs{keys, Role::Guest, NatClass::Unknown, MakeNonce(7)};
    const PunchConfig cfg = SessionOptions{}.punch;
    REQUIRE(cfg.v2);
    PunchMachine m{hs, cfg};
    m.SetRoomDeadline(90'000);
    const Endpoint host = HintEp(1);
    const auto count_to = [&](const Endpoint& target, std::uint64_t from, std::uint64_t until) {
        int n = 0;
        for (std::uint64_t t = from; t <= until; t += 10) {
            for (const auto& o : m.Tick(t)) {
                n += o.to == target ? 1 : 0;
            }
        }
        return n;
    };
    REQUIRE(m.AddHint(host, 1, 0) == PunchMachine::InsertResult::Inserted);
    REQUIRE(count_to(host, 0, 6000) == 3); // first probe, +1 s, +3 s
    REQUIRE(m.GetState() == PunchMachine::State::Waiting);
    REQUIRE(m.ExpiredHints() == 1);

    // A plain repeat stays retired (the LAN-word path re-offers its endpoint on every pass).
    REQUIRE(m.AddHint(host, 1, 6000) == PunchMachine::InsertResult::Tried);
    REQUIRE(count_to(host, 6010, 7000) == 0);

    // The running lookup reports the record again: re-armed for exactly one more hint life. Duplicate re-reports in
    // that life add nothing.
    REQUIRE(m.AddHint(host, 2, 7000, true) == PunchMachine::InsertResult::Rearmed);
    REQUIRE(m.GetState() == PunchMachine::State::Punching);
    for (int i = 0; i < 50; ++i) {
        REQUIRE(m.AddHint(host, 8, 7000, true) == PunchMachine::InsertResult::Duplicate);
    }
    REQUIRE(FirstProbeTime(m, host, 7000, 7000) == 7000); // opens at once
    int later = 0;
    for (std::uint64_t t = 7010; t <= 13'000; t += 10) {
        if (t % 500 == 0) {
            REQUIRE(m.AddHint(host, 8, t, true) != PunchMachine::InsertResult::Inserted);
        }
        for (const auto& o : m.Tick(t)) {
            later += o.to == host ? 1 : 0;
        }
    }
    REQUIRE(later >= 2); // the two retries; a re-report after expiry opened at most one more life
    REQUIRE(later <= 2 + 3);
    auto s = m.GetV2Stats();
    REQUIRE(s.first_probes == 1); // re-arms never spend first-probe credit
    REQUIRE(s.rearms >= 1);
    REQUIRE(s.rearms <= 2);
    REQUIRE(s.first_probes + s.retries + s.verified_probes + s.rearms == s.probes_sent);

    SECTION("re-armed hints never delay a fresh hint's first probe") {
        PunchMachine f{hs, cfg};
        f.SetRoomDeadline(90'000);
        for (int i = 0; i < 8; ++i) {
            (void)f.AddHint(HintEp(100 + i), 1, 0);
        }
        for (std::uint64_t t = 0; t <= 6000; t += 10) {
            (void)f.Tick(t); // eight first probes, retries, all expire
        }
        REQUIRE(f.ExpiredHints() == 8);
        for (int i = 0; i < 8; ++i) {
            REQUIRE(f.AddHint(HintEp(100 + i), 1, 6000, true) == PunchMachine::InsertResult::Rearmed);
        }
        const Endpoint fresh = HintEp(500);
        REQUIRE(f.AddHint(fresh, 1, 6000) == PunchMachine::InsertResult::Inserted);
        const auto out = f.Tick(6000);
        REQUIRE(!out.empty());
        REQUIRE(out.front().to == fresh); // the fresh first probe goes first
        REQUIRE(f.GetV2Stats().first_probes == 9);
        // Re-arm openings are bounded by the retry bucket and the free slots.
        REQUIRE(f.GetV2Stats().rearms <= cfg.retry_credits);
        REQUIRE(f.GetV2Stats().rearms + 1 <= cfg.v2_active_slots);
    }
}

TEST_CASE("P2P an inbound PROBE after the local window expired is answered and completes",
          "[network][p2p]") {
    const RoomKeys keys{};
    Handshake guest{keys, Role::Guest, NatClass::Unknown, MakeNonce(1)};
    Handshake host{keys, Role::Host, NatClass::Unknown, MakeNonce(2)};
    PunchMachine g{guest, SessionOptions{}.punch};
    g.SetRoomDeadline(90'000);
    const Endpoint h = HintEp(1);
    REQUIRE(g.AddHint(h, 1, 0) == PunchMachine::InsertResult::Inserted);
    for (std::uint64_t t = 0; t <= 6000; t += 10) {
        (void)g.Tick(t);
    }
    REQUIRE(g.GetState() == PunchMachine::State::Waiting);
    REQUIRE(g.AddHint(h, 1, 6000) == PunchMachine::InsertResult::Tried);

    // The host found our record late and punches now: its PROBE is answered (the event guest answers with its own
    // PROBE), and the source is probed every interval again.
    const auto out = g.OnDatagram(h, host.MakeProbe(), 20'000);
    REQUIRE(out.size() == 1);
    REQUIRE(out[0].to == h);
    REQUIRE(g.GetState() == PunchMachine::State::Punching);
    REQUIRE(FirstProbeTime(g, h, 20'010, 20'200) != 0);
    const auto ack = host.OnDatagram(out[0].data);
    REQUIRE(ack.reply.has_value());
    const auto final_ack = g.OnDatagram(h, *ack.reply, 20'150);
    REQUIRE(g.GetState() == PunchMachine::State::Connected);
    REQUIRE(final_ack.size() == 1);
    REQUIRE(host.OnDatagram(final_ack[0].data).authentic);
    REQUIRE(host.Complete());
}

namespace {

/// A seat behind a NAT with endpoint-independent mapping and endpoint-dependent filtering: a datagram from X gets
/// in only within `filter_ms` of our last datagram to X. With a short filter life only overlapping punch windows
/// connect, as observed on real devices.
struct Seat {
    Seat(const RoomKeys& keys, Role role, std::uint8_t seed, Endpoint pub_, Endpoint peer_, std::uint64_t deadline_ms)
        : hs{keys, role, NatClass::EndpointIndependent, MakeNonce(seed)}, pm{hs, SessionOptions{}.punch}, pub{pub_},
          peer{peer_} {
        pm.SetRoomDeadline(deadline_ms);
    }
    bool Open(const Endpoint& from, std::uint64_t now, std::uint64_t filter_ms) const {
        return std::any_of(sent_to.begin(), sent_to.end(),
                           [&](const auto& s) { return s.first == from && now <= s.second + filter_ms; });
    }
    void Sent(const Endpoint& to, std::uint64_t now) {
        const auto it = std::find_if(sent_to.begin(), sent_to.end(), [&](const auto& s) { return s.first == to; });
        if (it != sent_to.end()) {
            it->second = now;
        } else {
            sent_to.emplace_back(to, now);
        }
    }
    /// One DHT report of the peer's value through the re-report delivery rules.
    void Report(const Endpoint& value, std::size_t reporters, std::uint64_t now, std::uint64_t rereport_ms) {
        const auto kind = deliveries.OnReport((std::uint64_t{value.ip} << 16) | value.port, reporters, 1,
                                              rereport_ms, now);
        if (kind != ValueDeliveries::Kind::None) {
            (void)pm.AddHint(value, static_cast<int>(reporters), now, kind == ValueDeliveries::Kind::Rereport);
        }
    }
    bool Done() const {
        return pm.GetState() == PunchMachine::State::Connected;
    }

    Handshake hs;
    PunchMachine pm;
    Endpoint pub;
    Endpoint peer; ///< The other seat's public endpoint (its published record).
    ValueDeliveries deliveries;
    std::vector<std::pair<Endpoint, std::uint64_t>> sent_to;
    int probes_to_peer = 0; ///< Everything sent towards the peer's endpoint, delivered or not.
};

constexpr std::uint64_t FilterMs = 2000;
constexpr std::uint64_t LookupEveryMs = 2500; ///< The running lookup reports a served record in a burst this often.

/// Delivers `out` from `src` (zero latency), and every reply it causes, through both NAT filters.
void Deliver(Seat& src, std::vector<Outgoing> out, Seat* other, std::uint64_t now) {
    std::vector<std::pair<Seat*, Outgoing>> queue;
    for (auto& o : out) {
        queue.emplace_back(&src, std::move(o));
    }
    for (std::size_t i = 0; i < queue.size(); ++i) {
        Seat* from = queue[i].first;
        const Outgoing o = queue[i].second;
        from->Sent(o.to, now);
        if (o.to == from->peer) {
            ++from->probes_to_peer;
        }
        Seat* to = from == &src ? other : &src;
        if (to == nullptr || o.to != to->pub || to->Done() || !to->Open(from->pub, now, FilterMs)) {
            continue;
        }
        for (auto& r : to->pm.OnDatagram(from->pub, o.data, now)) {
            queue.emplace_back(to, std::move(r));
        }
    }
}

/// A served record seen by a running lookup from `first_ms` on: eight reporters 10 ms apart every LookupEveryMs.
std::size_t ReportersAt(std::uint64_t t, std::uint64_t first_ms) {
    if (t < first_ms) {
        return 0;
    }
    const std::uint64_t burst = (t - first_ms) / LookupEveryMs;
    const std::uint64_t k = ((t - first_ms) % LookupEveryMs) / 10;
    if (k >= 8 || (t - first_ms) % 10 != 0) {
        return 0;
    }
    return burst == 0 ? static_cast<std::size_t>(k + 1) : 8;
}

struct RowTimes {
    std::uint64_t host_ms = 0; ///< When the host connected (0: never).
    std::uint64_t guest_ms = 0;
};

/// The host opens the room at 0; the guest joins at `join_ms`. Each side's lookup first reports the other's record
/// `*_sees_ms` after the join. Runs until both connect or the guest's 90 s find window ends.
RowTimes RunRow(std::uint64_t join_ms, std::uint64_t guest_sees_ms, std::uint64_t host_sees_ms,
                std::uint64_t rereport_ms) {
    const RoomKeys keys{};
    const Endpoint host_pub{Ip(81, 1, 1, 1), 4000};
    const Endpoint guest_pub{Ip(82, 2, 2, 2), 5000};
    Seat host{keys, Role::Host, 1, host_pub, guest_pub, 15 * 60'000};
    std::optional<Seat> guest;
    RowTimes times;
    for (std::uint64_t t = 0; t <= join_ms + 90'000; t += 10) {
        if (t == join_ms) {
            guest.emplace(keys, Role::Guest, 2, guest_pub, host_pub, join_ms + 90'000);
        }
        if (guest && !guest->Done()) {
            if (const auto n = ReportersAt(t, join_ms + guest_sees_ms)) {
                guest->Report(host_pub, n, t, rereport_ms);
            }
        }
        if (guest && !host.Done()) {
            if (const auto n = ReportersAt(t, join_ms + host_sees_ms)) {
                host.Report(guest_pub, n, t, rereport_ms);
            }
        }
        if (!host.Done()) {
            Deliver(host, host.pm.Tick(t), guest ? &*guest : nullptr, t);
        }
        if (guest && !guest->Done()) {
            Deliver(*guest, guest->pm.Tick(t), &host, t);
        }
        if (host.Done() && times.host_ms == 0) {
            times.host_ms = t;
        }
        if (guest && guest->Done() && times.guest_ms == 0) {
            times.guest_ms = t;
        }
        if (times.host_ms != 0 && times.guest_ms != 0) {
            break;
        }
    }
    return times;
}

} // namespace

TEST_CASE("P2P late host: reproduction and control without re-reports", "[network][p2p]") {
    // Without re-reports: windows that do not overlap never connect, for the whole 90 s find window.
    const auto missed = RunRow(1000, 1000, 20'000, 0);
    REQUIRE(missed.host_ms == 0);
    REQUIRE(missed.guest_ms == 0);
    // Overlapping windows connect even without re-reports.
    const auto overlap = RunRow(1000, 1000, 1500, 0);
    REQUIRE(overlap.host_ms != 0);
    REQUIRE(overlap.guest_ms != 0);
}

TEST_CASE("P2P late host: both sides connect once either finds the other", "[network][p2p]") {
    // Acceptance row: the guest joins 1 s, 20 s and 60 s after the room opened; either side's lookup may be late.
    for (const std::uint64_t join : {std::uint64_t{1000}, std::uint64_t{20'000}, std::uint64_t{60'000}}) {
        for (const std::uint64_t late :
             {std::uint64_t{1000}, std::uint64_t{6000}, std::uint64_t{9000}, std::uint64_t{30'000}}) {
            for (const bool host_late : {true, false}) {
                const auto row = host_late ? RunRow(join, 1000, late, 1000) : RunRow(join, late, 1000, 1000);
                INFO("join " << join << " late " << late << " host_late " << host_late << " host "
                             << row.host_ms << " guest " << row.guest_ms);
                REQUIRE(row.host_ms != 0);
                REQUIRE(row.guest_ms != 0);
                REQUIRE(row.host_ms <= join + late + 6000);
                REQUIRE(row.guest_ms <= join + late + 6000);
            }
        }
    }
}

TEST_CASE("P2P a guest re-joining the same open room is punched again", "[network][p2p]") {
    // E1 retry: the first guest gave up; the host had punched its endpoint once and retired it. The same guest
    // joins again from the same public endpoint (same code, same derived port) with a new nonce.
    const RoomKeys keys{};
    const Endpoint host_pub{Ip(81, 1, 1, 1), 4000};
    const Endpoint guest_pub{Ip(82, 2, 2, 2), 5000};
    for (const std::uint64_t rereport_ms : {std::uint64_t{0}, std::uint64_t{1000}}) {
        Seat host{keys, Role::Host, 1, host_pub, guest_pub, 15 * 60'000};
        std::optional<Seat> guest;
        std::uint64_t host_done = 0;
        std::uint64_t guest_done = 0;
        int idle_probes = 0;
        // First guest: joins at 1 s, leaves at 4 s; the host first reports its record at 8 s. The record stays
        // served. Second guest (same endpoint) joins at 60 s and sees the host at +1 s.
        for (std::uint64_t t = 0; t <= 150'000 && !(host_done && guest_done); t += 10) {
            if (t == 1000) {
                guest.emplace(keys, Role::Guest, 3, guest_pub, host_pub, 91'000);
            }
            if (t == 4000) {
                guest.reset();
            }
            if (t == 60'000) {
                guest.emplace(keys, Role::Guest, 4, guest_pub, host_pub, 150'000);
            }
            if (guest && !guest->Done()) {
                const std::uint64_t join = t < 60'000 ? 1000 : 60'000;
                if (const auto n = ReportersAt(t, join + 1000)) {
                    guest->Report(host_pub, n, t, rereport_ms);
                }
            }
            if (!host.Done()) {
                if (const auto n = ReportersAt(t, 8000)) {
                    host.Report(guest_pub, n, t, rereport_ms);
                }
                const int before = host.probes_to_peer;
                Deliver(host, host.pm.Tick(t), guest ? &*guest : nullptr, t);
                if (t >= 14'000 && t < 60'000) {
                    idle_probes += host.probes_to_peer - before;
                }
            }
            if (guest && !guest->Done()) {
                Deliver(*guest, guest->pm.Tick(t), &host, t);
            }
            if (host.Done() && host_done == 0) {
                host_done = t;
            }
            if (guest && guest->Done() && guest_done == 0) {
                guest_done = t;
            }
        }
        INFO("rereport_ms " << rereport_ms);
        if (rereport_ms == 0) {
            REQUIRE(host_done == 0); // reproduction: the host never punches the returning guest
            REQUIRE(guest_done == 0);
            REQUIRE(idle_probes == 0);
        } else {
            REQUIRE(host_done != 0);
            REQUIRE(guest_done != 0);
            REQUIRE(host_done <= 60'000 + 1000 + 6000);
            REQUIRE(guest_done <= 60'000 + 1000 + 6000);
            // While nobody answers, the served stale record costs at most one hint life (three probes) per
            // five seconds.
            REQUIRE(idle_probes > 0);
            REQUIRE(idle_probes <= 3 * (46'000 / 5000 + 1));
        }
    }
}

// ---- Interoperability vectors (PROTOCOL.md section 9) ----
// Expected bytes were computed by an independent implementation (Python hashlib BLAKE2b and an RFC 9106
// Argon2id checked against the RFC's own vector), not by this code. A second implementation (SSC on Skyline)
// must reproduce every value.

namespace {

std::string Hex(std::span<const std::uint8_t> data) {
    static constexpr char Digits[] = "0123456789abcdef";
    std::string out;
    for (const std::uint8_t b : data) {
        out.push_back(Digits[b >> 4]);
        out.push_back(Digits[b & 15]);
    }
    return out;
}

Nonce16 Counting(std::uint8_t first) {
    Nonce16 n{};
    for (std::size_t i = 0; i < n.size(); ++i) {
        n[i] = static_cast<std::uint8_t>(first + i);
    }
    return n;
}

struct Vector {
    KdfParams kdf;
    const char* secret;
    const char* ids[2][2];  // [role][AnnounceKind]
    const char* lan_ids[2][3];
    std::uint16_t masks[2][3];
    std::uint16_t lan_ports[2];
    const char* host_probe;
    const char* guest_ack;
    const char* host_ack;
    const char* password;
};

void CheckVector(const Vector& v) {
    const auto keys = DeriveRoomKeys("12345678", v.kdf);
    REQUIRE(Hex(keys.secret) == v.secret);
    for (int r = 0; r < 2; ++r) {
        for (int k = 0; k < 2; ++k) {
            REQUIRE(Hex(keys.IdFor(static_cast<Role>(r), static_cast<AnnounceKind>(k))) == v.ids[r][k]);
        }
        for (int w = 0; w < 3; ++w) {
            REQUIRE(Hex(keys.LanIdFor(static_cast<Role>(r), w)) == v.lan_ids[r][w]);
            REQUIRE(keys.lan_masks[r][w] == v.masks[r][w]);
        }
        REQUIRE(keys.LanPortFor(static_cast<Role>(r)) == v.lan_ports[r]);
    }

    // One full exchange: host EI (1), guest symmetric (2), host nonce 00..0f, guest nonce 10..1f.
    Handshake host{keys, Role::Host, NatClass::EndpointIndependent, Counting(0x00)};
    Handshake guest{keys, Role::Guest, NatClass::EndpointDependent, Counting(0x10)};

    const auto probe = host.MakeProbe();
    REQUIRE(Hex(probe) == v.host_probe);

    auto g1 = guest.OnDatagram(probe); // a PROBE never verifies; the guest answers with an ACK
    REQUIRE(g1.authentic);
    REQUIRE(g1.reply.has_value());
    REQUIRE_FALSE(guest.PeerVerified());
    REQUIRE(Hex(*g1.reply) == v.guest_ack);

    auto h1 = host.OnDatagram(*g1.reply); // the ACK echoes the host nonce: host verified, answers once
    REQUIRE(h1.authentic);
    REQUIRE(host.PeerVerified());
    REQUIRE(host.Complete());
    REQUIRE(host.PeerNat() == NatClass::EndpointDependent);
    REQUIRE(h1.reply.has_value());
    REQUIRE(Hex(*h1.reply) == v.host_ack);

    auto g2 = guest.OnDatagram(*h1.reply); // guest verified; its single reply ACK equals its first ACK
    REQUIRE(g2.authentic);
    REQUIRE(guest.Complete());
    REQUIRE(guest.PeerNat() == NatClass::EndpointIndependent);
    REQUIRE(g2.reply.has_value());
    REQUIRE(Hex(*g2.reply) == v.guest_ack);

    auto h2 = host.OnDatagram(*g2.reply); // already verified: no reply, so ACKs do not bounce
    REQUIRE(h2.authentic);
    REQUIRE_FALSE(h2.reply.has_value());

    REQUIRE(host.RoomPassword() == v.password);
    REQUIRE(guest.RoomPassword() == v.password);
}

} // namespace

TEST_CASE("P2P interoperability vectors", "[network][p2p]") {
    SECTION("test KDF parameters (64 KiB, 1 pass)") {
        CheckVector(Vector{
            .kdf = TestKdfParams,
            .secret = "fd294285bf9bf201a31749bebe7d8b5fcaedb2c5ec75db68f199bcb191ad19f6",
            .ids = {{"3e3e3e0c540ce616935ab53f173191fa98f51dd9", "5b3aa0877d628a8ffeddae637511b91ac459c59c"},
                    {"8577c1aea0d13ff67dbfbbb649eb81a1ad8982c1", "37ff44851d121030e879f549507a977700ef89c2"}},
            .lan_ids = {{"8e6e3d2f5a42e65ebed8e6ca363e17a5c98ee96d", "a340d729a31e4862f083862844716ead75e5e29b",
                         "4ebf82dc7077de4b8c1eeb18bd1b262a34fbc177"},
                        {"6c257505660a4f0a78a6d069f07c9da6f75e26d0", "1e7bce3283670310ab3d9f910ab7c4b1c258868b",
                         "62ac874783eb01cd5867d5cef96c7c0b7f6d7f45"}},
            .masks = {{0x1a36, 0xac8e, 0x634b}, {0x0341, 0xc8b6, 0x3df9}},
            .lan_ports = {55008, 58275},
            .host_probe = "4544503201010001000102030405060708090a0b0c0d0e0f4011c92201263ba47c0d5cd6d23e8463",
            .guest_ack = "4544503201020102101112131415161718191a1b1c1d1e1f000102030405060708090a0b0c0d0e0f"
                         "397a96632f2c1de6eb62936f5d2501fa",
            .host_ack = "4544503201020001000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
                        "04ea4f057c8d241ddceb0dcf8a6c92bd",
            .password = "d0f1bb87764f570dc3a5c2eb58677314",
        });
    }
    SECTION("production KDF parameters (4 MiB, 8 passes)") {
        REQUIRE(KdfParams{}.memory_kib == 4096);
        REQUIRE(KdfParams{}.passes == 8);
        CheckVector(Vector{
            .kdf = KdfParams{},
            .secret = "809acb70ae266ebc5a0c19489065ab6504d317af3234726db47bf6d4de0685f3",
            .ids = {{"e3d523cf5b6916333fe8b1a66551bc36d402beb7", "f1ef426f6d19cc5ab5cc289659409be604624ad3"},
                    {"86700286c0e67fab00b1a12c5b8500ae0b5778b7", "2cb7b73a96214fc29ab92c8189e56acfb4bcda21"}},
            .lan_ids = {{"569ae13084fe20c115af7e244ee371968192eaa9", "0faabee4266302b27a97b076051ed4543e3bd157",
                         "b8a319a89cc2ab3fce5cbc8733ae19929813adec"},
                        {"620eb80c0c2d80befacdb60de321dab7101bbba4", "410119a85e2f5c267bf41cdbe1577dbe2548c747",
                         "e944157046a212f68b4f1261ac7e7a73ed357437"}},
            .masks = {{0x3038, 0xc0e8, 0xd73a}, {0xcd35, 0x56ba, 0x79e5}},
            .lan_ports = {59876, 52005},
            .host_probe = "4544503201010001000102030405060708090a0b0c0d0e0fb95b746ddbcfc9ba08d113316c0d8306",
            .guest_ack = "4544503201020102101112131415161718191a1b1c1d1e1f000102030405060708090a0b0c0d0e0f"
                         "988afcf015926d5ad25ac5939abc1bd3",
            .host_ack = "4544503201020001000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
                        "604630bd9a64d781dcc603580d7bc9af",
            .password = "8107df533627470c678900d1b29662a3",
        });
        // LAN words: host 192.168.1.23:50000 -> announce ports (0xc0a8, 0x0117, 0xc350) ^ masks.
        const auto keys = DeriveRoomKeys("12345678");
        const auto words = EncodeLanEndpoint(keys, Role::Host, Endpoint{Ip(192, 168, 1, 23), 50000});
        REQUIRE(words.has_value());
        REQUIRE(*words == std::array<std::uint16_t, 3>{0xf090, 0xc1ff, 0x146a});
        REQUIRE(DecodeLanEndpoint(keys, Role::Host, *words) == Endpoint{Ip(192, 168, 1, 23), 50000});
    }
}
TEST_CASE("P2P session cancel returns promptly and a new session can start", "[network][p2p]") {
    // Offline: a loopback bootstrap nobody answers. Cancelling mid-session must not wait for any timeout,
    // and the single DHT socket must be free again for the next attempt.
    SessionOptions options;
    options.bootstrap_nodes = {"127.0.0.1:9"};
    options.allow_loopback = true;
    options.same_nat_path = false;
    options.kdf = TestKdfParams;
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::atomic<int> done_calls{0};
        Failure seen = Failure::None;
        auto session = Session::Join("12345678", options, nullptr,
                                     [&](std::optional<Connection>, Failure f) {
                                         seen = f;
                                         ++done_calls;
                                     });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto t0 = std::chrono::steady_clock::now();
        session->Cancel();
        session.reset();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
                            .count();
        REQUIRE(ms < 1000);
        REQUIRE(done_calls == 1);
        REQUIRE(seen == Failure::Cancelled); // not Busy: the previous attempt released the socket
    }
}

TEST_CASE("P2P local discovery broadcast address", "[network][p2p]") {
    const auto lan = [](std::uint32_t ip, std::uint32_t mask) {
        InterfaceInfo i;
        i.ip = ip;
        i.mask = mask;
        i.up = true;
        i.broadcast = true;
        return i;
    };
    const std::uint32_t m24 = 0xffffff00u;
    SECTION("the route's own Ethernet/Wi-Fi interface") {
        const InterfaceInfo list[] = {lan(Ip(192, 168, 0, 20), m24), lan(Ip(10, 1, 2, 3), 0xffff0000u)};
        REQUIRE(PickBroadcast(list, Ip(192, 168, 0, 20)) == Ip(192, 168, 0, 255));
        REQUIRE(PickBroadcast(list, Ip(10, 1, 2, 3)) == Ip(10, 1, 255, 255));
    }
    SECTION("a DHT-learnt LAN endpoint is probed only on our own subnet") {
        auto vpn = lan(Ip(10, 8, 0, 2), m24);
        vpn.point_to_point = true;
        const InterfaceInfo list[] = {lan(Ip(192, 168, 0, 20), m24), vpn};
        const auto src = Ip(192, 168, 0, 20);
        REQUIRE(OnLanSubnet(list, src, Ip(192, 168, 0, 33)));
        REQUIRE_FALSE(OnLanSubnet(list, src, Ip(192, 168, 0, 20)));  // ourselves
        REQUIRE_FALSE(OnLanSubnet(list, src, Ip(192, 168, 0, 0)));   // network address
        REQUIRE_FALSE(OnLanSubnet(list, src, Ip(192, 168, 0, 255))); // broadcast
        REQUIRE_FALSE(OnLanSubnet(list, src, Ip(192, 168, 1, 33)));  // another private subnet
        REQUIRE_FALSE(OnLanSubnet(list, src, Ip(10, 8, 0, 9)));      // the VPN's subnet
        REQUIRE_FALSE(OnLanSubnet(list, Ip(10, 8, 0, 2), Ip(10, 8, 0, 9))); // route via a tunnel: none
    }
    SECTION("never another interface than the route's") {
        const InterfaceInfo list[] = {lan(Ip(192, 168, 0, 20), m24)};
        REQUIRE_FALSE(PickBroadcast(list, Ip(192, 168, 7, 1)).has_value());
        REQUIRE_FALSE(PickBroadcast(list, 0).has_value());
    }
    SECTION("tunnels, loopback, down or non-broadcast interfaces are refused") {
        auto vpn = lan(Ip(10, 8, 0, 2), m24);
        vpn.point_to_point = true;
        auto down = lan(Ip(192, 168, 1, 2), m24);
        down.up = false;
        auto nobc = lan(Ip(172, 16, 0, 2), m24);
        nobc.broadcast = false;
        const InterfaceInfo list[] = {vpn, down, nobc};
        REQUIRE_FALSE(PickBroadcast(list, Ip(10, 8, 0, 2)).has_value());
        REQUIRE_FALSE(PickBroadcast(list, Ip(192, 168, 1, 2)).has_value());
        REQUIRE_FALSE(PickBroadcast(list, Ip(172, 16, 0, 2)).has_value());
    }
    SECTION("public, carrier (100.64/10) and odd prefixes are refused") {
        const InterfaceInfo list[] = {lan(Ip(81, 2, 69, 1), m24), lan(Ip(100, 64, 3, 4), m24),
                                      lan(Ip(192, 168, 5, 1), 0xfffffffeu), lan(Ip(192, 168, 6, 1), 0xff00ff00u),
                                      lan(Ip(10, 9, 9, 9), 0xfe000000u)};
        REQUIRE_FALSE(PickBroadcast(list, Ip(81, 2, 69, 1)).has_value());
        REQUIRE_FALSE(PickBroadcast(list, Ip(100, 64, 3, 4)).has_value());
        REQUIRE_FALSE(PickBroadcast(list, Ip(192, 168, 5, 1)).has_value());
        REQUIRE_FALSE(PickBroadcast(list, Ip(192, 168, 6, 1)).has_value());
        REQUIRE_FALSE(PickBroadcast(list, Ip(10, 9, 9, 9)).has_value());
    }
}

// R1152: the LAN for rooms by code when a VPN owns the internet route. Interface tables as the OS lists them
// (ListInterfaces(true)) and the OS's route lookups as a table: `towards(ip)` gives the source address it would use.
TEST_CASE("P2P LAN choice while a VPN owns the internet route (R1152)", "[network][p2p]") {
    const auto lan = [](std::uint32_t ip, std::uint32_t mask, bool physical, std::uint32_t gateway = 0) {
        InterfaceInfo i;
        i.ip = ip;
        i.mask = mask;
        i.up = true;
        i.broadcast = true;
        i.physical = physical;
        i.gateway = gateway;
        return i;
    };
    const auto tunnel = [](std::uint32_t ip) {
        InterfaceInfo i;
        i.ip = ip;
        i.mask = 0xffffff00u;
        i.up = true;
        i.point_to_point = true;
        return i;
    };
    const std::uint32_t m24 = 0xffffff00u;
    const std::uint32_t m16 = 0xffff0000u;
    const auto tun = Ip(10, 8, 0, 2);
    // The OS routes each listed subnet (an interface's own address and mask) out of that interface; everything else
    // goes through the tunnel.
    const auto routes = [](std::vector<std::pair<std::uint32_t, std::uint32_t>> subnets) {
        return [subnets](std::uint32_t target) {
            for (const auto& [own, mask] : subnets) {
                if ((target & mask) == (own & mask)) {
                    return own;
                }
            }
            return Ip(10, 8, 0, 2); // the tunnel's address
        };
    };
    const auto eth = Ip(192, 168, 1, 20);
    const auto wifi = Ip(10, 0, 0, 5);

    SECTION("today: the route's own interface qualifies, the choice is unchanged") {
        const InterfaceInfo list[] = {lan(eth, m24, true, Ip(192, 168, 1, 1)), lan(wifi, m16, true, Ip(10, 0, 0, 1))};
        const auto towards = routes({{wifi, m16}});
        CHECK(PickLanSource(list, eth, towards) == eth); // rule 1 wins whatever else is there
        CHECK(PickLanSource(list, wifi, towards) == wifi);
        const InterfaceInfo plain[] = {lan(eth, m24, false)}; // not physical: rule 1 does not ask
        CHECK(PickLanSource(plain, eth, nullptr) == eth);
    }
    SECTION("tunnel + Ethernet") {
        const InterfaceInfo list[] = {tunnel(tun), lan(eth, m24, true, Ip(192, 168, 1, 1))};
        CHECK(PickLanSource(list, tun, routes({{eth, m24}})) == eth);
        CHECK(OnLanSubnet(list, eth, Ip(192, 168, 1, 33)));
        CHECK(PickBroadcast(list, eth) == Ip(192, 168, 1, 255));
    }
    SECTION("tunnel + Wi-Fi") {
        const InterfaceInfo list[] = {tunnel(tun), lan(wifi, m16, true, Ip(10, 0, 0, 1))};
        CHECK(PickLanSource(list, tun, routes({{wifi, m16}})) == wifi);
    }
    SECTION("tunnel + container bridge (not physical): none; with Ethernet as well: the Ethernet") {
        const auto bridge = lan(Ip(172, 17, 0, 1), m16, false);
        const InterfaceInfo only_bridge[] = {tunnel(tun), bridge};
        CHECK(PickLanSource(only_bridge, tun, routes({{Ip(172, 17, 0, 1), m16}})) == 0);
        const InterfaceInfo both[] = {tunnel(tun), bridge, lan(eth, m24, true, Ip(192, 168, 1, 1))};
        CHECK(PickLanSource(both, tun, routes({{Ip(172, 17, 0, 1), m16}, {eth, m24}})) == eth);
    }
    SECTION("two physical LANs: the one with its own gateway, else none (rule 3)") {
        const auto towards = routes({{eth, m24}, {wifi, m16}});
        const InterfaceInfo one_gateway[] = {tunnel(tun), lan(eth, m24, true, Ip(192, 168, 1, 1)),
                                             lan(wifi, m16, true)};
        CHECK(PickLanSource(one_gateway, tun, towards) == eth);
        const InterfaceInfo two_gateways[] = {tunnel(tun), lan(eth, m24, true, Ip(192, 168, 1, 1)),
                                              lan(wifi, m16, true, Ip(10, 0, 0, 1))};
        CHECK(PickLanSource(two_gateways, tun, towards) == 0);
        const InterfaceInfo no_gateway[] = {tunnel(tun), lan(eth, m24, true), lan(wifi, m16, true)};
        CHECK(PickLanSource(no_gateway, tun, towards) == 0);
        // Exactly one candidate needs no gateway of its own.
        const InterfaceInfo single[] = {tunnel(tun), lan(eth, m24, true)};
        CHECK(PickLanSource(single, tun, towards) == eth);
        // The same address listed twice is one candidate.
        const InterfaceInfo twice[] = {tunnel(tun), lan(eth, m24, true), lan(eth, m24, true)};
        CHECK(PickLanSource(twice, tun, towards) == eth);
    }
    SECTION("a VPN that captures the local subnet: no LAN (rule 2 asks the OS)") {
        const InterfaceInfo list[] = {tunnel(tun), lan(eth, m24, true, Ip(192, 168, 1, 1))};
        CHECK(PickLanSource(list, tun, routes({})) == 0);
        // Broadcast routed locally but hosts through the tunnel, or the other way round: none either.
        const auto broadcast_only = [&](std::uint32_t t) { return t == Ip(192, 168, 1, 255) ? eth : tun; };
        CHECK(PickLanSource(list, tun, broadcast_only) == 0);
        const auto hosts_only = [&](std::uint32_t t) {
            return (t & m24) == (eth & m24) && t != Ip(192, 168, 1, 255) ? eth : tun;
        };
        CHECK(PickLanSource(list, tun, hosts_only) == 0);
        CHECK(PickLanSource(list, tun, nullptr) == 0); // no route lookup: no LAN
    }
    SECTION("carrier-grade, public, odd prefixes, down or point-to-point physical interfaces: none") {
        const auto towards = [](std::uint32_t t) {
            // Each candidate's own subnet goes out of it.
            if ((t & 0xffc00000u) == Ip(100, 64, 0, 0)) {
                return Ip(100, 64, 1, 2);
            }
            if ((t & 0xffffff00u) == Ip(81, 2, 69, 0)) {
                return Ip(81, 2, 69, 1);
            }
            if ((t & 0xff000000u) == Ip(10, 0, 0, 0)) {
                return Ip(10, 1, 2, 3);
            }
            return Ip(10, 8, 0, 2);
        };
        auto down = lan(Ip(192, 168, 9, 2), m24, true);
        down.up = false;
        const InterfaceInfo list[] = {tunnel(tun), lan(Ip(100, 64, 1, 2), m16, true), lan(Ip(81, 2, 69, 1), m24, true),
                                      lan(Ip(10, 1, 2, 3), 0xff000000u, true) /* /8: the adapter refuses */, down};
        CHECK(PickLanSource(list, tun, towards) == 0);
    }
    SECTION("Android: the physical flag cannot be read, so the choice is as today") {
        const InterfaceInfo list[] = {tunnel(tun), lan(wifi, m16, false, Ip(10, 0, 0, 1))};
        CHECK(PickLanSource(list, tun, routes({{wifi, m16}})) == 0);
    }
    SECTION("no internet route at all: the one physical LAN") {
        const InterfaceInfo list[] = {lan(eth, m24, true)};
        CHECK(PickLanSource(list, 0, routes({{eth, m24}})) == eth);
    }

    // R1154 A2, rule 1b: a VPN's TAP adapter reports Ethernet (broadcast, not point-to-point), owns the internet
    // route and passes rule 1, but is not hardware.
    const auto tap = lan(tun, m24, false);
    SECTION("1b: tap-like tunnel + Ethernet: the Ethernet") {
        const InterfaceInfo list[] = {tap, lan(eth, m24, true, Ip(192, 168, 1, 1))};
        CHECK(PickLanSource(list, tun, routes({{eth, m24}})) == eth);
        // The VPN took the old default route away, so the Ethernet's gateway reads 0: still the one physical LAN.
        const InterfaceInfo no_gateway[] = {tap, lan(eth, m24, true)};
        CHECK(PickLanSource(no_gateway, tun, routes({{eth, m24}})) == eth);
        // The VPN captures the house's subnet, or the OS cannot be asked: rule 1 as before.
        CHECK(PickLanSource(list, tun, routes({})) == tun);
        CHECK(PickLanSource(list, tun, nullptr) == tun);
    }
    SECTION("1b: tap-like tunnel alone: rule 1 as before") {
        const InterfaceInfo list[] = {tap};
        CHECK(PickLanSource(list, tun, routes({})) == tun);
    }
    SECTION("1b: a bridge whose member has no address: the bridge, as before") {
        const auto bridge = lan(eth, m24, false, Ip(192, 168, 1, 1));
        const InterfaceInfo list[] = {bridge, lan(0, 0, true) /* the member, were it listed */};
        CHECK(PickLanSource(list, eth, routes({{eth, m24}})) == eth);
        // A container bridge beside it is not physical either.
        const InterfaceInfo containers[] = {bridge, lan(Ip(172, 17, 0, 1), m16, false)};
        CHECK(PickLanSource(containers, eth, routes({{eth, m24}, {Ip(172, 17, 0, 1), m16}})) == eth);
    }
    SECTION("1b: two physical LANs beside the tap: the only one with a gateway of its own, else rule 1") {
        const auto towards = routes({{eth, m24}, {wifi, m16}});
        const InterfaceInfo one_gateway[] = {tap, lan(eth, m24, true, Ip(192, 168, 1, 1)), lan(wifi, m16, true)};
        CHECK(PickLanSource(one_gateway, tun, towards) == eth);
        const InterfaceInfo two_gateways[] = {tap, lan(eth, m24, true, Ip(192, 168, 1, 1)),
                                              lan(wifi, m16, true, Ip(10, 0, 0, 1))};
        CHECK(PickLanSource(two_gateways, tun, towards) == tun);
        const InterfaceInfo no_gateway[] = {tap, lan(eth, m24, true), lan(wifi, m16, true)};
        CHECK(PickLanSource(no_gateway, tun, towards) == tun);
    }
    SECTION("1b: the physical flag cannot be read: rule 1 as before") {
        const InterfaceInfo list[] = {tap, lan(wifi, m16, false, Ip(10, 0, 0, 1))};
        CHECK(PickLanSource(list, tun, routes({{wifi, m16}})) == tun);
    }
    SECTION("1b: a route on real hardware asks the OS nothing") {
        bool asked = false;
        const auto towards = [&](std::uint32_t) {
            asked = true;
            return wifi;
        };
        const InterfaceInfo list[] = {lan(eth, m24, true, Ip(192, 168, 1, 1)), lan(wifi, m16, true, Ip(10, 0, 0, 1))};
        CHECK(PickLanSource(list, eth, towards) == eth);
        CHECK_FALSE(asked);
    }
}
