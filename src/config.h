#pragma once
#include <string>
#include <vector>

namespace oxring {

struct Config {
    bool enabled = true;
    // Case-insensitive substrings matched against the exe file name and the
    // OpenXR applicationName. Empty list matches nothing.
    std::vector<std::string> apps = {"DCS"};
    // Render resolution handed to the app, as a fraction of the runtime's
    // recommended size. Ignored when render_width/render_height are set.
    float renderScale = 0.6667f;
    unsigned renderWidth = 0;
    unsigned renderHeight = 0;
    // Size of the upscaled image submitted to the runtime, as a fraction of
    // the runtime's recommended size.
    float outputScale = 1.0f;
    // 0 disables the sharpening pass.
    float sharpness = 0.4f;
    // Seconds between GPU-cost summary lines in the log; 0 = off (no queries issued).
    float statsIntervalSec = 0.0f;
};

// Reads %LOCALAPPDATA%\oxring\oxring.ini; missing keys keep their defaults.
Config loadConfig();

bool appMatches(const Config& cfg, const std::string& exeName, const std::string& appName);

}  // namespace oxring
