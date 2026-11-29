// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/recording/annexb.h"
#include "video_core/recording/frame_pacer.h"
#include "video_core/recording/nv12.h"

using namespace VideoCore::Recording;

TEST_CASE("Frame pacer follows the nearest presentation grid", "[recording]") {
    SECTION("60 on 60") {
        FramePacer pacer{60};
        int accepted = 0;
        for (s64 i = 0; i < 600; ++i) {
            accepted += pacer.Accept(i * 1000000 / 60) ? 1 : 0;
        }
        REQUIRE(accepted == 600);
    }
    SECTION("jittered 60 on 60") {
        FramePacer pacer{60};
        int accepted = 0;
        for (s64 i = 0; i < 600; ++i) {
            const s64 jitter = i == 0 ? 0 : ((i % 2 == 0) ? 3000 : -3000);
            accepted += pacer.Accept(i * 1000000 / 60 + jitter) ? 1 : 0;
        }
        REQUIRE(accepted == 600);
    }
    SECTION("30 on 60") {
        FramePacer pacer{30};
        int accepted = 0;
        for (s64 i = 0; i < 600; ++i) {
            accepted += pacer.Accept(i * 1000000 / 60) ? 1 : 0;
        }
        REQUIRE(accepted == 300);
    }
    SECTION("60 on 120") {
        FramePacer pacer{60};
        int accepted = 0;
        for (s64 i = 0; i < 600; ++i) {
            accepted += pacer.Accept(i * 1000000 / 120) ? 1 : 0;
        }
        REQUIRE(accepted == 300);
    }
    SECTION("gap") {
        FramePacer pacer{60};
        REQUIRE(pacer.Accept(0));
        REQUIRE_FALSE(pacer.Accept(1000));
        REQUIRE(pacer.Accept(101000));
    }
}

TEST_CASE("NV12 conversion uses BT.709 limited range", "[recording]") {
    constexpr u32 w = 8, h = 4;
    const auto check_color = [](u8 b, u8 g, u8 r, u8 expected_y, u8 expected_u, u8 expected_v) {
        std::vector<u8> src(w * h * 4);
        for (std::size_t i = 0; i < src.size(); i += 4) {
            src[i] = b;
            src[i + 1] = g;
            src[i + 2] = r;
            src[i + 3] = 255;
        }
        std::vector<u8> y(w * h, 0xcd), uv(w * h / 2, 0xcd);
        BgraToNv12(src.data(), w * 4, false, w, h, y.data(), w, uv.data(), w);
        CHECK(std::all_of(y.begin(), y.end(), [expected_y](u8 v) { return v == expected_y; }));
        for (std::size_t i = 0; i < uv.size(); i += 2) {
            CHECK(uv[i] == expected_u);
            CHECK(uv[i + 1] == expected_v);
        }
    };
    SECTION("white") {
        check_color(255, 255, 255, 235, 128, 128);
    }
    SECTION("black") {
        check_color(0, 0, 0, 16, 128, 128);
    }
    SECTION("rounded mixed chroma") {
        const std::array<u8, 16> src{0,   0, 255, 255, 0, 255, 255, 255,
                                     255, 0, 0,   255, 0, 0,   0,   255};
        std::array<u8, 4> y{0xcd, 0xcd, 0xcd, 0xcd};
        std::array<u8, 2> uv{0xcd, 0xcd};
        BgraToNv12(src.data(), 8, false, 2, 2, y.data(), 2, uv.data(), 2);
        CHECK(uv[0] == 122);
        CHECK(uv[1] == 156);
        CHECK(y[0] == 63);
        CHECK(y[1] == 219);
        CHECK(y[2] == 32);
        CHECK(y[3] == 16);
    }
    SECTION("green") {
        check_color(0, 255, 0, 172, 42, 26);
    }
    SECTION("red") {
        constexpr int r = 255, g = 0, b = 0;
        const int y = 16 + (47 * r + 157 * g + 16 * b + 128) / 256;
        const int u_numerator = -26 * r - 86 * g + 112 * b + 128;
        const int u = 128 - ((-u_numerator + 255) / 256);
        const int v = 128 + (112 * r - 102 * g - 10 * b + 128) / 256;
        REQUIRE(y == 63);
        REQUIRE(u == 102);
        REQUIRE(v == 240);
        check_color(0, 0, 255, static_cast<u8>(y), static_cast<u8>(u), static_cast<u8>(v));
    }
}

TEST_CASE("NV12 handles inverted input and preserves stride padding", "[recording]") {
    constexpr u32 w = 8, h = 4, input_stride = 36, y_stride = 11, uv_stride = 12;
    std::vector<u8> source(input_stride * h, 0x77);
    for (u32 row = 0; row < h; ++row) {
        for (u32 col = 0; col < w; ++col) {
            const u8 color = static_cast<u8>(row < h / 2 ? 255 : 0);
            const auto pos = static_cast<std::size_t>(row) * input_stride + col * 4;
            source[pos] = color;
            source[pos + 1] = color;
            source[pos + 2] = color;
            source[pos + 3] = 255;
        }
    }
    std::vector<u8> top(y_stride * h, 0xcd), bottom(y_stride * h, 0xcd);
    std::vector<u8> uv1(uv_stride * h / 2, 0xcd), uv2(uv_stride * h / 2, 0xcd);
    BgraToNv12(source.data(), input_stride, false, w, h, top.data(), y_stride, uv1.data(),
               uv_stride);
    BgraToNv12(source.data(), input_stride, true, w, h, bottom.data(), y_stride, uv2.data(),
               uv_stride);
    for (u32 row = 0; row < h; ++row) {
        for (u32 col = 0; col < w; ++col) {
            CHECK(top[row * y_stride + col] == (row < h / 2 ? 235 : 16));
            CHECK(bottom[row * y_stride + col] == (row < h / 2 ? 16 : 235));
        }
        for (u32 col = w; col < y_stride; ++col) {
            CHECK(top[row * y_stride + col] == 0xcd);
            CHECK(bottom[row * y_stride + col] == 0xcd);
        }
    }
    for (u32 row = 0; row < h / 2; ++row) {
        for (u32 col = 0; col < w; ++col) {
            CHECK(uv1[row * uv_stride + col] == 128);
            CHECK(uv2[row * uv_stride + col] == 128);
        }
        for (u32 col = w; col < uv_stride; ++col) {
            CHECK(uv1[row * uv_stride + col] == 0xcd);
            CHECK(uv2[row * uv_stride + col] == 0xcd);
        }
    }
}

TEST_CASE("Annex B parser handles mixed start codes and trailing zeroes", "[recording]") {
    const std::vector<u8> input{0,    0,    1, 0x67, 0x64, 0,    0,    0, 1,
                                0x68, 0xeb, 0, 0,    1,    0x65, 0x44, 0, 0};
    const auto units = SplitAnnexB(input);
    REQUIRE(units.size() == 3);
    CHECK(units[0].type == 7);
    CHECK(units[0].size == 2);
    CHECK(units[0].data[1] == 0x64);
    CHECK(units[1].type == 8);
    CHECK(units[1].size == 2);
    CHECK(units[1].data[1] == 0xeb);
    CHECK(units[2].type == 5);
    CHECK(units[2].size == 2);
    CHECK(units[2].data[1] == 0x44);
    CHECK(SplitAnnexB(std::span<const u8>{}).empty());
}
