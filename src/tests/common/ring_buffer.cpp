// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

import common.container;
import common.types;
import common;

namespace Common {

TEST_CASE("RingBuffer: Basic Tests", "[common]") {
    RingBuffer<char, 4> buf;

    // Pushing values into a ring buffer with space should succeed.
    for (std::size_t i = 0; i < 4; i++) {
        const char elem = static_cast<char>(i);
        const std::size_t count = buf.Push(&elem, 1);
        REQUIRE(count == 1U);
    }

    REQUIRE(buf.Size() == 4U);

    // Pushing values into a full ring buffer should fail.
    {
        const char elem = static_cast<char>(42);
        const std::size_t count = buf.Push(&elem, 1);
        REQUIRE(count == 0U);
    }

    REQUIRE(buf.Size() == 4U);

    // Popping multiple values from a ring buffer with values should succeed.
    {
        const std::vector<char> popped = buf.Pop(2);
        REQUIRE(popped.size() == 2U);
        REQUIRE(popped[0] == 0);
        REQUIRE(popped[1] == 1);
    }

    REQUIRE(buf.Size() == 2U);

    // Popping a single value from a ring buffer with values should succeed.
    {
        const std::vector<char> popped = buf.Pop(1);
        REQUIRE(popped.size() == 1U);
        REQUIRE(popped[0] == 2);
    }

    REQUIRE(buf.Size() == 1U);

    // Pushing more values than space available should partially succeed.
    {
        std::vector<char> to_push(6);
        std::iota(to_push.begin(), to_push.end(), static_cast<char>(88));
        const std::size_t count = buf.Push(to_push);
        REQUIRE(count == 3U);
    }

    REQUIRE(buf.Size() == 4U);

    // Doing an unlimited pop should pop all values.
    {
        const std::vector<char> popped = buf.Pop();
        REQUIRE(popped.size() == 4U);
        REQUIRE(popped[0] == 3);
        REQUIRE(popped[1] == 88);
        REQUIRE(popped[2] == 89);
        REQUIRE(popped[3] == 90);
    }

    REQUIRE(buf.Size() == 0U);
}

TEST_CASE("RingBuffer: Threaded Test", "[common]") {
    RingBuffer<char, 8> buf;
    const char seed = 42;
    const std::size_t count = 1000000;
    std::size_t full = 0;
    std::size_t empty = 0;

    // Catch2 assertions are not thread-safe, so the workers do not assert. Each one records its first failure and
    // stops; the shared flag stops the other one too, so neither waits forever for the stopped one. This thread
    // asserts after both joins.
    std::atomic<bool> stop{false};
    std::string producer_failure;
    std::string consumer_failure;
    const auto fail = [&stop](std::string& record, const std::string& what, std::size_t i) {
        record = what + " at item " + std::to_string(i);
        stop.store(true, std::memory_order_relaxed);
    };

    const auto next_value = [](std::array<char, 2>& value) {
        value[0] += 1;
        value[1] += 2;
    };

    std::thread producer{[&] {
        std::array<char, 2> value = {seed, seed};
        std::size_t i = 0;
        while (i < count && !stop.load(std::memory_order_relaxed)) {
            if (const std::size_t c = buf.Push(&value[0], 2); c > 0) {
                if (c != 2U) {
                    fail(producer_failure, "Push stored " + std::to_string(c) + " values, expected 2", i);
                    break;
                }
                i++;
                next_value(value);
            } else {
                full++;
                std::this_thread::yield();
            }
        }
    }};

    std::thread consumer{[&] {
        std::array<char, 2> value = {seed, seed};
        std::size_t i = 0;
        while (i < count && !stop.load(std::memory_order_relaxed)) {
            if (const std::vector<char> v = buf.Pop(2); v.size() > 0) {
                if (v.size() != 2U) {
                    fail(consumer_failure, "Pop returned " + std::to_string(v.size()) + " values, expected 2", i);
                    break;
                }
                if (v[0] != value[0]) {
                    fail(consumer_failure, "first value " + std::to_string(int{v[0]}) + ", expected " +
                                               std::to_string(int{value[0]}), i);
                    break;
                }
                if (v[1] != value[1]) {
                    fail(consumer_failure, "second value " + std::to_string(int{v[1]}) + ", expected " +
                                               std::to_string(int{value[1]}), i);
                    break;
                }
                i++;
                next_value(value);
            } else {
                empty++;
                std::this_thread::yield();
            }
        }
    }};

    producer.join();
    consumer.join();

    REQUIRE(producer_failure == std::string{});
    REQUIRE(consumer_failure == std::string{});
    REQUIRE(buf.Size() == 0U);
    printf("RingBuffer: Threaded Test: full: %zu, empty: %zu\n", full, empty);
}

} // namespace Common
