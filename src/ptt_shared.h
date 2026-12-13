// What the layer (in DCS) tells the settings app's Push-to-talk page, live:
// a small named shared memory block. The layer writes, the app only reads.
// Also the keys push-to-talk can hold, which both need.
#pragma once
#include <windows.h>

#include <cstdint>
#include <cstring>

namespace bitxr {

// ------------------------------------------------------------------ keys
// By scan code, which is what DirectInput (SRS) reads; letters are named as on
// a US keyboard. Left out: keys that do something in Windows by themselves.
struct PttKey {
    const char* name;  // in the ini and the app
    uint16_t scan;
    bool extended = false;
};

inline constexpr PttKey kPttKeys[] = {
    {"Space", 0x39},
    {"Right Ctrl", 0x1D, true}, {"Right Shift", 0x36}, {"Right Alt", 0x38, true},
    {"A", 0x1E}, {"B", 0x30}, {"C", 0x2E}, {"D", 0x20}, {"E", 0x12}, {"F", 0x21}, {"G", 0x22}, {"H", 0x23}, {"I", 0x17},
    {"J", 0x24}, {"K", 0x25}, {"L", 0x26}, {"M", 0x32}, {"N", 0x31}, {"O", 0x18}, {"P", 0x19}, {"Q", 0x10}, {"R", 0x13},
    {"S", 0x1F}, {"T", 0x14}, {"U", 0x16}, {"V", 0x2F}, {"W", 0x11}, {"X", 0x2D}, {"Y", 0x15}, {"Z", 0x2C},
    {"1", 0x02}, {"2", 0x03}, {"3", 0x04}, {"4", 0x05}, {"5", 0x06}, {"6", 0x07}, {"7", 0x08}, {"8", 0x09}, {"9", 0x0A},
    {"0", 0x0B},
    {"F1", 0x3B}, {"F2", 0x3C}, {"F3", 0x3D}, {"F4", 0x3E}, {"F5", 0x3F}, {"F6", 0x40}, {"F7", 0x41}, {"F8", 0x42},
    {"F9", 0x43}, {"F10", 0x44}, {"F11", 0x57}, {"F12", 0x58},
    {"Insert", 0x52, true}, {"Delete", 0x53, true}, {"Home", 0x47, true}, {"End", 0x4F, true}, {"Page Up", 0x49, true},
    {"Page Down", 0x51, true},
    {"Num 0", 0x52}, {"Num 1", 0x4F}, {"Num 2", 0x50}, {"Num 3", 0x51}, {"Num 4", 0x4B}, {"Num 5", 0x4C}, {"Num 6", 0x4D},
    {"Num 7", 0x47}, {"Num 8", 0x48}, {"Num 9", 0x49},
};

// Space for a name that isn't in the list.
inline const PttKey& pttKey(const char* name) {
    for (const PttKey& k : kPttKeys)
        if (!_stricmp(k.name, name)) return k;
    return kPttKeys[0];
}

// Press or release the key as a keyboard would.
inline bool sendPttKey(const PttKey& key, bool down) {
    INPUT in = {};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = key.scan;
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (key.extended ? KEYEVENTF_EXTENDEDKEY : 0) | (down ? 0 : KEYEVENTF_KEYUP);
    return SendInput(1, &in, sizeof(in)) == 1;
}

// --------------------------------------------------------- shared memory
constexpr uint32_t kPttMagic = 0x33545450;  // "PTT3"; changes with the layout, as does the name below
constexpr uint32_t kPttEvents = 64;         // ring size

struct PttEvent {
    // 1-based number of the event; 0 while it is being written.
    volatile uint32_t seq;
    uint16_t hour, minute, second, ms;  // local time
    uint32_t isKey;                     // about the keyboard key, not a controller button
    char text[112];
};

struct PttShared {
    volatile uint32_t magic;
    uint32_t pid;                   // the app the layer runs in
    volatile uint32_t enabled;      // the switch, as the layer sees it
    volatile uint32_t controls;     // controller buttons found for the current controllers
    volatile uint32_t keyDown;      // the layer holds the key down right now
    volatile uint32_t eventCount;   // events written so far; newest is ring[(eventCount - 1) % kPttEvents]
    volatile uint64_t lastSyncMs;   // GetTickCount64 of the app's last controller read
    char key[16];                   // the key last pressed, a kPttKeys name
    char held[128];                 // "Left Y + Right stick click"; empty = nothing held
    // The aircraft and its binding. bindingSeq is odd while they are written.
    volatile uint32_t bindingSeq;
    uint32_t bindingState;          // DcsBinding::State
    char aircraft[64];
    char profile[64];               // DcsBinding::profile, the aircraft's name in the ini
    char binding[192];              // "Left Y + Right stick click"
    PttEvent ring[kPttEvents];
};

// BITXR_PTT_NAME overrides it in tests, so they never mix with a running DCS.
inline const wchar_t* pttSharedName() {
    static wchar_t name[128];
    if (!name[0] && !GetEnvironmentVariableW(L"BITXR_PTT_NAME", name, 128)) wcscpy_s(name, L"Local\\BitXR_ptt3");
    return name;
}

}  // namespace bitxr
