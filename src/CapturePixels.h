#pragma once

#include "SimdCapabilities.h"
#include <immintrin.h>
#include <array>
#include <cstdint>
#include <cstring>
#include <cstdlib>

// AVX2 baseline with guarded AVX-512BW and VBMI kernels.
// All converters preserve the original 16.16 coefficients and rounding exactly.
namespace capture_pixels {

struct Coefficients {
    int yOffset = 16, uvOffset = 128;
    int y = 76309, redV = 104597, greenU = -25675, greenV = -53279, blueU = 132201;
};

namespace detail {

inline bool wide_vectors_available() {
    static const bool supported = [] {
        size_t length = 0;
        getenv_s(&length, nullptr, 0, "SAGA_CAPTURE_AVX512");
        if (length == 2) {
            char mode[2]{};
            if (getenv_s(&length, mode, sizeof(mode), "SAGA_CAPTURE_AVX512") == 0 && mode[0] == '0') return false;
        }
        return simd::avx512().byteWord;
    }();
    return supported;
}

__forceinline unsigned char channel(int value) {
    const int rounded = (value + 32768) >> 16;
    return static_cast<unsigned char>(rounded < 0 ? 0 : (rounded > 255 ? 255 : rounded));
}

__forceinline void pixel(int y, int u, int v, unsigned char* output, const Coefficients& c) {
    const int yy = (y > c.yOffset ? y - c.yOffset : 0) * c.y;
    u -= c.uvOffset;
    v -= c.uvOffset;
    output[0] = channel(yy + u * c.blueU);
    output[1] = channel(yy + u * c.greenU + v * c.greenV);
    output[2] = channel(yy + v * c.redV);
}

__forceinline unsigned p010(const unsigned char* source) {
    return *reinterpret_cast<const uint16_t*>(source) >> 6;
}

__forceinline __m256i pack_bgr(__m256i b, __m256i g, __m256i r) {
    b = _mm256_srai_epi32(b, 16);
    g = _mm256_srai_epi32(g, 16);
    r = _mm256_srai_epi32(r, 16);
    const __m256i bg = _mm256_packs_epi32(b, g);
    const __m256i rr = _mm256_packs_epi32(r, r);
    const __m256i bytes = _mm256_packus_epi16(bg, rr);
    return _mm256_shuffle_epi8(bytes, _mm256_setr_epi8(
        0, 4, 8, 1, 5, 9, 2, 6, 10, 3, 7, 11, -1, -1, -1, -1,
        0, 4, 8, 1, 5, 9, 2, 6, 10, 3, 7, 11, -1, -1, -1, -1));
}

__forceinline void store_eight(__m256i packed, unsigned char* output) {
    const __m128i low = _mm256_castsi256_si128(packed);
    const __m128i high = _mm256_extracti128_si256(packed, 1);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(output), _mm_or_si128(low, _mm_slli_si128(high, 12)));
    _mm_storel_epi64(reinterpret_cast<__m128i*>(output + 16), _mm_srli_si128(high, 4));
}

// a contains pixels 0..3/8..11, d contains pixels 4..7/12..15. Join the
// four 12-byte groups directly into three full stores instead of permuting
// two 8-pixel vectors and issuing four mixed-width stores.
__forceinline void store_sixteen(__m256i a, __m256i d, unsigned char* output) {
    const __m128i a0 = _mm256_castsi256_si128(a);
    const __m128i d0 = _mm256_castsi256_si128(d);
    const __m128i a1 = _mm256_extracti128_si256(a, 1);
    const __m128i d1 = _mm256_extracti128_si256(d, 1);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(output), _mm_or_si128(a0, _mm_slli_si128(d0, 12)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(output + 16),
        _mm_or_si128(_mm_srli_si128(d0, 4), _mm_slli_si128(a1, 8)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(output + 32),
        _mm_or_si128(_mm_srli_si128(a1, 8), _mm_slli_si128(d1, 4)));
}

__forceinline void eight(__m256i y, __m256i u, __m256i v, unsigned char* output,
    const Coefficients& c) {
    y = _mm256_max_epi32(_mm256_sub_epi32(y, _mm256_set1_epi32(c.yOffset)), _mm256_setzero_si256());
    y = _mm256_add_epi32(_mm256_mullo_epi32(y, _mm256_set1_epi32(c.y)), _mm256_set1_epi32(32768));
    u = _mm256_sub_epi32(u, _mm256_set1_epi32(c.uvOffset));
    v = _mm256_sub_epi32(v, _mm256_set1_epi32(c.uvOffset));
    store_eight(pack_bgr(
        _mm256_add_epi32(y, _mm256_mullo_epi32(u, _mm256_set1_epi32(c.blueU))),
        _mm256_add_epi32(y, _mm256_add_epi32(
            _mm256_mullo_epi32(u, _mm256_set1_epi32(c.greenU)),
            _mm256_mullo_epi32(v, _mm256_set1_epi32(c.greenV)))),
        _mm256_add_epi32(y, _mm256_mullo_epi32(v, _mm256_set1_epi32(c.redV)))), output);
}

__forceinline void sixteen(__m256i y, __m256i u, __m256i v, unsigned char* output,
    const Coefficients& c) {
    y = _mm256_subs_epu16(y, _mm256_set1_epi16(static_cast<short>(c.yOffset)));
    __m256i ya = _mm256_unpacklo_epi16(y, _mm256_setzero_si256());
    __m256i yb = _mm256_unpackhi_epi16(y, _mm256_setzero_si256());
    ya = _mm256_add_epi32(_mm256_mullo_epi32(ya, _mm256_set1_epi32(c.y)), _mm256_set1_epi32(32768));
    yb = _mm256_add_epi32(_mm256_mullo_epi32(yb, _mm256_set1_epi32(c.y)), _mm256_set1_epi32(32768));
    u = _mm256_sub_epi32(u, _mm256_set1_epi32(c.uvOffset));
    v = _mm256_sub_epi32(v, _mm256_set1_epi32(c.uvOffset));
    const __m256i b = _mm256_mullo_epi32(u, _mm256_set1_epi32(c.blueU));
    const __m256i r = _mm256_mullo_epi32(v, _mm256_set1_epi32(c.redV));
    const __m256i g = _mm256_add_epi32(_mm256_mullo_epi32(u, _mm256_set1_epi32(c.greenU)),
        _mm256_mullo_epi32(v, _mm256_set1_epi32(c.greenV)));
    const __m256i a = pack_bgr(
        _mm256_add_epi32(ya, _mm256_unpacklo_epi32(b, b)),
        _mm256_add_epi32(ya, _mm256_unpacklo_epi32(g, g)),
        _mm256_add_epi32(ya, _mm256_unpacklo_epi32(r, r)));
    const __m256i d = pack_bgr(
        _mm256_add_epi32(yb, _mm256_unpackhi_epi32(b, b)),
        _mm256_add_epi32(yb, _mm256_unpackhi_epi32(g, g)),
        _mm256_add_epi32(yb, _mm256_unpackhi_epi32(r, r)));
    store_sixteen(a, d, output);
}

template<bool SwapUV>
__forceinline void nv_row(const unsigned char* source, const unsigned char* chroma,
    int left, int count, unsigned char* output, const Coefficients& c) {
    if ((left & 1) && count) {
        const unsigned char* pair = chroma + (left & ~1);
        pixel(source[left], pair[SwapUV ? 1 : 0], pair[SwapUV ? 0 : 1], output, c);
        ++left;
        --count;
        output += 3;
    }
    source += left;
    chroma += left;
    while (count >= 16) {
        const __m128i uv = _mm_loadu_si128(reinterpret_cast<const __m128i*>(chroma));
        const __m128i u = _mm_shuffle_epi8(uv, _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, -1, -1, -1, -1, -1, -1, -1, -1));
        const __m128i v = _mm_shuffle_epi8(uv, _mm_setr_epi8(1, 3, 5, 7, 9, 11, 13, 15, -1, -1, -1, -1, -1, -1, -1, -1));
        sixteen(_mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source))),
            _mm256_cvtepu8_epi32(SwapUV ? v : u), _mm256_cvtepu8_epi32(SwapUV ? u : v), output, c);
        source += 16;
        chroma += 16;
        output += 48;
        count -= 16;
    }
    const __m128i uMask = _mm_setr_epi8(0, 0, 2, 2, 4, 4, 6, 6, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i vMask = _mm_setr_epi8(1, 1, 3, 3, 5, 5, 7, 7, -1, -1, -1, -1, -1, -1, -1, -1);
    while (count >= 8) {
        const __m128i uv = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(chroma));
        eight(_mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(source))),
            _mm256_cvtepu8_epi32(_mm_shuffle_epi8(uv, SwapUV ? vMask : uMask)),
            _mm256_cvtepu8_epi32(_mm_shuffle_epi8(uv, SwapUV ? uMask : vMask)), output, c);
        source += 8;
        chroma += 8;
        output += 24;
        count -= 8;
    }
    for (int x = 0; x < count; ++x) {
        const unsigned char* pair = chroma + (x & ~1);
        pixel(source[x], pair[SwapUV ? 1 : 0], pair[SwapUV ? 0 : 1], output + x * 3, c);
    }
}

} // namespace detail

