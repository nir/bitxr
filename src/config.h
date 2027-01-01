#pragma once
#include <map>
#include <string>
#include <vector>

#include "hotkeys.h"

namespace bitxr {

// Shading rate used in a VRS ring.
// 1x2 = full rate horizontally, half vertically (one shade per 1 wide x 2 tall).
enum class VrsRing { k1x1, kRadial, k1x2, k2x1, k2x2, k4x4, k4x2, k2x4 };

// [tilt], for tilt.h.
struct TiltSettings {
    bool on[2] = {};             // left, right: the real thumbstick, steadied, and the tilt after a tap; else BitXR leaves it alone
    float rangeDeg = 30;         // this far from the centre is the thumbstick's end
    // For each controller: a short touch of this switches to the tilt, the next back to its real thumbstick.
    std::string switchButton[2] = {"thumbrest_touch", "thumbrest_touch"};  // tilt_buttons.h; read when the app sets up its controllers
    bool triggerFires = true;   // the right trigger, without the virtual stick in hand; only in DCS
    float switchMs = 500;        // it moves from the one to the other in this time
    float dampeningMs = 80;      // how slowly the position follows the hand, against a shaky wrist
    float deadZonePct[2] = {};   // the real thumbsticks: this much of the way from the centre counts as centred, on each axis
    // The centre, for each controller: this far forward and to the right from upright.
    float centerForwardDeg[2] = {10, 10}, centerRightDeg[2] = {};
};

// What BitXR can do in a game: one for each page of the settings app that has something to switch on.
enum Feature : unsigned {
    kCanFov = 1, kCanGeometry = 2, kCanEffects = 4, kCanPacing = 8, kCanPushToTalk = 16, kCanOverlay = 32, kCanKeyboard = 64, kCanThumbstick = 128,
};
inline constexpr unsigned kDcsOnly = kCanGeometry | kCanEffects;  // they know DCS's own rendering
inline constexpr unsigned kAllFeatures = 255;
struct FeatureName {
    unsigned feature;
    const char* name;  // in [games], any case
};
inline constexpr FeatureName kFeatureNames[] = {
    {kCanFov, "field of view"}, {kCanGeometry, "geometry"}, {kCanEffects, "effects"},   {kCanPacing, "pacing"},
    {kCanPushToTalk, "push-to-talk"}, {kCanOverlay, "overlay"}, {kCanKeyboard, "keyboard"}, {kCanThumbstick, "thumbstick"},
};
// A line of [games]: name=features.
struct Game {
    std::string name;  // lower case: part of the exe name or the OpenXR application name; * = any other game
    unsigned features = 0;
    bool operator==(const Game&) const = default;
};

struct Config {
    // [games]: where BitXR works, and with what. In any other game it does nothing.
    std::vector<Game> games = {{"dcs", kAllFeatures}};
    // Seconds between stats lines in the log; 0 = off (no GPU queries issued).
    float statsIntervalSec = 0.0f;

    // Foveated variable rate shading (NVIDIA, via NVAPI). All live.
    bool vrs = true;
    // The mask ([mask.binocular]): rings in viewing-direction space, the same
    // for both eyes, each eye's stretched towards the nose by the parallax of
    // an object at vrsNear. Ring radii in degrees from the ring centre.
    float vrsInner = 20.0f;  // inside: full rate
    float vrsOuter = 29.0f;  // between inner and outer: vrsMid; beyond: vrsFar
    VrsRing vrsMid = VrsRing::k2x1;  // radial = 2x1 left/right, 1x2 top/bottom, 2x2 diagonals
    VrsRing vrsFar = VrsRing::k2x2;  // radial here = 4x2 / 2x4 / 4x4
    // Third ring: beyond vrsEdge degrees, vrsEdgeRate (the edges of the view
    // that are hardly seen in the headset).
    float vrsEdge = 40.0f;
    VrsRing vrsEdgeRate = VrsRing::k4x4;
    // [fov] (fov.h): the view DCS draws, per eye: left, right, up, down edges in degrees from
    // straight ahead; 0 is the headset's own edge. Read when DCS starts.
    bool fovOn = false;
    float fovEdge[2][4] = {};
    // The app's five sliders, from which it writes the edges above (fov.h, Shape). The sizes are
    // in total degrees, 0: the headset's own. fovH below 0: not set, so read them off the edges.
    float fovH = -1, fovOverlap = 0, fovV = 0, fovOffH = 0, fovOffV = 0;
    bool fovNoseFix = false;        // DCS: 3.5 degrees of black past the nose edge (Virtual Desktop)
    bool fovLine = false;           // the headset setup only: a bold yellow line around the edges
    bool fovSmearNarrow = false;    // DCS: blur only the mirrored band plus a little, not the blur's whole reach
    bool fovSmearColour = false;    // the smear: only the edge's colour stretched outwards, not a mirror
    float fovSmearInside = 4.0f;    // pixels: the smear's blur starts this far inside the edge
    float fovSmearBlur = 50.0f;     // %: the blur where it starts (100: twice the default)
    float fovSmearBlurEnd = 50.0f;  // %: the blur at the smear's end; it grows evenly in between
    float fovSmear = 0.0f;  // degrees: past each edge, its colours stretched outwards, fading to black (0: none)
    // Ring centre: degrees up from straight ahead (negative = down).
    float vrsCenterY = -13.0f;
    float vrsCenterX = 0.0f;  // degrees right of straight ahead, the same in both eyes
    // Only apply to render targets that have a depth buffer bound (skips most
    // post-processing and UI passes).
    bool vrsRequireDepth = true;
    // Also VRS eye-size passes that render into one slice of a texture array
    // (DCS's main geometry pass).
    bool vrsArrayTargets = true;
    // Closest distance (metres) that gets the same rate in both eyes.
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
    // downsampleScale x the runtime's recommended size, bitxr resamples it
    // to that size (area-correct Lanczos) and submits the smaller image.
    bool downsample = false;
    float downsampleScale = 0.667f;
    // When this changes to 1, save one eye's image (before and after
    // downsampling) as PNG next to the log.
    int dumpFrame = 0;

