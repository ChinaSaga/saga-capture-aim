#pragma once
#include <cmath>
#include <algorithm>

namespace trajectory_steps {
inline void prepare(float x, float y, float* curve, float scale, bool learned) {
    const float bound = std::hypot(x, y) + 2.0f;
    bool valid = learned;
    if (learned) {
        const float origin[2] = {curve[0], curve[1]};
        for (int i = 0; i < 20; ++i) {
            curve[i] = (curve[i] - origin[i % 2]) * scale;
            valid = valid && std::isfinite(curve[i]) && std::abs(curve[i]) <= bound;
        }
    }
    if (valid) {
        double length = 0;
        double previousX = 0, previousY = 0;
        for (int i = 1; i <= 10; ++i) {
            const double nextX = i == 10 ? x : curve[i*2] - curve[0];
            const double nextY = i == 10 ? y : curve[i*2+1] - curve[1];
            length += std::hypot(nextX-previousX, nextY-previousY);
            previousX = nextX;
            previousY = nextY;
        }
        valid = length <= 2 * std::hypot(x,y) + std::sqrt(2.0);
    }
    if (!valid) for (int i = 0; i < 10; ++i) {
        curve[i*2] = x * i / 10.0f;
        curve[i*2+1] = y * i / 10.0f;
    }
}
// Round cumulative endpoints, then subtract counts already sent. This preserves
// the final integer displacement even for sub-count and negative curve segments.
struct Displacement { int x = 0, y = 0; };
template<class Send,class Pause>
Displacement emit(float x,float y,const float* curve,int groups,Send send,Pause pause) {
    if (std::abs(x) <= 1 && std::abs(y) <= 1) {
        const int dx = int(std::round(x)), dy = int(std::round(y));
        if ((dx || dy) && send(dx, dy)) return {dx,dy};
        return {};
    }
    int sentX=0,sentY=0;
    for(int k=0;k<groups;++k) {
        const double position = (k + 1) * 10.0 / groups;
        const int index = static_cast<int>(position);
        const double fraction = position - index;
        const auto endpoint = [&](int axis, float finalValue) {
            if (index >= 10) return double(finalValue);
            const double first = curve[index * 2 + axis] - curve[axis];
            const double second = index == 9 ? finalValue : curve[(index + 1) * 2 + axis] - curve[axis];
            return first + (second - first) * fraction;
        };
        const int endX = int(std::round(endpoint(0, x)));
        const int endY = int(std::round(endpoint(1, y)));
        const int dx=endX-sentX,dy=endY-sentY;
        if (dx || dy) {
            if (!send(dx,dy)) return {sentX,sentY};
            if (k+1<groups) pause();
        }
        sentX=endX;sentY=endY;
    }
    return {sentX,sentY};
}
}