__forceinline void yuy2_row_avx2(const unsigned char* source, int left, int count,
    unsigned char* output, const Coefficients& c) {
    if ((left & 1) && count) {
        const unsigned char* pair = source + (left & ~1) * 2;
        detail::pixel(pair[2], pair[1], pair[3], output, c);
        ++left;
        --count;
        output += 3;
    }
    source += left * 2;
    while (count >= 16) {
        const __m256i packed = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(source));
        const __m256i uv = _mm256_srli_epi32(packed, 8);
        detail::sixteen(_mm256_and_si256(packed, _mm256_set1_epi16(255)),
            _mm256_and_si256(uv, _mm256_set1_epi32(255)),
            _mm256_srli_epi32(uv, 16), output, c);
        source += 32;
        output += 48;
        count -= 16;
    }
    const __m128i yMask = _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i uMask = _mm_setr_epi8(1, 1, 5, 5, 9, 9, 13, 13, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i vMask = _mm_setr_epi8(3, 3, 7, 7, 11, 11, 15, 15, -1, -1, -1, -1, -1, -1, -1, -1);
    while (count >= 8) {
        const __m128i packed = _mm_loadu_si128(reinterpret_cast<const __m128i*>(source));
        detail::eight(_mm256_cvtepu8_epi32(_mm_shuffle_epi8(packed, yMask)),
            _mm256_cvtepu8_epi32(_mm_shuffle_epi8(packed, uMask)),
            _mm256_cvtepu8_epi32(_mm_shuffle_epi8(packed, vMask)), output, c);
        source += 16;
        output += 24;
        count -= 8;
    }
    for (int x = 0; x < count; ++x) {
        const unsigned char* pair = source + (x & ~1) * 2;
        detail::pixel(pair[(x & 1) * 2], pair[1], pair[3], output + x * 3, c);
    }
}

