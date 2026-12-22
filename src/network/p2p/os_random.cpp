// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network/p2p/os_random.h"

#include <cstdint>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#elif defined(__APPLE__)
#include <stdlib.h>
#elif defined(__ANDROID__) && __ANDROID_API__ < 28
// Bionic declares getrandom() only from API 28 (the chromeOS flavor targets API 24).
// arc4random_buf is available at every API level and is a kernel-seeded ChaCha20 CSPRNG.
#include <stdlib.h>
#define EDEN_P2P_OS_RANDOM_ARC4 1
#else
#include <cerrno>
#include <sys/random.h>
#endif

namespace Network::P2P {

bool OsRandomBytes(void* buffer, std::size_t size) {
#ifdef _WIN32
    return BCryptGenRandom(nullptr, static_cast<PUCHAR>(buffer), static_cast<ULONG>(size),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__APPLE__) || defined(EDEN_P2P_OS_RANDOM_ARC4)
    arc4random_buf(buffer, size);
    return true;
#else
    auto* out = static_cast<std::uint8_t*>(buffer);
    while (size > 0) {
        const ssize_t got = getrandom(out, size, 0);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        out += got;
        size -= static_cast<std::size_t>(got);
    }
    return true;
#endif
}

} // namespace Network::P2P
