// DCS's names for the keyboard's keys, as in its bindings files, and their scan codes (US layout).
// Left out: keys that do something in Windows by themselves, or switch on and off.
#pragma once

#include <cstring>

#include "ptt_shared.h"

namespace bitxr {

inline constexpr PttKey kDcsKeys[] = {
    {"Space", 0x39}, {"Enter", 0x1C}, {"Tab", 0x0F}, {"Back", 0x0E},
    {"A", 0x1E}, {"B", 0x30}, {"C", 0x2E}, {"D", 0x20}, {"E", 0x12}, {"F", 0x21}, {"G", 0x22}, {"H", 0x23}, {"I", 0x17},
    {"J", 0x24}, {"K", 0x25}, {"L", 0x26}, {"M", 0x32}, {"N", 0x31}, {"O", 0x18}, {"P", 0x19}, {"Q", 0x10}, {"R", 0x13},
    {"S", 0x1F}, {"T", 0x14}, {"U", 0x16}, {"V", 0x2F}, {"W", 0x11}, {"X", 0x2D}, {"Y", 0x15}, {"Z", 0x2C},
    {"1", 0x02}, {"2", 0x03}, {"3", 0x04}, {"4", 0x05}, {"5", 0x06}, {"6", 0x07}, {"7", 0x08}, {"8", 0x09}, {"9", 0x0A},
    {"0", 0x0B},
    {"`", 0x29}, {"-", 0x0C}, {"=", 0x0D}, {"[", 0x1A}, {"]", 0x1B}, {"\\", 0x2B}, {";", 0x27}, {"'", 0x28}, {",", 0x33},
    {".", 0x34}, {"/", 0x35}, {"OEM102", 0x56},
    {"F1", 0x3B}, {"F2", 0x3C}, {"F3", 0x3D}, {"F4", 0x3E}, {"F5", 0x3F}, {"F6", 0x40}, {"F7", 0x41}, {"F8", 0x42},
    {"F9", 0x43}, {"F10", 0x44}, {"F11", 0x57}, {"F12", 0x58}, {"F13", 0x64}, {"F14", 0x65}, {"F15", 0x66},
    {"Insert", 0x52, true}, {"Delete", 0x53, true}, {"Home", 0x47, true}, {"End", 0x4F, true}, {"PageUp", 0x49, true},
    {"PageDown", 0x51, true}, {"Up", 0x48, true}, {"Down", 0x50, true}, {"Left", 0x4B, true}, {"Right", 0x4D, true},
    {"Num0", 0x52}, {"Num1", 0x4F}, {"Num2", 0x50}, {"Num3", 0x51}, {"Num4", 0x4B}, {"Num5", 0x4C}, {"Num6", 0x4D},
    {"Num7", 0x47}, {"Num8", 0x48}, {"Num9", 0x49}, {"Num.", 0x53}, {"Num*", 0x37}, {"Num-", 0x4A}, {"Num+", 0x4E},
    {"Num/", 0x35, true}, {"NumEnter", 0x1C, true},
    {"LShift", 0x2A}, {"RShift", 0x36}, {"LCtrl", 0x1D}, {"RCtrl", 0x1D, true}, {"LAlt", 0x38}, {"RAlt", 0x38, true},
};

// Null for a name that isn't in the list.
inline const PttKey* dcsKey(const char* name) {
    for (const PttKey& k : kDcsKeys)
        if (!strcmp(k.name, name)) return &k;
    return nullptr;
}

}  // namespace bitxr