__forceinline void nv12_row(const unsigned char* source, const unsigned char* chroma,
    int left, int count, unsigned char* output, const Coefficients& c) {
    detail::nv_row<false>(source, chroma, left, count, output, c);
}

__forceinline void nv21_row(const unsigned char* source, const unsigned char* chroma,
    int left, int count, unsigned char* output, const Coefficients& c) {
    detail::nv_row<true>(source, chroma, left, count, output, c);
}

__forceinline void p010_row(const unsigned char* source, const unsigned char* chroma,
    int left, int count, unsigned char* output, const Coefficients& c) {
    if ((left & 1) && count) {
        const unsigned char* pair = chroma + (left & ~1) * 2;
        detail::pixel(detail::p010(source + left * 2), detail::p010(pair), detail::p010(pair + 2), output, c);
        ++left;
        --count;
        output += 3;
    }
    source += left * 2;
    chroma += left * 2;
    while (count >= 16) {
        const __m256i uv = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(chroma));
        detail::sixteen(_mm256_srli_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(source)), 6),
            _mm256_and_si256(_mm256_srli_epi32(uv, 6), _mm256_set1_epi32(1023)),
            _mm256_srli_epi32(uv, 22), output, c);
        source += 32;
        chroma += 32;
        output += 48;
        count -= 16;
    }
    const __m128i uMask = _mm_setr_epi8(0, 1, 0, 1, 4, 5, 4, 5, 8, 9, 8, 9, 12, 13, 12, 13);
    const __m128i vMask = _mm_setr_epi8(2, 3, 2, 3, 6, 7, 6, 7, 10, 11, 10, 11, 14, 15, 14, 15);
    while (count >= 8) {
        const __m128i uv = _mm_srli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(chroma)), 6);
        detail::eight(_mm256_cvtepu16_epi32(_mm_srli_epi16(
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(source)), 6)),
            _mm256_cvtepu16_epi32(_mm_shuffle_epi8(uv, uMask)),
            _mm256_cvtepu16_epi32(_mm_shuffle_epi8(uv, vMask)), output, c);
        source += 16;
        chroma += 16;
        output += 24;
        count -= 8;
    }
    for (int x = 0; x < count; ++x) {
        const unsigned char* pair = chroma + (x & ~1) * 2;
        detail::pixel(detail::p010(source + x * 2), detail::p010(pair), detail::p010(pair + 2), output + x * 3, c);
    }
}

