#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <immintrin.h>
#include "SimdCapabilities.h"

// Planar YOLO [1, 4+classes, candidates]. Visit accepted candidates in their
// original order, preserving the first class on ties and skipping nonfinite
// winning scores. No temporary candidate array or per-frame allocation.
#pragma float_control(precise, on, push)
inline float yoloValue(float value) { return value; }
inline float yoloValue(uint16_t value) {
    return _mm_cvtss_f32(_mm_cvtph_ps(_mm_cvtsi32_si128(value)));
}
#if defined(__AVX2__)
inline __m256 loadYoloScores(const float* p) { return _mm256_loadu_ps(p); }
inline __m256 loadYoloScores(const uint16_t* p) {
    return _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
}

// ONNX accepts a winning +infinity, while the TRT visitor requires a finite
// score. Both keep the first class on a tie and visit boxes in source order.
template<bool FiniteOnly, class Append>
__declspec(noinline) size_t visitYoloFloatBlocks16(const float* values, size_t count,
    int classes, float threshold, Append& append) {
    size_t d = 0;
    for (; d + 16 <= count; d += 16) {
        const float* row = values + 4 * count + d;
        __m512 best = _mm512_loadu_ps(row);
        __m512i labels = _mm512_setzero_si512();
        for (int c = 1; c < classes; ++c) {
            row += count;
            const __m512 next = _mm512_loadu_ps(row);
            const __mmask16 higher = _mm512_cmp_ps_mask(next, best, _CMP_GT_OQ);
            best = _mm512_mask_mov_ps(best, higher, next);
            labels = _mm512_mask_set1_epi32(labels, higher, c);
        }
        unsigned accepted = _mm512_cmp_ps_mask(best, _mm512_set1_ps(threshold), _CMP_GT_OQ);
        if constexpr (FiniteOnly) {
            const __m512i exponent = _mm512_set1_epi32(0x7f800000);
            accepted &= _mm512_cmpneq_epi32_mask(_mm512_and_si512(_mm512_castps_si512(best), exponent), exponent);
        }
        if (!accepted) continue;
        alignas(64) float scores[16];
        alignas(64) int ids[16];
        _mm512_store_ps(scores, best);
        _mm512_store_si512(ids, labels);
        for (; accepted; accepted &= accepted - 1) {
            const auto lane = std::countr_zero(accepted);
            append(d + lane, scores[lane], ids[lane]);
        }
    }
    return d;
}
#endif
// NCNN historically retains values unless score < threshold, including
// exact ties. The TensorRT path requires a strictly higher, finite score.
template<bool NcnnScores = false, class Value, class Append>
inline void forEachYoloCandidate(const Value* values, size_t candidates,
                                int classes, float threshold, Append&& append) {
    if (classes <= 0) return;
    size_t d = 0;
#if defined(__AVX2__)
    if constexpr (!NcnnScores && std::is_same_v<Value, float> &&
                  !requires(float (&scores)[8], int (&ids)[8]) { append.fullGroup(d, scores, ids); }) {
        if (candidates >= 16 && simd::avx512().byteWord)
            d = visitYoloFloatBlocks16<true>(values, candidates, classes, threshold, append);
    }
    const __m256 limit = _mm256_set1_ps(threshold);
    const __m256i exponent = _mm256_set1_epi32(0x7f800000);
    for (; d + 8 <= candidates; d += 8) {
        __m256 best = loadYoloScores(values + 4 * candidates + d);
        __m256i labels = _mm256_setzero_si256();
        for (int c = 1; c < classes; ++c) {
            const __m256 next = loadYoloScores(values + (size_t(c) + 4) * candidates + d);
            const __m256 higher = _mm256_cmp_ps(next, best, _CMP_GT_OQ);
            best = _mm256_blendv_ps(best, next, higher);
            labels = _mm256_blendv_epi8(labels, _mm256_set1_epi32(c), _mm256_castps_si256(higher));
        }
        unsigned accepted;
        if constexpr (NcnnScores) {
            accepted = unsigned(_mm256_movemask_ps(_mm256_cmp_ps(best, limit, _CMP_NLT_UQ)));
        } else {
            const __m256i nonfinite = _mm256_cmpeq_epi32(
                _mm256_and_si256(_mm256_castps_si256(best), exponent), exponent);
            accepted = unsigned(_mm256_movemask_ps(_mm256_andnot_ps(
                _mm256_castsi256_ps(nonfinite), _mm256_cmp_ps(best, limit, _CMP_GT_OQ))));
        }
        if (!accepted) continue;
        alignas(32) float scores[8];
        alignas(32) int ids[8];
        _mm256_store_ps(scores, best);
        _mm256_store_si256(reinterpret_cast<__m256i*>(ids), labels);
        if constexpr (requires { append.fullGroup(d, scores, ids); }) {
            if (accepted == 0xffu) {
                append.fullGroup(d, scores, ids);
                continue;
            }
        }
        for (; accepted; accepted &= accepted - 1) {
            const auto lane = std::countr_zero(accepted);
            append(d + lane, scores[lane], ids[lane]);
        }
    }
#endif
    for (; d < candidates; ++d) {
        float score = yoloValue(values[4 * candidates + d]);
        int label = 0;
        for (int c = 1; c < classes; ++c) {
            const float next = yoloValue(values[(size_t(c) + 4) * candidates + d]);
            if (next > score) { score = next; label = c; }
        }
        if constexpr (NcnnScores) {
            if (!(score < threshold)) append(d, score, label);
        } else if ((std::bit_cast<uint32_t>(score) & 0x7f800000u) != 0x7f800000u && score > threshold)
            append(d, score, label);
    }
}
template<class Value, class Append>
struct YoloBoxVisitor {
    const Value* values;
    size_t candidates;
    Append& append;
    void operator()(size_t d, float score, int label) const {
        append(d, score, label, yoloValue(values[d]), yoloValue(values[candidates + d]),
               yoloValue(values[2 * candidates + d]), yoloValue(values[3 * candidates + d]));
    }
#if defined(__AVX2__)
    // A full group lets F16C convert eight accepted boxes one plane at a time.
    void fullGroup(size_t d, const float* scores, const int* ids) const
        requires std::is_same_v<Value, uint16_t> {
        alignas(32) float coords[4][8];
        for (size_t plane = 0; plane < 4; ++plane)
            _mm256_store_ps(coords[plane], loadYoloScores(values + plane * candidates + d));
        for (size_t lane = 0; lane < 8; ++lane)
            append(d + lane, scores[lane], ids[lane], coords[0][lane], coords[1][lane],
                   coords[2][lane], coords[3][lane]);
    }
#endif
};
template<bool NcnnScores = false, class Value, class Append>
inline void forEachYoloBox(const Value* values, size_t candidates, int classes, float threshold, Append&& append) {
    forEachYoloCandidate<NcnnScores>(values, candidates, classes, threshold,
                         YoloBoxVisitor<Value, Append>{values, candidates, append});
}
#pragma float_control(pop)
