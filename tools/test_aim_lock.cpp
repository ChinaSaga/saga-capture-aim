#include "../src/AimLock.h"
#include <array>
#include <cassert>
#include <iostream>

using aimlock::Box;
using aimlock::Memory;
using aimlock::Params;

// Detector rectangles from 1796958567653.jpg. Selection uses the box centre
// distance, while the configured vertical position affects the movement point.
static Box part(int rank, double x, double y, double w, double h)
{
    const double dx = std::round(x + .5 * w) - 240;
    const double dy = std::round(y + .5 * h) - 240;
    const double offset = rank == 3 ? -.5 : rank == 2 ? -.3 : 0.;
    return {x, y, w, h, dx, std::round(dy + offset * h), std::hypot(dx, dy), 0, .9f, rank};
}

static const Box head = part(1, 244, 40, 53, 67);
static const Box body = part(2, 188, 37, 159, 216);
static const Box leftLeg = part(3, 218, 240, 49, 211);
static const Box rightLeg = part(3, 276, 240, 47, 212);

static void replay()
{
    Params p;
    p.holdFrames = 0;
    for (double h : {211., 216., 224.}) {
        const std::array<Box, 4> parts{head, body, part(3, 218, 240, 49, h),
            part(3, 276, 240, 47, h == 211 ? 212 : h)};
        std::array<int, 4> order{0, 1, 2, 3};
        do {
            Box frame[4];
            for (int i = 0; i < 4; ++i) frame[i] = parts[order[i]];
            for (int prior : {2, 3}) {
                Memory mem;
                aimlock::select(&parts[prior], 1, p, mem);
                for (int i = 0; i < 60; ++i) {
                    const auto r = aimlock::select(frame, 4, p, mem);
                    assert(r.sameTarget && !r.held && r.index >= 0 && r.anchor >= 0);
                    assert(order[r.index] == 0 && order[r.anchor] == 1 && mem.count == 4);
                }
            }
        } while (std::next_permutation(order.begin(), order.end()));
    }
}

static void handover()
{
    Params p;
    for (const Box& leg : {leftLeg, rightLeg}) {
        Memory mem;
        const Box frame[]{leg, body, head};
        for (int n : {1, 2, 3, 2, 1}) {
            const auto r = aimlock::select(frame, n, p, mem);
            assert(!r.held && r.index == n - 1 && mem.count == n);
            if (n > 1) assert(r.sameTarget);
        }
        // Even when the previous leg disappears on the first body frame.
        auto r = aimlock::select(&body, 1, p, mem);
        assert(r.sameTarget && r.index == 0);
        r = aimlock::select(&leg, 1, p, mem);
        assert(r.sameTarget && r.index == 0);
    }
    // Ranks are configurable, not anatomical class IDs.
    Box reordered[]{head, body, leftLeg, rightLeg};
    std::swap(reordered[0].lockType, reordered[2].lockType);
    reordered[3].lockType = reordered[2].lockType;
    Memory mem;
    const auto r = aimlock::select(reordered, 4, p, mem);
    assert(r.index == 2 && r.anchor == 1 && mem.count == 4);
}

static void neighbours()
{
    Params p;
    // Two overlapping torsos. Each inner leg is also inside the other torso's
    // horizontal span. Neither limb may join the two people into one cluster.
    const Box frame[]{head, body, leftLeg, rightLeg,
        part(1, 332, 40, 53, 67), part(2, 276, 37, 159, 216),
        part(3, 306, 240, 49, 211), part(3, 364, 240, 47, 212)};
    for (int i : {2, 3, 6, 7}) {
        Memory mem;
        aimlock::select(&frame[i], 1, p, mem);
        const auto r = aimlock::select(frame, 8, p, mem);
        const int start = i < 4 ? 0 : 4;
        assert(r.sameTarget && r.index == start && r.anchor == start + 1 && mem.count == 4);
        for (int m = 0; m < 4; ++m) assert(mem.part[m].x == frame[start + m].x);
    }
    assert(!aimlock::sameBody(body, part(3, 330, 240, 49, 211), p));
    assert(!aimlock::sameBody(body, part(3, 218, 340, 49, 211), p));
    assert(!aimlock::sameBody(body, part(1, 244, 251, 53, 67), p));
    // The original stickiness rule must still apply to a different person.
    const Box separate[]{leftLeg, part(2, 300, 37, 159, 216)};
    Memory mem;
    aimlock::select(separate, 1, p, mem);
    const auto r = aimlock::select(separate, 2, p, mem);
    assert(r.sameTarget && r.index == 0 && mem.count == 1);
}

int main()
{
    replay();
    handover();
    neighbours();
    std::cout << "PASS dual legs, priority handover, 24 input orders, height jitter and neighbours\n";
}