namespace detail {

// Both luma rows share these already-computed chroma contributions.
template<bool ThreeStores>
__forceinline void sixteen_y(__m256i y, __m256i b, __m256i g, __m256i r,
    unsigned char* output, const Coefficients& c) {
    y = _mm256_subs_epu16(y, _mm256_set1_epi16(static_cast<short>(c.yOffset)));
    __m256i ya = _mm256_unpacklo_epi16(y, _mm256_setzero_si256());
    __m256i yb = _mm256_unpackhi_epi16(y, _mm256_setzero_si256());
    ya = _mm256_add_epi32(_mm256_mullo_epi32(ya, _mm256_set1_epi32(c.y)), _mm256_set1_epi32(32768));
    yb = _mm256_add_epi32(_mm256_mullo_epi32(yb, _mm256_set1_epi32(c.y)), _mm256_set1_epi32(32768));
    const __m256i a = pack_bgr(
        _mm256_add_epi32(ya, _mm256_unpacklo_epi32(b, b)),
        _mm256_add_epi32(ya, _mm256_unpacklo_epi32(g, g)),
        _mm256_add_epi32(ya, _mm256_unpacklo_epi32(r, r)));
    const __m256i d = pack_bgr(
        _mm256_add_epi32(yb, _mm256_unpackhi_epi32(b, b)),
        _mm256_add_epi32(yb, _mm256_unpackhi_epi32(g, g)),
        _mm256_add_epi32(yb, _mm256_unpackhi_epi32(r, r)));
    if constexpr (ThreeStores) store_sixteen(a, d, output);
    else {
        store_eight(_mm256_permute2x128_si256(a, d, 0x20), output);
        store_eight(_mm256_permute2x128_si256(a, d, 0x31), output + 24);
    }
}

template<bool TenBit>
__forceinline __m256i load_y(const unsigned char* source) {
    if constexpr (TenBit)
        return _mm256_srli_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(source)), 6);
    else
        return _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source)));
}

template<bool TenBit, bool SwapUV>
__forceinline void planar_row(const unsigned char* source, const unsigned char* chroma,
    int left, int count, unsigned char* output, const Coefficients& c) {
    if constexpr (TenBit) p010_row(source, chroma, left, count, output, c);
    else nv_row<SwapUV>(source, chroma, left, count, output, c);
}

template<bool TenBit, bool SwapUV>
__forceinline void two_rows(const unsigned char* source0, const unsigned char* source1,
    const unsigned char* chroma, int left, int count, unsigned char* output0, unsigned char* output1,
    const Coefficients& c) {
    constexpr int bpp = TenBit ? 2 : 1;
    if ((left & 1) && count) {
        planar_row<TenBit, SwapUV>(source0, chroma, left, 1, output0, c);
        planar_row<TenBit, SwapUV>(source1, chroma, left, 1, output1, c);
        ++left;
        --count;
        output0 += 3;
        output1 += 3;
    }
    source0 += left * bpp;
    source1 += left * bpp;
    chroma += left * bpp;
    while (count >= 16) {
        __m256i u, v;
        if constexpr (TenBit) {
            const __m256i uv = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(chroma));
            u = _mm256_and_si256(_mm256_srli_epi32(uv, 6), _mm256_set1_epi32(1023));
            v = _mm256_srli_epi32(uv, 22);
        } else {
            const __m128i uv = _mm_loadu_si128(reinterpret_cast<const __m128i*>(chroma));
            const __m128i first = _mm_shuffle_epi8(uv, _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14, -1, -1, -1, -1, -1, -1, -1, -1));
            const __m128i second = _mm_shuffle_epi8(uv, _mm_setr_epi8(1, 3, 5, 7, 9, 11, 13, 15, -1, -1, -1, -1, -1, -1, -1, -1));
            u = _mm256_cvtepu8_epi32(SwapUV ? second : first);
            v = _mm256_cvtepu8_epi32(SwapUV ? first : second);
        }
        u = _mm256_sub_epi32(u, _mm256_set1_epi32(c.uvOffset));
        v = _mm256_sub_epi32(v, _mm256_set1_epi32(c.uvOffset));
        const __m256i b = _mm256_mullo_epi32(u, _mm256_set1_epi32(c.blueU));
        const __m256i r = _mm256_mullo_epi32(v, _mm256_set1_epi32(c.redV));
        const __m256i g = _mm256_add_epi32(_mm256_mullo_epi32(u, _mm256_set1_epi32(c.greenU)),
            _mm256_mullo_epi32(v, _mm256_set1_epi32(c.greenV)));
        // Three full stores benefit the 10-bit path; keep the faster measured
        // 8-bit instruction schedule (including its existing register layout).
        sixteen_y<TenBit>(load_y<TenBit>(source0), b, g, r, output0, c);
        sixteen_y<TenBit>(load_y<TenBit>(source1), b, g, r, output1, c);
        source0 += 16 * bpp;
        source1 += 16 * bpp;
        chroma += 16 * bpp;
        output0 += 48;
        output1 += 48;
        count -= 16;
    }
    if (count) {
        planar_row<TenBit, SwapUV>(source0, chroma, 0, count, output0, c);
        planar_row<TenBit, SwapUV>(source1, chroma, 0, count, output1, c);
    }
}

