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
    // false (output_mode=runtime): output per eye is always the runtime's size.
    // true  (output_mode=relative): output = app's image x (runtime size / size told to the app),
    //       so the app's own resolution multiplier (DCS pixel density) carries into the output.
    bool outputRelative = false;
    // If the needed scale is within 1 +/- this on both axes, the app's image is
    // submitted to the runtime as is (no GPU work).
    float passthroughTolerance = 0.02f;
    // 0 disables the sharpening pass.
    float sharpness = 0.4f;
    // Seconds between GPU-cost summary lines in the log; 0 = off (no queries issued).
    float statsIntervalSec = 0.0f;
};

// Reads %LOCALAPPDATA%\oxring\oxring.ini; missing keys keep their defaults.
Config loadConfig();

bool appMatches(const Config& cfg, const std::string& exeName, const std::string& appName);

// Path of the ini that loadConfig() reads.
std::wstring configPath();

// Watches the ini on a background thread (directory change notifications,
// no polling) and re-parses it after a short debounce. The render thread
// only checks generation(), a single atomic load, and calls take() when it
// has changed.
class ConfigWatcher {
public:
    void start(const Config& initial);
    void stop();
    uint64_t generation() const;  // bumps on every successful reload
    Config take();                // latest config (takes a lock; call only when generation changed)

private:
    void run();
    struct Impl;
    Impl* m_impl = nullptr;
};

}  // namespace oxring
