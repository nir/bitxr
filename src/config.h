#pragma once
#include <string>
#include <vector>

namespace oxring {

// Shading rate used in a VRS ring.
// 1x2 = full rate horizontally, half vertically (one shade per 1 wide x 2 tall).
enum class VrsRing { k1x1, kRadial, k1x2, k2x1, k2x2, k4x4, k4x2, k2x4 };

// Shape of the VRS mask.
//   radial:    rings around each eye's own centre (per eye).
//   binocular: rings in viewing-direction space, the same for both eyes, each
//              eye's stretched towards the nose by near-object parallax;
//              rates 1x1, 2x1/1x2, 2x2 only.
enum class VrsMask { kRadial, kBinocular };

struct Config {
    // Case-insensitive substrings matched against the exe file name and the
    // OpenXR applicationName. Empty list matches nothing.
    std::vector<std::string> apps = {"DCS"};
    // Seconds between stats lines in the log; 0 = off (no GPU queries issued).
    float statsIntervalSec = 0.0f;

    // Foveated variable rate shading (NVIDIA, via NVAPI). All live.
    bool vrs = true;
    // Ring radii as a fraction of the half-image size from the eye centre
    // (1.0 = the middle of the image edges).
    float vrsInner = 0.40f;  // inside: full rate
    float vrsOuter = 0.75f;  // between inner and outer: vrsMid; beyond: vrsFar
    VrsRing vrsMid = VrsRing::kRadial;  // radial = 2x1 left/right, 1x2 top/bottom, 2x2 diagonals
    VrsRing vrsFar = VrsRing::k2x2;     // radial here = 4x2 / 2x4 / 4x4
    // Offsets added to the FOV-derived eye centres, as a fraction of the eye
    // image: x towards the nose (mirrored per eye), y up.
    float vrsCenterX = -0.05f;
    float vrsCenterY = -0.125f;
    // Only apply to render targets that have a depth buffer bound (skips most
    // post-processing and UI passes).
    bool vrsRequireDepth = true;
    // Also VRS eye-size passes that render into one slice of a texture array
    // (DCS's main geometry pass).
    bool vrsArrayTargets = true;
    VrsMask vrsMask = VrsMask::kRadial;
    // binocular: closest distance (metres) that gets the same rate in both eyes.
    float vrsNear = 0.35f;
    // When this changes to N > 0, the next N frames' render-target binds are
    // all written to the log (size, formats, depth, order, VRS decision).
    int vrsTrace = 0;
    // Diagnostic: VRS on one pass type at a time, cycling, with its number drawn in the view.
    bool vrsCycle = false;
    // Pass types never given VRS: substrings matched against "[colour formats]
    // depth=[format]" (default: DCS's water geometry pass and its MSAA edge lighting pass).
    std::vector<std::string> vrsSkip;
    float vrsCycleSec = 2.0f;
    // Tint the image sent to the runtime by shading rate.
    bool vrsDebug = false;
    // Opacity of that tint (2x rates; 4x rates get 1.25-1.5x this).
    float vrsDebugAlpha = 0.12f;

    // Downsampling (live). When on and the app renders an eye larger than
    // downsampleScale x the runtime's recommended size, oxring resamples it
    // to that size (area-correct Lanczos) and submits the smaller image.
    bool downsample = false;
    float downsampleScale = 0.667f;
    // When this changes to 1, save one eye's image (before and after
    // downsampling) as PNG next to the log.
    int dumpFrame = 0;
};

const char* toString(VrsRing r);
const char* toString(VrsMask m);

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