// Keep the optional ISA inside non-inlined entry points. The rest of the
// application remains AVX2 and calls these only after checking CPU/OS support.
__forceinline void wide_store(__m512i b, __m512i g, __m512i r, unsigned char* output) {
    b = _mm512_srai_epi32(b, 16); g = _mm512_srai_epi32(g, 16); r = _mm512_srai_epi32(r, 16);
    const __m512i bytes = _mm512_packus_epi16(_mm512_packs_epi32(b, g), _mm512_packs_epi32(r, r));
    const __m512i groups = _mm512_shuffle_epi8(bytes, _mm512_broadcast_i32x4(_mm_setr_epi8(
        0, 4, 8, 1, 5, 9, 2, 6, 10, 3, 7, 11, -1, -1, -1, -1)));
    const __m512i packed = _mm512_permutexvar_epi32(_mm512_setr_epi32(
        0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, 0, 0, 0, 0), groups);
    _mm512_mask_storeu_epi32(output, 0x0fff, packed); // Exactly 48 bytes, including at the row end.
}

template<bool TenBit>
__forceinline __m512i wide_y(const unsigned char* source, const Coefficients& c) {
    __m512i y;
    if constexpr (TenBit) y = _mm512_cvtepu16_epi32(_mm256_srli_epi16(
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(source)), 6));
    else y = _mm512_cvtepu8_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source)));
    y = _mm512_max_epi32(_mm512_sub_epi32(y, _mm512_set1_epi32(c.yOffset)), _mm512_setzero_si512());
    return _mm512_add_epi32(_mm512_mullo_epi32(y, _mm512_set1_epi32(c.y)), _mm512_set1_epi32(32768));
}

template<bool TenBit, bool SwapUV>
__declspec(noinline) void two_rows_wide(const unsigned char* source0, const unsigned char* source1,
    const unsigned char* chroma, int left, int count, unsigned char* output0, unsigned char* output1,
    const Coefficients& c) {
    constexpr int bpp = TenBit ? 2 : 1;
    if ((left & 1) && count) {
        planar_row<TenBit, SwapUV>(source0, chroma, left, 1, output0, c);
        planar_row<TenBit, SwapUV>(source1, chroma, left, 1, output1, c);
        ++left; --count; output0 += 3; output1 += 3;
    }
    source0 += left * bpp; source1 += left * bpp; chroma += left * bpp;
    while (count >= 16) {
        __m512i u, v;
        if constexpr (TenBit) {
            const __m256i uv = _mm256_srli_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(chroma)), 6);
            u = _mm512_cvtepu16_epi32(_mm256_shuffle_epi8(uv, _mm256_setr_epi8(
                0,1,0,1,4,5,4,5,8,9,8,9,12,13,12,13, 0,1,0,1,4,5,4,5,8,9,8,9,12,13,12,13)));
            v = _mm512_cvtepu16_epi32(_mm256_shuffle_epi8(uv, _mm256_setr_epi8(
                2,3,2,3,6,7,6,7,10,11,10,11,14,15,14,15, 2,3,2,3,6,7,6,7,10,11,10,11,14,15,14,15)));
        } else {
            const __m128i uv = _mm_loadu_si128(reinterpret_cast<const __m128i*>(chroma));
            const __m128i first = _mm_shuffle_epi8(uv, _mm_setr_epi8(0,0,2,2,4,4,6,6,8,8,10,10,12,12,14,14));
            const __m128i second = _mm_shuffle_epi8(uv, _mm_setr_epi8(1,1,3,3,5,5,7,7,9,9,11,11,13,13,15,15));
            u = _mm512_cvtepu8_epi32(SwapUV ? second : first);
            v = _mm512_cvtepu8_epi32(SwapUV ? first : second);
        }
        u = _mm512_sub_epi32(u, _mm512_set1_epi32(c.uvOffset));
        v = _mm512_sub_epi32(v, _mm512_set1_epi32(c.uvOffset));
        const __m512i b = _mm512_mullo_epi32(u, _mm512_set1_epi32(c.blueU));
        const __m512i r = _mm512_mullo_epi32(v, _mm512_set1_epi32(c.redV));
        const __m512i g = _mm512_add_epi32(_mm512_mullo_epi32(u, _mm512_set1_epi32(c.greenU)),
            _mm512_mullo_epi32(v, _mm512_set1_epi32(c.greenV)));
        const __m512i y0 = wide_y<TenBit>(source0, c), y1 = wide_y<TenBit>(source1, c);
        wide_store(_mm512_add_epi32(y0, b), _mm512_add_epi32(y0, g), _mm512_add_epi32(y0, r), output0);
        wide_store(_mm512_add_epi32(y1, b), _mm512_add_epi32(y1, g), _mm512_add_epi32(y1, r), output1);
        source0 += 16 * bpp; source1 += 16 * bpp; chroma += 16 * bpp;
        output0 += 48; output1 += 48; count -= 16;
    }
    if (count) {
        planar_row<TenBit, SwapUV>(source0, chroma, 0, count, output0, c);
        planar_row<TenBit, SwapUV>(source1, chroma, 0, count, output1, c);
    }
}

