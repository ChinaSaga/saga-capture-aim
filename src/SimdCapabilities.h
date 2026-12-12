#pragma once
#include <intrin.h>

namespace simd {
struct Avx512 {
    bool byteWord;
    bool bytePermute;
};

inline Avx512 avx512() {
    static const Avx512 caps = []() -> Avx512 {
        int regs[4]{};
        __cpuid(regs, 0);
        if (regs[0] < 7) return {};
        __cpuidex(regs, 1, 0);
        if (!(regs[2] & (1 << 27)) || (_xgetbv(0) & 0xe6) != 0xe6) return {};
        __cpuidex(regs, 7, 0);
        const bool fAndBw = (static_cast<unsigned>(regs[1]) & 0x40010000u) == 0x40010000u;
        return {fAndBw, fAndBw && (regs[2] & 2)}; // AVX-512 VBMI
    }();
    return caps;
}
}
