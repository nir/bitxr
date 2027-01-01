#pragma once
// Keyboard shortcuts ([keys] in keyboard.ini): a key combination that flips one
// of BitXR's switches in flight, as clicking it in the settings app does. The
// new value counts at once and is written to bitxr.ini, so the app shows it.
// None is set until the user picks one: DCS gets the keys too, and has a
// command of its own on most combinations of a modifier and a function key.
//
// The keys are only looked at (GetAsyncKeyState, once a frame, the bound ones
// only): the app gets them too. They count while one of the app's windows is in
// front, and only with exactly the modifiers they are bound with.

#include <windows.h>

#include <array>
#include <optional>
#include <string>

namespace bitxr {

struct Config;

enum HotkeyAction { kKeySsaoOff, kKeyEffects, kKeyGeometry, kKeyPacing, kKeyOverlay, kKeyEye, kKeySslrOff, kKeyActions };
inline constexpr int kKeysInApp = kKeySslrOff;  // those from here on: only for who adds them to keyboard.ini, not in the app
// Names in keyboard.ini (an empty value = none).
inline constexpr const wchar_t* kHotkeyIni[kKeyActions] = {L"ssao_off", L"ssao_water", L"geometry", L"pacing", L"overlay",
                                                                 L"eye_tracking", L"sslr_off"};
// The defaults up to 0.8.0. They still count for the keys that a keyboard.ini
// from then doesn't name, so nobody's shortcuts change. Without the file there
// are none: Ctrl+F10, Ctrl+F11 and Ctrl+F12 are view commands in DCS (the map,
// the free camera, the civil traffic view), so looking around switched BitXR's
// features, the experimental pacing among them, and saved that to the ini.
inline constexpr const char* kHotkeyLegacy[kKeyActions] = {"Ctrl+F8", "Ctrl+F9", "Ctrl+F10", "Ctrl+F11", "Ctrl+F12", "", ""};

struct HotkeyName {
    const char* name;
    int vk;
};
inline constexpr HotkeyName kHotkeyNames[] = {
    {"None", 0},
    {"F1", VK_F1}, {"F2", VK_F2}, {"F3", VK_F3}, {"F4", VK_F4}, {"F5", VK_F5}, {"F6", VK_F6}, {"F7", VK_F7},
    {"F8", VK_F8}, {"F9", VK_F9}, {"F10", VK_F10}, {"F11", VK_F11}, {"F12", VK_F12},
    {"A", 'A'}, {"B", 'B'}, {"C", 'C'}, {"D", 'D'}, {"E", 'E'}, {"F", 'F'}, {"G", 'G'}, {"H", 'H'}, {"I", 'I'},
    {"J", 'J'}, {"K", 'K'}, {"L", 'L'}, {"M", 'M'}, {"N", 'N'}, {"O", 'O'}, {"P", 'P'}, {"Q", 'Q'}, {"R", 'R'},
    {"S", 'S'}, {"T", 'T'}, {"U", 'U'}, {"V", 'V'}, {"W", 'W'}, {"X", 'X'}, {"Y", 'Y'}, {"Z", 'Z'},
    {"0", '0'}, {"1", '1'}, {"2", '2'}, {"3", '3'}, {"4", '4'}, {"5", '5'}, {"6", '6'}, {"7", '7'}, {"8", '8'},
    {"9", '9'},
    {"Num 0", VK_NUMPAD0}, {"Num 1", VK_NUMPAD1}, {"Num 2", VK_NUMPAD2}, {"Num 3", VK_NUMPAD3},
    {"Num 4", VK_NUMPAD4}, {"Num 5", VK_NUMPAD5}, {"Num 6", VK_NUMPAD6}, {"Num 7", VK_NUMPAD7},
    {"Num 8", VK_NUMPAD8}, {"Num 9", VK_NUMPAD9}, {"Num .", VK_DECIMAL}, {"Num /", VK_DIVIDE},
    {"Num *", VK_MULTIPLY}, {"Num -", VK_SUBTRACT}, {"Num +", VK_ADD},
    {"Left", VK_LEFT}, {"Right", VK_RIGHT}, {"Up", VK_UP}, {"Down", VK_DOWN},
    {"Insert", VK_INSERT}, {"Delete", VK_DELETE}, {"Home", VK_HOME}, {"End", VK_END}, {"Page Up", VK_PRIOR},
    {"Page Down", VK_NEXT},
};

struct Hotkey {
    bool ctrl = false, alt = false, shift = false;
    int key = 0;  // index in kHotkeyNames; 0 = none
    bool operator==(const Hotkey&) const = default;
    bool bound() const { return key != 0; }
    // Windows turns Shift + a numpad digit (or .) into End, Down and so on.
    bool shiftedNumpad() const {
        const int vk = kHotkeyNames[key].vk;
        return shift && ((vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) || vk == VK_DECIMAL);
    }
};
using Hotkeys = std::array<Hotkey, kKeyActions>;

// "Ctrl+Alt+F9", as in keyboard.ini; empty or unknown = none.
std::string toString(const Hotkey& k);
Hotkey parseHotkey(const std::string& s);

// Render thread, once a frame. When a shortcut was pressed, returns what it did
// ("Geometry: Foveated"), else an empty string. changed is then cfg with the new
// values, which are being written to the ini on a thread of its own; it is left
// empty otherwise, so a frame without a press copies no settings.
std::string pollHotkeys(const Config& cfg, std::optional<Config>& changed);

}  // namespace bitxr