// packus works within 128-bit lanes: eight B bytes followed by eight G
// bytes in the first vector, eight R bytes repeated in the second vector.
template<unsigned FirstByte>
constexpr auto bgr32_indices() {
    std::array<unsigned char, 64> indices{};
    for (unsigned i = 0; i < indices.size(); ++i) {
        const unsigned pixel = ((FirstByte + i) / 3) % 32;
        const unsigned channel = (FirstByte + i) % 3;
        indices[i] = static_cast<unsigned char>(pixel / 8 * 16 + pixel % 8 +
            (channel == 1 ? 8 : channel == 2 ? 64 : 0));
    }
    return indices;
}

// Each dword holds one chroma pair. Keep the signed high word of each
// rounded 16.16 sum and interleave even/odd pixels before saturation.
__forceinline __m512i channel_pairs(__m512i evenY, __m512i oddY, __m512i chroma) {
    const __m512i even = _mm512_add_epi32(evenY, chroma);
    const __m512i odd = _mm512_add_epi32(oddY, chroma);
    return _mm512_mask_blend_epi16(0xaaaaaaaa, _mm512_srli_epi32(even, 16), odd);
}

struct Chroma32 { __m512i blue, green, red; };

__forceinline Chroma32 chroma32(__m512i u, __m512i v, const Coefficients& c) {
    // Fold the chroma offsets and rounding into the contributions shared by
    // adjacent pixels. All arithmetic remains 16.16.
    const __m512i blueBias = _mm512_set1_epi32(32768 - c.uvOffset * c.blueU);
    const __m512i greenBias = _mm512_set1_epi32(32768 - c.uvOffset * (c.greenU + c.greenV));
    const __m512i redBias = _mm512_set1_epi32(32768 - c.uvOffset * c.redV);
    return {
        _mm512_add_epi32(blueBias, _mm512_mullo_epi32(u, _mm512_set1_epi32(c.blueU))),
        _mm512_add_epi32(greenBias, _mm512_add_epi32(_mm512_mullo_epi32(u, _mm512_set1_epi32(c.greenU)),
            _mm512_mullo_epi32(v, _mm512_set1_epi32(c.greenV)))),
        _mm512_add_epi32(redBias, _mm512_mullo_epi32(v, _mm512_set1_epi32(c.redV)))
    };
}