    // Screen-space effects ([effects], live). DCS's SSAO is two half-size
    // passes (the AO pass and its blur). ssaoFoveate: the VRS mask's rings with
    // the effects' own rates (fxMid, fxFar, fxEdgeRate). ssaoOff: both passes skipped and
    // their output set to "no occlusion" (wins over ssaoFoveate).
    bool ssaoFoveate = true;
    bool ssaoOff = false;
    // "X": an unidentified [RGBA16F] pass at 2/3 of the eye size, one per eye
    // (~0.35 ms each). Same modes as SSAO; off clears it to black.
    bool xFoveate = true;
    bool xOff = false;
    // SSLR (reflections): its four half-size passes per eye and the
    // compute work that makes its mips skipped, the result set to "no
    // reflection". Skipped while stepped down (fxPerf) too.
    bool sslrOff = false;
    // Show the full-rate region's outer border in the headset as a blue line.
    bool ssaoShowBorder = false;
    // The effects' rates in the mask's rings ([effects] mid_rate, far_rate,
    // edge_rate), apart from the geometry passes'; full rate inside inner_deg.
    VrsRing fxMid = VrsRing::k1x2;
    VrsRing fxFar = VrsRing::k2x2;
    VrsRing fxEdgeRate = VrsRing::k4x4;
    // The same while Adaptive has stepped down (perf_inner_rate, perf_mid_rate,
    // perf_far_rate, perf_edge_rate).
    VrsRing fxPerfInner = VrsRing::k1x2;
    VrsRing fxPerfMid = VrsRing::k2x2;
    VrsRing fxPerfFar = VrsRing::k2x4;
    VrsRing fxPerfEdge = VrsRing::k4x4;
    bool fxPerfForce = false;  // perf_force: these all the time; Adaptive waits
    // Adaptive ([effects] adaptive_load_high/low in percent, adaptive_quiet_sec):
    // when the running mean of the GPU frame time goes above adaptiveOn x the
    // display period, foveated SSAO and X step down to the fxPerf rates
    // above; back up once mean + the step-down's measured saving has
    // stayed below adaptiveOff x the period for adaptiveQuietSec.
    bool adaptive = true;
    float adaptiveOn = 0.94f;
    float adaptiveOff = 0.92f;
    float adaptiveQuietSec = 1.0f;
    // Adaptive stage 2 ([effects] adaptive_ssao_off): when the step-down isn't
    // enough (the load, averaged over a second after a second of settling, is
    // still above adaptiveOn), SSAO is skipped too, as with ssao_off.
    bool adaptiveSsaoOff = true;

    // The stats panel in the headset ([panel], live; stats_panel.h). Where it is:
    // degrees right of and above straight ahead; its size, 1 = about 16 degrees wide.
    bool panelShow = false;
    bool panelLatencyMinusHalf = false;  // hidden: the latency line counts to when the picture first shows, not to its middle
    int panelLightsMin = 1560, panelLightsMax = 1570;  // the size of DCS's step that prepares its lights
    bool panelMemory = false;  // the memory lines too (mem_info.h)
    float panelXDeg = -16.0f, panelYDeg = 2.0f, panelScale = 1.0f;

