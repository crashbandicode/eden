// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// E2 (M3b): one reader per socket. During a hand-over the new generation's ENet host reads the shared socket and
// diverts the datagrams of the old generation's server tuple into this inbox; the old host no longer receives
// (ENetHost::noReceive) and its own thread injects them (enet_host_inject), so each ENet host stays on one thread.
//
// Bounded and allocated once: Capacity slots of SlotBytes each. A full inbox or a larger datagram is dropped and
// counted (ENet resends reliable traffic; unreliable game datagrams are lost). Push never blocks or allocates, as the
// raw intercept requires.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>

namespace Network {

class DatagramInbox {
public:
    static constexpr std::size_t Capacity = 64;
    static constexpr std::size_t SlotBytes = 1500;

    /// The sender every datagram in this inbox came from (host order), fixed for the inbox's life. `tunnel_only`: the
    /// old connection runs in a member's tunnel, so only what the tunnel opened is its; raw datagrams from that address
    /// belong to the new connection (the member that carried it can be the new host).
    DatagramInbox(std::uint32_t from_ip, std::uint16_t from_port, bool tunnel_only = false)
        : ip{from_ip}, port{from_port}, tunneled{tunnel_only}, slots{std::make_unique<Slots>()} {}

    bool TunnelOnly() const {
        return tunneled;
    }

    std::uint32_t FromIp() const {
        return ip;
    }
    std::uint16_t FromPort() const {
        return port;
    }

    /// Copies one datagram in; false when it was dropped (full or oversize), which is counted. Any thread.
    bool Push(const std::uint8_t* data, std::size_t size) noexcept {
        if (closed.load(std::memory_order_acquire)) {
            late.fetch_add(1, std::memory_order_relaxed); // the old host retired: never delivered to anyone
            return false;
        }
        if (size > SlotBytes) {
            dropped_oversize.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        {
            std::lock_guard lock{mutex};
            if (count == Capacity) {
                dropped_full.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            auto& slot = (*slots)[(head + count) % Capacity];
            std::memcpy(slot.bytes.data(), data, size);
            slot.size = static_cast<std::uint16_t>(size);
            ++count;
        }
        accepted.fetch_add(1, std::memory_order_relaxed);
        ready.notify_one();
        return true;
    }

    /// Waits until a datagram is queued or the time passed (the old host's service slice).
    void WaitFor(std::chrono::milliseconds limit) {
        std::unique_lock lock{mutex};
        ready.wait_for(lock, limit, [this] { return count != 0; });
    }

    /// Hands every queued datagram, oldest first, to fn(data, size) on the calling thread. fn runs outside the lock
    /// on a copy, so the reader may push meanwhile. Returns how many were handed over.
    template <typename Fn>
    std::size_t Drain(Fn&& fn) {
        std::size_t handed = 0;
        std::array<std::uint8_t, SlotBytes> copy;
        for (;;) {
            std::size_t size = 0;
            {
                std::lock_guard lock{mutex};
                if (count == 0) {
                    return handed;
                }
                const auto& slot = (*slots)[head];
                size = slot.size;
                std::memcpy(copy.data(), slot.bytes.data(), size);
                head = (head + 1) % Capacity;
                --count;
            }
            fn(copy.data(), size);
            ++handed;
        }
    }

    std::size_t Queued() const {
        std::lock_guard lock{mutex};
        return count;
    }

    /// The old host retired: what is queued is discarded (counted as late) and later pushes are refused.
    void Close() noexcept {
        closed.store(true, std::memory_order_release);
        std::lock_guard lock{mutex};
        late.fetch_add(count, std::memory_order_relaxed);
        count = 0;
    }

    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> dropped_full{0};
    std::atomic<std::uint64_t> dropped_oversize{0};
    std::atomic<std::uint64_t> late{0};

private:
    struct Slot {
        std::uint16_t size = 0;
        std::array<std::uint8_t, SlotBytes> bytes{};
    };
    using Slots = std::array<Slot, Capacity>;

    const std::uint32_t ip;
    const std::uint16_t port;
    const bool tunneled;
    std::atomic<bool> closed{false};
    mutable std::mutex mutex;
    std::condition_variable ready;
    std::unique_ptr<Slots> slots;
    std::size_t head = 0;
    std::size_t count = 0;
};

} // namespace Network