__forceinline void store_bgr32(__m512i even, __m512i odd, const Chroma32& uv,
    unsigned char* output, const Coefficients& c) {
    even = _mm512_mullo_epi32(even, _mm512_set1_epi32(c.y));
    odd = _mm512_mullo_epi32(odd, _mm512_set1_epi32(c.y));
    const __m512i bg = _mm512_packus_epi16(channel_pairs(even, odd, uv.blue), channel_pairs(even, odd, uv.green));
    const __m512i r = channel_pairs(even, odd, uv.red);
    const __m512i rr = _mm512_packus_epi16(r, r);
    alignas(64) static constexpr auto first = bgr32_indices<0>();
    alignas(64) static constexpr auto last = bgr32_indices<64>();
    _mm512_storeu_si512(output, _mm512_permutex2var_epi8(bg, _mm512_load_si512(first.data()), rr));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(output + 64), _mm512_castsi512_si256(
        _mm512_permutex2var_epi8(bg, _mm512_load_si512(last.data()), rr)));
}

template<bool TenBit>
__forceinline void store_planar32(const unsigned char* source, unsigned char* output,
    const Chroma32& uv, const Coefficients& c) {
    if constexpr (TenBit) {
        const __m512i pairs = _mm512_subs_epu16(_mm512_srli_epi16(_mm512_loadu_si512(source), 6),
            _mm512_set1_epi16(static_cast<short>(c.yOffset)));
        store_bgr32(_mm512_and_si512(pairs, _mm512_set1_epi32(0xffff)), _mm512_srli_epi32(pairs, 16), uv, output, c);
    } else {
        const __m256i luma = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(source));
        const __m512i pairs = _mm512_cvtepu16_epi32(_mm256_subs_epu8(luma,
            _mm256_set1_epi8(static_cast<char>(c.yOffset))));
        store_bgr32(_mm512_and_si512(pairs, _mm512_set1_epi32(0xff)), _mm512_srli_epi32(pairs, 8), uv, output, c);
    }
}

template<bool TenBit, bool SwapUV>
__declspec(noinline) void two_rows_vbmi(const unsigned char* source0, const unsigned char* source1,
    const unsigned char* chroma, int left, int count, unsigned char* output0, unsigned char* output1,
    const Coefficients& conversion) {
    constexpr int bpp = TenBit ? 2 : 1;
    const Coefficients c = conversion;
    if (left & 1) {
        planar_row<TenBit, SwapUV>(source0, chroma, left, 1, output0, c);
        planar_row<TenBit, SwapUV>(source1, chroma, left, 1, output1, c);
        ++left; --count; output0 += 3; output1 += 3;
    }
    source0 += left * bpp; source1 += left * bpp; chroma += left * bpp;
    while (count >= 32) {
        __m512i first, second;
        if constexpr (TenBit) {
            const __m512i uv = _mm512_loadu_si512(chroma);
            first = _mm512_and_si512(_mm512_srli_epi32(uv, 6), _mm512_set1_epi32(1023));
            second = _mm512_srli_epi32(uv, 22);
        } else {
            const __m512i uv = _mm512_cvtepu16_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(chroma)));
            first = _mm512_and_si512(uv, _mm512_set1_epi32(255));
            second = _mm512_srli_epi32(uv, 8);
        }
        const Chroma32 uv = chroma32(SwapUV ? second : first, SwapUV ? first : second, c);
        store_planar32<TenBit>(source0, output0, uv, c);
        store_planar32<TenBit>(source1, output1, uv, c);
        source0 += 32 * bpp; source1 += 32 * bpp; chroma += 32 * bpp;
        output0 += 96; output1 += 96; count -= 32;
    }
    if (count) two_rows<TenBit, SwapUV>(source0, source1, chroma, 0, count, output0, output1, c);
}

template<class Kernel>
inline Kernel select_kernel(int left, int count, Kernel avx2, Kernel wide, Kernel vbmi) {
    if (count >= 16 + (left & 1) && wide_vectors_available()) {
        if (count >= 32 + (left & 1) && simd::avx512().bytePermute) return vbmi;
        return wide;
    }
    return avx2;
}

template<bool TenBit, bool SwapUV>
inline auto select_row_pair(int left, int count) {
    return select_kernel(left, count, &two_rows<TenBit, SwapUV>, &two_rows_wide<TenBit, SwapUV>, &two_rows_vbmi<TenBit, SwapUV>);
}