    // Keyboard shortcuts for the switches (keyboard.ini, live; hotkeys.h).
    Hotkeys hotkeys;

    // Frame pacing ([pacing], live; experimental). on: measure each frame
    // (release from xrWaitFrame, xrEndFrame, GPU done, missed refreshes) and
    // log a summary every 10 s. live: also publish the numbers in shared memory
    // for the settings app's Pacing page.
    bool pacingDebug = false;  // the app's Pacing page shows every switch, not just the one
    bool pacingOn = false;
    bool pacingLive = false;
    bool pacingRecord = false;  // every frame to pacing-*.csv next to the log
    bool pacingTrace = false;   // the app's OpenXR calls to trace-*.csv (call_trace.h)
    // Experiment (wait_shift.h): the app's xrWaitFrame returns at once, and
    // xrEndFrame waits for the runtime instead.
    bool pacingReturnNow = false;
    // With return_immediately: xrWaitFrame waits about this many ms, less for a
    // call that comes late, so that frames start evenly. 0 = not at all. 0..10.
    float pacingMaxWaitMs = 0;
    bool pacingMaxWaitAuto = false;  // BitXR picks that wait
    // How far ahead of the runtime BitXR lets the app go (t_delta.h).
    float pacingAutoSpareMs = 5.5f;   // the GPU done this long before the deadline...
    float pacingAutoPercentile = 75;  // ...for this share of the frames
    float pacingAutoUpMs = 14, pacingAutoDownMs = 1.4f;  // ms per second
    bool pacingSteadyDisplay = true;  // the app's predicted display times follow the runtime's slowly
    bool stutterButton = false;       // the left trigger alone marks a stutter in the log
    // The two shifts below are no longer in the settings app; they count only
    // with [pacing] shifts=1, so values it left in the ini do nothing.
    // Experiment (wait_shift.h): xrWaitFrame returns this many ms later (> 0)
    // or earlier (< 0) than the runtime lets the app go. -10..10, 0 = off.
    float pacingWaitShiftMs = 0;
    // Experiment (display_shift.h): DCS gets the refresh from a clock learned
    // from VD's display times, plus this many ms, instead of VD's own display
    // time. -10..10, 0 = off (VD's times pass through; the clock learns).
    float pacingDisplayShiftMs = 0;
    // A controller's tilt instead of its thumbstick ([tilt], live; tilt.h).
    TiltSettings tilt;
    // Push-to-talk from the VR controllers ([ptt], live): while the aircraft's
    // "COMM Push to talk (VOIP)" buttons are held, hold down this keyboard key.
    bool ptt = false;
    std::string pttKey = "Space";  // a kPttKeys name (ptt_shared.h)
    // On or off for each aircraft ([ptt.aircraft], by the name of its bindings
    // folder in DCS); off for those not listed. On from the start: aircraft in
    // which SRS is known not to hear DCS's own push-to-talk.
    std::map<std::string, bool> pttAircraft = {{"SpitfireLFMkIX", true}, {"FW-190A8", true}, {"FW-190D9", true}};
    // Not an ini key: the rate inside the inner ring (1x1; 2x2 for the
    // stepped-down effects mask).
    VrsRing vrsInnerRate = VrsRing::k1x1;
};

const char* toString(VrsRing r);

// Reads %LOCALAPPDATA%\bitxr\bitxr.ini; missing keys keep their defaults.
Config loadConfig();
// The MSIs up to 0.6.8 replaced bitxr.ini. These settings go from the file they set
// aside to the new one. (Installs leave bitxr.ini alone now; see ini_merge.h.)
void carrySettings(const std::wstring& from, const std::wstring& to);

bool isDcs(const std::string& exeName, const std::string& appName);
// The features of the game with this exe or OpenXR application name; 0 when it isn't in [games].
unsigned gameFeatures(const Config& cfg, const std::string& exeName, const std::string& appName);
// Switches off whatever isn't in features. What the settings app shows and saves doesn't go through this.
void keepOnly(Config& cfg, unsigned features);

// Paths of the inis that loadConfig() reads: bitxr.ini, and the push-to-talk
// settings, which are in a file of their own, never merged (ini_merge.h).
std::wstring configPath();
std::wstring pttConfigPath();
std::wstring keysConfigPath();  // keyboard.ini, for the same reason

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

}  // namespace bitxr
