// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstddef>
#include <cstring>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#include "video_core/recording/nv12.h"

namespace VideoCore::Recording {
namespace {
int FloorShift(int value) {
    const int quotient = value / 256;
    return quotient - (value < 0 && value % 256 != 0 ? 1 : 0);
}
} // namespace

void BgraToNv12Scalar(const u8* bgra, u32 bgra_stride, bool bottom_up, u32 width, u32 height, u8* y,
                      u32 y_stride, u8* uv, u32 uv_stride) {
    const auto row_at = [&](u32 row) {
        const u32 source_row = bottom_up ? height - 1 - row : row;
        return bgra + static_cast<std::size_t>(source_row) * bgra_stride;
    };
    for (u32 row = 0; row < height; ++row) {
        const u8* src = row_at(row);
        u8* dst = y + static_cast<std::size_t>(row) * y_stride;
        for (u32 col = 0; col < width; ++col) {
            const u8* pixel = src + static_cast<std::size_t>(col) * 4;
            dst[col] =
                static_cast<u8>(16 + (47 * pixel[2] + 157 * pixel[1] + 16 * pixel[0] + 128) / 256);
        }
    }
    for (u32 row = 0; row < height; row += 2) {
        const u8* rows[]{row_at(row), row_at(row + 1)};
        u8* dst = uv + static_cast<std::size_t>(row / 2) * uv_stride;
        for (u32 col = 0; col < width; col += 2) {
            int r = 0, g = 0, b = 0;
            for (const u8* src : rows) {
                for (u32 x = 0; x < 2; ++x) {
                    const u8* pixel = src + static_cast<std::size_t>(col + x) * 4;
                    b += pixel[0];
                    g += pixel[1];
                    r += pixel[2];
                }
            }
            r = (r + 2) / 4;
            g = (g + 2) / 4;
            b = (b + 2) / 4;
            dst[col] = static_cast<u8>(128 + FloorShift(-26 * r - 86 * g + 112 * b + 128));
            dst[col + 1] = static_cast<u8>(128 + FloorShift(112 * r - 102 * g - 10 * b + 128));
        }
    }
}

#if defined(__SSE2__) || defined(_M_X64)
namespace {
__m128i PairSums(__m128i values, __m128i coefficients) {
    const __m128i products = _mm_madd_epi16(values, coefficients);
    const __m128i sums = _mm_add_epi32(products, _mm_srli_si128(products, 4));
    return _mm_shuffle_epi32(sums, _MM_SHUFFLE(2, 0, 2, 0));
}

__m128i Luma(__m128i low, __m128i high) {
    const __m128i coefficients = _mm_setr_epi16(16, 157, 47, 0, 16, 157, 47, 0);
    const __m128i sums =
        _mm_unpacklo_epi64(PairSums(low, coefficients), PairSums(high, coefficients));
    return _mm_add_epi32(_mm_srli_epi32(_mm_add_epi32(sums, _mm_set1_epi32(128)), 8),
                         _mm_set1_epi32(16));
}

void StoreFour(u8* destination, __m128i values) {
    const __m128i words = _mm_packs_epi32(values, values);
    const __m128i bytes = _mm_packus_epi16(words, words);
    const int packed = _mm_cvtsi128_si32(bytes);
    std::memcpy(destination, &packed, sizeof(packed));
}
} // namespace
#endif

void BgraToNv12(const u8* bgra, u32 bgra_stride, bool bottom_up, u32 width, u32 height, u8* y,
                u32 y_stride, u8* uv, u32 uv_stride) {
#if defined(__SSE2__) || defined(_M_X64)
    const __m128i zero = _mm_setzero_si128();
    const __m128i chroma_u = _mm_setr_epi16(112, -86, -26, 0, 112, -86, -26, 0);
    const __m128i chroma_v = _mm_setr_epi16(-10, -102, 112, 0, -10, -102, 112, 0);
    for (u32 row = 0; row < height; row += 2) {
        const u32 first = bottom_up ? height - 1 - row : row;
        const u32 second = bottom_up ? height - 2 - row : row + 1;
        const u8* src0 = bgra + static_cast<std::size_t>(first) * bgra_stride;
        const u8* src1 = bgra + static_cast<std::size_t>(second) * bgra_stride;
        u8* y0 = y + static_cast<std::size_t>(row) * y_stride;
        u8* y1 = y + static_cast<std::size_t>(row + 1) * y_stride;
        u8* dst_uv = uv + static_cast<std::size_t>(row / 2) * uv_stride;
        u32 col = 0;
        for (; width - col >= 4; col += 4) {
            const __m128i a = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(src0 + static_cast<std::size_t>(col) * 4));
            const __m128i b = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(src1 + static_cast<std::size_t>(col) * 4));
            const __m128i a0 = _mm_unpacklo_epi8(a, zero);
            const __m128i a1 = _mm_unpackhi_epi8(a, zero);
            const __m128i b0 = _mm_unpacklo_epi8(b, zero);
            const __m128i b1 = _mm_unpackhi_epi8(b, zero);
            StoreFour(y0 + col, Luma(a0, a1));
            StoreFour(y1 + col, Luma(b0, b1));
            const __m128i sum0 = _mm_add_epi16(a0, b0);
            const __m128i sum1 = _mm_add_epi16(a1, b1);
            const __m128i avg0 = _mm_srli_epi16(
                _mm_add_epi16(_mm_add_epi16(sum0, _mm_srli_si128(sum0, 8)), _mm_set1_epi16(2)), 2);
            const __m128i avg1 = _mm_srli_epi16(
                _mm_add_epi16(_mm_add_epi16(sum1, _mm_srli_si128(sum1, 8)), _mm_set1_epi16(2)), 2);
            const __m128i avg = _mm_unpacklo_epi64(avg0, avg1);
            const __m128i u = _mm_add_epi32(
                _mm_srai_epi32(_mm_add_epi32(PairSums(avg, chroma_u), _mm_set1_epi32(128)), 8),
                _mm_set1_epi32(128));
            const __m128i v = _mm_add_epi32(
                _mm_srai_epi32(_mm_add_epi32(PairSums(avg, chroma_v), _mm_set1_epi32(128)), 8),
                _mm_set1_epi32(128));
            StoreFour(dst_uv + col, _mm_unpacklo_epi32(u, v));
        }
        for (; col < width; col += 2) {
            int r = 0, g = 0, b = 0;
            for (u32 x = 0; x < 2; ++x) {
                const u8* p0 = src0 + static_cast<std::size_t>(col + x) * 4;
                const u8* p1 = src1 + static_cast<std::size_t>(col + x) * 4;
                y0[col + x] =
                    static_cast<u8>(16 + (47 * p0[2] + 157 * p0[1] + 16 * p0[0] + 128) / 256);
                y1[col + x] =
                    static_cast<u8>(16 + (47 * p1[2] + 157 * p1[1] + 16 * p1[0] + 128) / 256);
                b += p0[0] + p1[0];
                g += p0[1] + p1[1];
                r += p0[2] + p1[2];
            }
            r = (r + 2) / 4;
            g = (g + 2) / 4;
            b = (b + 2) / 4;
            dst_uv[col] = static_cast<u8>(128 + FloorShift(-26 * r - 86 * g + 112 * b + 128));
            dst_uv[col + 1] = static_cast<u8>(128 + FloorShift(112 * r - 102 * g - 10 * b + 128));
        }
    }
#else
    BgraToNv12Scalar(bgra, bgra_stride, bottom_up, width, height, y, y_stride, uv, uv_stride);
#endif
}

} // namespace VideoCore::Recording
