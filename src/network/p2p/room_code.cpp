// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/room_code.h"

#include <vector>

#include "monocypher.h"
#include "network/p2p/os_random.h"

namespace Network::P2P {

namespace {
constexpr std::string_view KdfSalt = "eden-p2p-room-v1"; // 16 bytes, fixed so both peers derive the same key
static_assert(KdfSalt.size() == 16);
} // namespace

std::optional<std::string> GenerateRoomCode() {
    // Rejection sampling keeps the code uniform over 00000000..99999999.
    constexpr std::uint32_t Range = 100'000'000;
    constexpr std::uint32_t Limit = (0xFFFFFFFFu / Range) * Range;
    for (int attempt = 0; attempt < 64; ++attempt) {
        std::uint32_t value = 0;
        if (!OsRandomBytes(&value, sizeof(value))) {
            return std::nullopt;
        }
        if (value >= Limit) {
            continue;
        }
        value %= Range;
        std::string code(RoomCodeDigits, '0');
        for (std::size_t i = RoomCodeDigits; i-- > 0;) {
            code[i] = static_cast<char>('0' + value % 10);
            value /= 10;
        }
        return code;
    }
    return std::nullopt;
}

std::optional<std::string> NormalizeRoomCode(std::string_view input) {
    std::string digits;
    for (const char c : input) {
        if (c >= '0' && c <= '9') {
            digits.push_back(c);
        } else if (c != ' ' && c != '-') {
            return std::nullopt;
        }
    }
    if (digits.size() != RoomCodeDigits) {
        return std::nullopt;
    }
    return digits;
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
    KeyedHash(keys.secret, "dht host lan port", nullptr, 0, keys.lan_ids[0].data(), 20);
    KeyedHash(keys.secret, "dht guest lan port", nullptr, 0, keys.lan_ids[1].data(), 20);
    return keys;
}

} // namespace Network::P2P
