// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/room_code.h"

#include <algorithm>
#include <array>
#include <string>
#include <utility>
#include <vector>

#include "monocypher.h"
#include "network/p2p/os_random.h"

#ifdef EDEN_P2P_ROOM_V3
#include "eden_room_v3.h"
#endif

namespace Network::P2P {

namespace {
constexpr std::string_view KdfSalt = "eden-p2p-room-v1"; // 16 bytes, fixed so both peers derive the same key
static_assert(KdfSalt.size() == 16);

#ifdef EDEN_P2P_ROOM_V3
std::uint32_t CodeEntropy(void* /*context*/, std::uint8_t* out, std::size_t size) {
    return OsRandomBytes(out, size) ? 0 : 1;
}
#endif
} // namespace

// The code grammar (alphabet, separators, O/I/L mapping, length) lives in the adapter only; these wrappers
// hold no copy of it. A build without the secure room has no grammar, so every code is refused there.

std::optional<std::string> GenerateRoomCode() {
#ifdef EDEN_P2P_ROOM_V3
    std::array<std::uint8_t, RoomCodeLength> out{};
    if (eden_room_code_generate(&CodeEntropy, nullptr, out.data()) != EDEN_DHT_OK) {
        return std::nullopt;
    }
    std::string code(out.begin(), out.end());
    crypto_wipe(out.data(), out.size());
    return code;
#else
    return std::nullopt;
#endif
}

std::optional<std::string> NormalizeRoomCode(std::string_view input) {
#ifdef EDEN_P2P_ROOM_V3
    std::array<std::uint8_t, RoomCodeLength> out{};
    const auto rc = eden_room_code_canonicalize(reinterpret_cast<const std::uint8_t*>(input.data()),
                                                input.size(), out.data());
    if (rc != EDEN_DHT_OK) {
        return std::nullopt; // the adapter zeroes the buffer on error
    }
    std::string code(out.begin(), out.end());
    crypto_wipe(out.data(), out.size());
    return code;
#else
    (void)input;
    return std::nullopt;
#endif
}

std::optional<std::string> DisplayRoomCode(std::string_view canonical) {
#ifdef EDEN_P2P_ROOM_V3
    if (canonical.size() != RoomCodeLength) {
        return std::nullopt;
    }
    std::array<std::uint8_t, RoomCodeLength> in{};
    std::copy(canonical.begin(), canonical.end(), in.begin());
    std::array<std::uint8_t, RoomCodeLength + 1> out{};
    const auto rc = eden_room_code_display(in.data(), out.data());
    crypto_wipe(in.data(), in.size());
    if (rc != EDEN_DHT_OK) {
        return std::nullopt;
    }
    std::string shown(out.begin(), out.end());
    crypto_wipe(out.data(), out.size());
    return shown;
#else
    (void)canonical;
    return std::nullopt;
#endif
}

std::string RoomCodeEntryText(std::string_view typed, bool grew) {
    std::string text(typed);
    for (char& ch : text) {
        if (ch >= 'a' && ch <= 'z') {
            ch = static_cast<char>(ch - 'a' + 'A'); // ASCII only: no locale, no multi-byte case expansion
        }
    }
    if (grew) {
        if (auto canonical = NormalizeRoomCode(text)) {
            if (auto shown = DisplayRoomCode(*canonical)) {
                crypto_wipe(canonical->data(), canonical->size());
                crypto_wipe(text.data(), text.size());
                return std::move(*shown);
            }
            crypto_wipe(canonical->data(), canonical->size());
        }
    }
    return text;
}

std::string NicknameFromProfileName(std::string_view profile_name) {
    constexpr std::size_t MaxNickname = 20;
    constexpr std::size_t MinNickname = 4;
    std::string nickname;
    for (const char ch : profile_name) {
        const bool allowed = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                             ch == '.' || ch == '_' || ch == ' ' || ch == '-';
        if (allowed && !(ch == ' ' && nickname.empty())) {
            nickname.push_back(ch);
        }
    }
    if (nickname.size() > MaxNickname) {
        nickname.resize(MaxNickname);
    }
    while (!nickname.empty() && nickname.back() == ' ') {
        nickname.pop_back();
    }
    return nickname.size() >= MinNickname ? nickname : std::string{};
}

void KeyedHash(const Key32& key, std::string_view label, const void* data, std::size_t size,
               std::uint8_t* out, std::size_t out_size) {
    crypto_blake2b_ctx ctx;
    crypto_blake2b_keyed_init(&ctx, out_size, key.data(), key.size());
    const std::uint8_t label_size = static_cast<std::uint8_t>(label.size());
    crypto_blake2b_update(&ctx, &label_size, 1);
    crypto_blake2b_update(&ctx, reinterpret_cast<const std::uint8_t*>(label.data()), label.size());
    if (size > 0) {
        crypto_blake2b_update(&ctx, static_cast<const std::uint8_t*>(data), size);
    }
    crypto_blake2b_final(&ctx, out);
}

RoomKeys DeriveRoomKeys(std::string_view code, const KdfParams& params) {
    RoomKeys keys;
    const std::uint32_t blocks = params.memory_kib < 8 ? 8 : params.memory_kib;
    std::vector<std::uint8_t> work(static_cast<std::size_t>(blocks) * 1024);

    crypto_argon2_config config{};
    config.algorithm = CRYPTO_ARGON2_ID;
    config.nb_blocks = blocks;
    config.nb_passes = params.passes == 0 ? 1 : params.passes;
    config.nb_lanes = 1;

    crypto_argon2_inputs inputs{};
    inputs.pass = reinterpret_cast<const std::uint8_t*>(code.data());
    inputs.pass_size = static_cast<std::uint32_t>(code.size());
    inputs.salt = reinterpret_cast<const std::uint8_t*>(KdfSalt.data());
    inputs.salt_size = static_cast<std::uint32_t>(KdfSalt.size());

    crypto_argon2(keys.secret.data(), static_cast<std::uint32_t>(keys.secret.size()), work.data(),
                  config, inputs, crypto_argon2_no_extras);
    crypto_wipe(work.data(), work.size());

    constexpr std::string_view Labels[2][2] = {{"dht host punchable", "dht host symmetric"},
                                               {"dht guest punchable", "dht guest symmetric"}};
    for (int kind = 0; kind < 2; ++kind) {
        KeyedHash(keys.secret, Labels[0][kind], nullptr, 0, keys.host_ids[kind].data(), 20);
        KeyedHash(keys.secret, Labels[1][kind], nullptr, 0, keys.guest_ids[kind].data(), 20);
    }
    for (int r = 0; r < 2; ++r) {
        const std::string_view who = r == 0 ? "host" : "guest";
        std::uint8_t mask[2 * RoomKeys::LanWords];
        KeyedHash(keys.secret, r == 0 ? "lan mask host" : "lan mask guest", nullptr, 0, mask,
                  sizeof(mask));
        for (int w = 0; w < RoomKeys::LanWords; ++w) {
            const std::uint8_t index = static_cast<std::uint8_t>(w);
            const std::string label = std::string{"dht "} + std::string{who} + " lan word";
            KeyedHash(keys.secret, label, &index, 1, keys.lan_ids[r][w].data(), 20);
            keys.lan_masks[r][w] = static_cast<std::uint16_t>((mask[2 * w] << 8) | mask[2 * w + 1]);
        }
        std::uint8_t port[2];
        KeyedHash(keys.secret, r == 0 ? "lan port host" : "lan port guest", nullptr, 0, port, sizeof(port));
        keys.lan_ports[r] = static_cast<std::uint16_t>(49152 + (((port[0] << 8) | port[1]) % 16384));
    }
    return keys;
}

std::optional<std::array<std::uint16_t, 3>> EncodeLanEndpoint(const RoomKeys& keys, Role role,
                                                              const Endpoint& lan) {
    const int r = static_cast<int>(role);
    const std::array<std::uint16_t, 3> words{static_cast<std::uint16_t>(lan.ip >> 16),
                                             static_cast<std::uint16_t>(lan.ip & 0xffff), lan.port};
    std::array<std::uint16_t, 3> out{};
    for (int w = 0; w < 3; ++w) {
        out[w] = static_cast<std::uint16_t>(words[w] ^ keys.lan_masks[r][w]);
        if (out[w] == 0) {
            return std::nullopt;
        }
    }
    return out;
}

Endpoint DecodeLanEndpoint(const RoomKeys& keys, Role role, const std::array<std::uint16_t, 3>& ports) {
    const int r = static_cast<int>(role);
    std::uint16_t w[3];
    for (int i = 0; i < 3; ++i) {
        w[i] = static_cast<std::uint16_t>(ports[i] ^ keys.lan_masks[r][i]);
    }
    return Endpoint{(std::uint32_t{w[0]} << 16) | w[1], w[2]};
}

} // namespace Network::P2P
