#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

namespace coefficient_move {
struct Point { double x=0, y=0; };
inline bool finite(double v) {
    return (std::bit_cast<std::uint64_t>(v)&0x7ff0000000000000ull)!=0x7ff0000000000000ull;
}
// Smooth radial fit to the sample displacements. The multiplier starts at
// one and decreases, while displacement keeps growing as distance^0.44.
inline double distanceMultiplier(double distance) {
    const double r = distance / 42.0;
    // (1 + r^8)^(-0.07), evaluated with a bounded power for very large r.
    const double t = r <= 1 ? r : 1 / r;
    const double t2 = t * t, t4 = t2 * t2;
    const double weight = std::pow(1 + t4 * t4, -0.07);
    return r <= 1 ? weight : weight * std::pow(r, -0.56);
}
inline double effectiveDistance(double distance) {
    return distance * distanceMultiplier(distance);
}

inline Point calculate(Point point, double factor) {
    if (!finite(factor) || factor <= 0 || !finite(point.x) || !finite(point.y)) return {};
    const double distance = std::hypot(point.x, point.y);
    if (distance == 0 || !finite(distance)) return {};
    const double gain = (std::min)(factor, 10.0) * distanceMultiplier(distance);
    return {point.x * gain, point.y * gain};
}

// Carry sub-count motion into the next observation of the same target.
struct CommandAccumulator {
    Point remainder{};
    Point quantize(Point move) {
        const Point total{move.x + remainder.x, move.y + remainder.y};
        const Point command{std::nearbyint(total.x), std::nearbyint(total.y)};
        remainder = {total.x - command.x, total.y - command.y};
        return command;
    }
};
}
