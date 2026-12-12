#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

// CATBOX libkm_protocol_v2.0_udp.so, little-endian Win64 wire format.
// Field layout reference: github.com/kvmaibox/kmboxnet, NetConfig/kmboxNet.h.
namespace cat::km {
constexpr uint32_t connect = 0xaf3c2828, monitor = 0x27388020;
constexpr uint32_t move = 0xaede7345, autoMove = 0xaede7346, keyboard = 0x123c2c2f;
constexpr uint32_t buttonCommand[] = {0x9823ae8d, 0x238d8212, 0x97a3ae8d, 0x238d8212, 0x238d8212};
struct Header {
    uint32_t uuid, argument, sequence, command;
};
struct Mouse {
    uint32_t buttons;
    int32_t x, y, wheel, reserved[10];
};
struct Keyboard {
    uint8_t modifiers, reserved;
    uint8_t keys[10];
};
struct Report {
    uint8_t mouseId, buttons;
    int16_t x, y, wheel;
    uint8_t keyboardId, modifiers, keys[10];
};
static_assert(sizeof(Header) == 16 && sizeof(Mouse) == 56 && sizeof(Keyboard) == 12 && sizeof(Report) == 20);

// Settings use Linux input codes, KM uses USB HID keyboard usages.
constexpr std::array<uint8_t,128> usage = {
    0,41,30,31,32,33,34,35,36,37,38,39,45,46,42,43,      // 0..15
    20,26,8,21,23,28,24,12,18,19,47,48,40,224,4,22,
    7,9,10,11,13,14,15,51,52,53,225,49,29,27,6,25,
    5,17,16,54,55,56,229,85,226,44,57,58,59,60,61,62,
    63,64,65,66,67,83,71,95,96,97,86,92,93,94,87,89,
    90,91,98,99,0,0,100,68,69,0,0,0,0,0,0,0,
    88,228,84,70,230,0,74,82,75,80,79,77,81,78,73,76,
    0,0,0,0,0,103,0,72,0,0,0,0,0,227,231,101
};
constexpr auto linuxCode = [] {
    std::array<uint8_t,256> table{};
    for (size_t i = 1; i < usage.size(); ++i)
        if (usage[i]) table[usage[i]] = static_cast<uint8_t>(i);
    return table;
}();

inline bool update(Keyboard& state, uint16_t code, bool down) {
    if (code >= usage.size() || !usage[code]) return false;
    const auto key = usage[code];
    if (key >= 224) {
        const auto bit = uint8_t(1u << (key - 224));
        if (down) state.modifiers |= bit;
        else state.modifiers &= ~bit;
        return true;
    }
    auto* end = state.keys + sizeof(state.keys);
    auto* slot = std::find(state.keys, end, key);
    if (!down) {
        if (slot != end) {
            std::move(slot + 1, end, slot);
            end[-1] = 0;
        }
    } else if (slot == end) {
        slot = std::find(state.keys, end, 0);
        if (slot == end) return false;
        *slot = key;
    }
    return true;
}
}
