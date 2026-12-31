// The buttons that can switch between a controller's tilt and its thumbstick ([tilt] left_ and right_switch_button), and which of them
// the controllers have. OpenXR has no list of a controller's buttons to ask for: the VR setup
// asks the runtime about each of these and saves the ones it has, for the page's drop-downs.
#pragma once

#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "config.h"

namespace bitxr::tilt {

inline constexpr char kTouchProfile[] = "/interaction_profiles/oculus/touch_controller";

struct Button {
    const char* id;     // in the ini
    const char* name;   // on the page
    int hands;          // which controllers have it: 1 left, 2 right
    const char* input;  // after /user/hand/<hand>/input/
    const char* press = nullptr;  // for a touch: the same button's press, which means the touch doesn't count
};

inline constexpr Button kButtons[] = {
    {"thumbrest_touch", "Thumb rest, touch", 3, "thumbrest/touch"},
    {"thumbstick_touch", "Thumbstick, touch", 3, "thumbstick/touch", "thumbstick/click"},
    {"thumbstick_press", "Thumbstick, press", 3, "thumbstick/click"},
    {"x_touch", "X, touch", 1, "x/touch", "x/click"},
    {"x_press", "X, press", 1, "x/click"},
    {"y_touch", "Y, touch", 1, "y/touch", "y/click"},
    {"y_press", "Y, press", 1, "y/click"},
    {"a_touch", "A, touch", 2, "a/touch", "a/click"},
    {"a_press", "A, press", 2, "a/click"},
    {"b_touch", "B, touch", 2, "b/touch", "b/click"},
    {"b_press", "B, press", 2, "b/click"},
    {"trigger_touch", "Trigger, touch", 3, "trigger/touch", "trigger/value"},
    {"trigger_press", "Trigger, press", 3, "trigger/value"},
    {"grip_press", "Grip, press", 3, "squeeze/value"},
    {"menu_press", "Menu, press", 1, "menu/click"},
};
inline constexpr int kButtonCount = (int)std::size(kButtons);

inline std::string inputPath(int hand, const char* input) {
    return std::string(hand ? "/user/hand/right/input/" : "/user/hand/left/input/") + input;
}

// The first, the thumb rest, for a name that isn't one of this hand's. hand: 0 left, 1 right.
inline const Button& buttonOf(int hand, const std::string& id) {
    for (const Button& b : kButtons)
        if (b.hands >> hand & 1 && id == b.id) return b;
    return kButtons[0];
}

// The one to use for a controller that has the buttons in found (a bit for each of kButtons):
// the one set, if it has it; else the first of these it has. The trigger, the grip and the
// menu button are never taken unasked, since the hand uses them in the cockpit.
inline std::string pickButton(int hand, unsigned found, const std::string& set) {
    auto has = [&](const std::string& id) {
        for (int i = 0; i < kButtonCount; i++)
            if (found >> i & 1 && kButtons[i].hands >> hand & 1 && id == kButtons[i].id) return true;
        return false;
    };
    if (has(set)) return set;
    const std::string upper = hand ? "b" : "y", lower = hand ? "a" : "x";
    for (const std::string& id : {std::string("thumbrest_touch"), std::string("thumbstick_touch"), upper + "_touch", lower + "_touch",
                                  std::string("thumbstick_press"), upper + "_press", lower + "_press"})
        if (has(id)) return id;
    return set;
}

// What the VR setup found.
struct Found {
    bool seen = false;      // it has run with a controller on
    unsigned buttons[2] = {};  // left, right: a bit for each of kButtons
};

inline std::wstring foundButtonsFile() {
    const std::wstring ini = configPath();  // beside it
    return ini.substr(0, ini.find_last_of(L"\\/") + 1) + L"controller-buttons.txt";
}

inline Found readFound() {
    Found found;
    FILE* f = nullptr;
    if (_wfopen_s(&f, foundButtonsFile().c_str(), L"r") || !f) return found;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        found.seen |= !strcmp(line, "seen");
        for (int h = 0; h < 2; h++)
            for (int i = 0; i < kButtonCount; i++)
                if (line == std::string(h ? "right " : "left ") + kButtons[i].id) found.buttons[h] |= 1u << i;
    }
    fclose(f);
    return found;
}

// Of a controller that was off this time, what was found before stays.
inline void writeFound(const unsigned (&buttons)[2]) {
    const Found before = readFound();
    FILE* f = nullptr;
    if (_wfopen_s(&f, foundButtonsFile().c_str(), L"w") || !f) return;
    fprintf(f, "# The controllers' buttons, as BitXR's VR setup last found them.\nseen\n");
    for (int h = 0; h < 2; h++)
        for (int i = 0; i < kButtonCount; i++)
            if ((buttons[h] ? buttons[h] : before.buttons[h]) >> i & 1) fprintf(f, "%s %s\n", h ? "right" : "left", kButtons[i].id);
    fclose(f);
}

}  // namespace bitxr::tilt
