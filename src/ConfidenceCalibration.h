#pragma once
#include <algorithm>
#include <array>
#include <cmath>

namespace confidence_calibration {
struct Entry { int size; float ratio; };
// Shared by all model-group engines. Add measured anchors here to extend the
// range; new sizes between anchors interpolate without any web/config change.
inline constexpr std::array<Entry,13> table{{
    {256, .80f}, {288, .80f}, {320, .86f}, {352, .86f},
    {384, .90f}, {416, .90f}, {448, .92f}, {480, .92f},
    {512, .92f}, {544, .92f}, {576, .92f}, {608, .92f},
    {640, 1.f},
}};
inline constexpr float crosshairThreshold=.36f;

inline float ratioForSize(int size) {
    if(size<=0) return 1.f; // No known model-group input size.
    if(size<=table.front().size) return table.front().ratio;
    for(size_t i=1;i<table.size();++i) {
        const auto& lo=table[i-1];const auto& hi=table[i];
        if(size<=hi.size) {
            const float part=float(size-lo.size)/float(hi.size-lo.size);
            return lo.ratio+(hi.ratio-lo.ratio)*part;
        }
    }
    return table.back().ratio; // Preserve the webpage value as the ceiling.
}
inline float effective(float configured, int modelSize) {
    const float base=(std::clamp)(std::isfinite(configured)?configured:.5f,.1f,1.f);
    return base*ratioForSize(modelSize);
}
inline float inferenceFloor(float target, bool needsCross) {
    return needsCross?(std::min)(target,crosshairThreshold):target;
}
inline bool accepts(float score, int category, int crossCategory, float target) {
    return score >= (category==crossCategory ? crosshairThreshold : target);
}
}
