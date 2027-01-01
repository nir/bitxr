#pragma once
// Eye tracking's settings: section [eye] of eye-tracking.ini, a file of its own
// next to bitxr.ini. They are part of Config (config.h), so they are read,
// reloaded live and applied with the others. bitxr.ini.example explains the keys.

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace bitxr {

struct EyeSettings {
    bool tracking = false;  // off when the app starts: nothing of eye tracking is set up until it starts again
    // The rings while they follow the eyes, degrees; < 0: as the geometry rings.
    float inner = -1, outer = -1, edge = -1;
    float minMove = 1;   // degrees the gaze moves before the rings do
    int updateEvery = 2;  // frames between two moves, unless the gaze jumps by jumpDeg
    float jumpDeg = 5;
    float holdMs = 400;  // a lost gaze is kept this long (blinks)
    float offsetX = 0, offsetY = 0;  // degrees added to the gaze, + right / + up
    float maxDeg = 35;   // the rings' centre stays within this of straight ahead

    bool operator==(const EyeSettings&) const = default;
};

// get(key): the key's text in the file, empty if it isn't there. Empty means the
// default. What can't be read is named in the log and counts as the default too.
EyeSettings parseEyeSettings(const std::function<std::string(const char* key)>& get);

// Every key with its text, in the file's order.
std::vector<std::pair<const char*, std::string>> eyeSettingsKeys(const EyeSettings& s);

}  // namespace bitxr
