// What the layer (in DCS) tells the settings app's Push-to-talk page, live:
// a small named shared memory block. The layer writes, the app only reads.
#pragma once
#include <windows.h>

#include <cstdint>

namespace bitxr {

constexpr uint32_t kPttMagic = 0x31545450;  // "PTT1"; changes with the layout
constexpr uint32_t kPttEvents = 64;         // ring size

struct PttEvent {
    // 1-based number of the event; 0 while it is being written.
    volatile uint32_t seq;
    uint16_t hour, minute, second, ms;  // local time
    char text[116];
};

struct PttShared {
    volatile uint32_t magic;
    uint32_t pid;                   // the app the layer runs in
    volatile uint32_t enabled;      // the switch, as the layer sees it
    volatile uint32_t controls;     // controller buttons found for the current controllers
    volatile uint32_t keyDown;      // the layer holds the key down right now
    volatile uint32_t eventCount;   // events written so far; newest is ring[(eventCount - 1) % kPttEvents]
    volatile uint64_t lastSyncMs;   // GetTickCount64 of the app's last controller read
    char held[128];                 // "Left Y + Right stick click"; empty = nothing held
    PttEvent ring[kPttEvents];
};

// BITXR_PTT_NAME overrides it in tests, so they never mix with a running DCS.
inline const wchar_t* pttSharedName() {
    static wchar_t name[128];
    if (!name[0] && !GetEnvironmentVariableW(L"BITXR_PTT_NAME", name, 128)) wcscpy_s(name, L"Local\\BitXR_ptt");
    return name;
}

// Press or release Space as a keyboard would: by scan code, which is what
// DirectInput (SRS) reads.
inline bool sendSpace(bool down) {
    INPUT in = {};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = 0x39;
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
    return SendInput(1, &in, sizeof(in)) == 1;
}

}  // namespace bitxr
