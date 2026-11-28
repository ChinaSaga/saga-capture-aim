#pragma once
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <immintrin.h>
#include "SimdCapabilities.h"

inline void storeTensorPixels(float* out, __m256 values) {
    _mm256_storeu_ps(out, values);
}
inline void storeTensorPixels(uint16_t* out, __m256 values) {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm256_cvtps_ph(values, 0));
}
template<class T> inline T tensorPixel(float value) {
    if constexpr (std::is_same_v<T, float>) return value;
    else {
        static_assert(std::is_same_v<T, uint16_t>);
        return static_cast<uint16_t>(_mm_extract_epi16(_mm_cvtps_ph(_mm_set_ss(value), 0), 0));
    }
}

namespace tensor_pixels {
template<class T>
__forceinline void storePlane16(T* out, __m128i bytes, __m512 scale) {
    const __m512 values = _mm512_mul_ps(_mm512_cvtepi32_ps(_mm512_cvtepu8_epi32(bytes)), scale);
    if constexpr (std::is_same_v<T, float>) _mm512_storeu_ps(out, values);
    else _mm256_storeu_si256(reinterpret_cast<__m256i*>(out),
        _mm512_cvtps_ph(values, _MM_FROUND_TO_NEAREST_INT));
}

// Kept out of the AVX2 caller. Each batch reads exactly 16 BGR pixels, even at
// the end of a tightly packed capture slot. One shuffle produces all three planes.
template<class T>
__declspec(noinline) void convertRows16(const unsigned char* pixels, int width, int height,
    size_t sourceStride, T* r, T* g, T* b, int targetStride) {
    alignas(64) static constexpr unsigned char rgbOrder[64] = {
        2,5,8,11,14,17,20,23,26,29,32,35,38,41,44,47,
        1,4,7,10,13,16,19,22,25,28,31,34,37,40,43,46,
        0,3,6,9,12,15,18,21,24,27,30,33,36,39,42,45
    };
    const __m512i order = _mm512_load_si512(rgbOrder);
    const __m512 scale = _mm512_set1_ps(1.0f / 255.0f);
    for (int y = 0; y < height; ++y) {
        const unsigned char* src = pixels + y * sourceStride;
        for (int x = 0; x < width; x += 16) {
            const __m512i bgr = _mm512_maskz_loadu_epi32(0x0fff, src + size_t(x) * 3);
            const __m512i planes = _mm512_permutexvar_epi8(order, bgr);
            storePlane16(r + x, _mm512_castsi512_si128(planes), scale);
            storePlane16(g + x, _mm512_extracti32x4_epi32(planes, 1), scale);
            storePlane16(b + x, _mm512_extracti32x4_epi32(planes, 2), scale);
        }
        r += targetStride; g += targetStride; b += targetStride;
    }
}
}

// Fuse BGR deinterleave, RGB channel order and normalization into one pass.
// Plane pointers also support ncnn's padded channel stride.
template<class T>
inline void bgrToRgbPlanes(const unsigned char* pixels, int width, int height,
    size_t sourceStride, T* r, T* g, T* b, int targetStride) {
    constexpr float norm = 1.0f / 255.0f;
    const __m256 scale = _mm256_set1_ps(norm);
    const __m256i bm = _mm256_broadcastsi128_si256(_mm_setr_epi8(0,-1,-1,-1,3,-1,-1,-1,6,-1,-1,-1,9,-1,-1,-1));
    const __m256i gm = _mm256_broadcastsi128_si256(_mm_setr_epi8(1,-1,-1,-1,4,-1,-1,-1,7,-1,-1,-1,10,-1,-1,-1));
    const __m256i rm = _mm256_broadcastsi128_si256(_mm_setr_epi8(2,-1,-1,-1,5,-1,-1,-1,8,-1,-1,-1,11,-1,-1,-1));
    // A tight image and tight planes are one contiguous run. This also removes
    // per-row SIMD tails on odd widths without reading source padding.
    if (sourceStride == static_cast<size_t>(width) * 3 && targetStride == width) {
        width *= height;
        height = 1;
    }
    if (width >= 16 && width % 16 == 0 && simd::avx512().bytePermute) {
        tensor_pixels::convertRows16(pixels, width, height, sourceStride, r, g, b, targetStride);
        return;
    }
    for (int y = 0; y < height; ++y) {
        const auto* src = pixels + y * sourceStride;
        int x = 0;
        for (; x + 8 <= width; x += 8) {
            // Exactly 24 readable bytes are sufficient, including the final
            // row: the overlapping high load ends at pixel 7, not pixel 9.
            const auto* p = reinterpret_cast<const __m128i*>(src + x * 3);
            const __m128i lo = _mm_loadu_si128(p);
            const __m128i hi = _mm_srli_si128(_mm_loadu_si128(
                reinterpret_cast<const __m128i*>(src + x * 3 + 8)), 4);
            const __m256i v = _mm256_set_m128i(hi, lo);
            storeTensorPixels(r + x, _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_shuffle_epi8(v, rm)), scale));
            storeTensorPixels(g + x, _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_shuffle_epi8(v, gm)), scale));
            storeTensorPixels(b + x, _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_shuffle_epi8(v, bm)), scale));
        }
        for (; x < width; ++x) {
            r[x] = tensorPixel<T>(src[x * 3 + 2] * norm);
            g[x] = tensorPixel<T>(src[x * 3 + 1] * norm);
            b[x] = tensorPixel<T>(src[x * 3] * norm);
        }
        r += targetStride; g += targetStride; b += targetStride;
    }
}