__declspec(noinline) inline void yuy2_row_wide(const unsigned char* source, int left, int count,
    unsigned char* output, const Coefficients& c) {
    if ((left & 1) && count) {
        yuy2_row_avx2(source, left, 1, output, c);
        ++left; --count; output += 3;
    }
    source += left * 2;
    while (count >= 16) {
        const __m256i packed = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(source));
        __m512i y = _mm512_cvtepu16_epi32(_mm256_and_si256(packed, _mm256_set1_epi16(255)));
        __m512i u = _mm512_cvtepu16_epi32(_mm256_shuffle_epi8(packed, _mm256_setr_epi8(
            1,-1,1,-1,5,-1,5,-1,9,-1,9,-1,13,-1,13,-1, 1,-1,1,-1,5,-1,5,-1,9,-1,9,-1,13,-1,13,-1)));
        __m512i v = _mm512_cvtepu16_epi32(_mm256_shuffle_epi8(packed, _mm256_setr_epi8(
            3,-1,3,-1,7,-1,7,-1,11,-1,11,-1,15,-1,15,-1, 3,-1,3,-1,7,-1,7,-1,11,-1,11,-1,15,-1,15,-1)));
        y = _mm512_max_epi32(_mm512_sub_epi32(y, _mm512_set1_epi32(c.yOffset)), _mm512_setzero_si512());
        y = _mm512_add_epi32(_mm512_mullo_epi32(y, _mm512_set1_epi32(c.y)), _mm512_set1_epi32(32768));
        u = _mm512_sub_epi32(u, _mm512_set1_epi32(c.uvOffset));
        v = _mm512_sub_epi32(v, _mm512_set1_epi32(c.uvOffset));
        wide_store(_mm512_add_epi32(y, _mm512_mullo_epi32(u, _mm512_set1_epi32(c.blueU))),
            _mm512_add_epi32(y, _mm512_add_epi32(_mm512_mullo_epi32(u, _mm512_set1_epi32(c.greenU)),
                _mm512_mullo_epi32(v, _mm512_set1_epi32(c.greenV)))),
            _mm512_add_epi32(y, _mm512_mullo_epi32(v, _mm512_set1_epi32(c.redV))), output);
        source += 32; output += 48; count -= 16;
    }
    if (count) yuy2_row_avx2(source, 0, count, output, c);
}

__declspec(noinline) inline void yuy2_row_vbmi(const unsigned char* source, int left, int count,
    unsigned char* output, const Coefficients& conversion) {
    const Coefficients c = conversion;
    if (left & 1) {
        yuy2_row_avx2(source, left, 1, output, c);
        ++left; --count; output += 3;
    }
    source += left * 2;
    const __m512i mask = _mm512_set1_epi32(255);
    while (count >= 32) {
        const __m512i packed = _mm512_loadu_si512(source); // Y0 U Y1 V
        const Chroma32 uv = chroma32(_mm512_and_si512(_mm512_srli_epi32(packed, 8), mask),
            _mm512_srli_epi32(packed, 24), c);
        const __m512i luma = _mm512_subs_epu8(packed, _mm512_set1_epi8(static_cast<char>(c.yOffset)));
        store_bgr32(_mm512_and_si512(luma, mask), _mm512_and_si512(_mm512_srli_epi32(luma, 16), mask), uv, output, c);
        source += 64; output += 96; count -= 32;
    }
    if (count) yuy2_row_avx2(source, 0, count, output, c);
}

} // namespace detail

__forceinline void yuy2_row(const unsigned char* source, int left, int count,
    unsigned char* output, const Coefficients& c) {
    const auto convert = detail::select_kernel(left, count, &yuy2_row_avx2, &detail::yuy2_row_wide, &detail::yuy2_row_vbmi);
    convert(source, left, count, output, c);
}

// source0 and source1 must belong to the same 4:2:0 chroma row. The caller
// handles an odd first source row and an unpaired final row with the row APIs.
__forceinline void nv12_two_rows(const unsigned char* source0, const unsigned char* source1,
    const unsigned char* chroma, int left, int count, unsigned char* output0, unsigned char* output1,
    const Coefficients& c) {
    detail::select_row_pair<false, false>(left, count)(source0, source1, chroma, left, count, output0, output1, c);
}

__forceinline void nv21_two_rows(const unsigned char* source0, const unsigned char* source1,
    const unsigned char* chroma, int left, int count, unsigned char* output0, unsigned char* output1,
    const Coefficients& c) {
    detail::select_row_pair<false, true>(left, count)(source0, source1, chroma, left, count, output0, output1, c);
}

__forceinline void p010_two_rows(const unsigned char* source0, const unsigned char* source1,
    const unsigned char* chroma, int left, int count, unsigned char* output0, unsigned char* output1,
    const Coefficients& c) {
    detail::select_row_pair<true, false>(left, count)(source0, source1, chroma, left, count, output0, output1, c);
}

} // namespace capture_pixels
