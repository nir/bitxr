#include "eye_layer.h"

#include <atomic>
#include <cstring>
#include <utility>

#include "eye_mask.h"
#include "eye_status.h"
#include "log.h"

namespace bitxr::eyelayer {
namespace {

using eye::Status;

enum class Mode {
    kAbsent,  // nothing is set up: off when the app started, or the runtime has no eye gaze
    kOff,     // set up, but switched off, or there are no rings to move
    kOn,
};

struct Counts {
    uint64_t from = 0;  // ms; 0 = from the next frame
    uint32_t frames = 0, valid = 0, moves = 0;
};

struct State {
    // How the last instance was made.
    bool wanted = false, hasGaze = false;
    XrResult refused = XR_SUCCESS;  // what the attempt with the extension gave

    std::atomic<Mode> mode{Mode::kAbsent};
    EyeGaze gaze;

    // The layer's mutex held from here on.
    EyeSettings settings;
    eye::GazeFilter filter;
    bool ringsMoved = false;  // what onEndFrame said last
    EyeStatus shown{Status::kOffAtStart, 0, 0};
    int statusLines = 0;
    Counts second, sinceLog;
    std::string message;
};
State g;

void setStatus(Status s) {
    g.shown.status = s;
    publishEyeStatus(g.shown);
    if (g.statusLines++ < 20) logf("eye: %s", eye::describe(s));  // blinks can switch often
}

bool fixedRings(GazeRings& rings) {
    rings = {};
    return std::exchange(g.ringsMoved, false);
}

}  // namespace

XrResult createInstance(PFN_xrCreateApiLayerInstance next, const XrInstanceCreateInfo* info,
                        const XrApiLayerCreateInfo* chain, XrInstance* instance, bool wanted) {
    g.wanted = wanted;
    g.hasGaze = false;
    g.refused = XR_SUCCESS;
    if (!wanted) return next(info, chain, instance);
    std::vector<const char*> exts(info->enabledExtensionNames, info->enabledExtensionNames + info->enabledExtensionCount);
    for (const char* e : exts) g.hasGaze |= !strcmp(e, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
    if (!g.hasGaze) {
        exts.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
        XrInstanceCreateInfo with = *info;
        with.enabledExtensionCount = (uint32_t)exts.size();
        with.enabledExtensionNames = exts.data();
        const XrResult res = next(&with, chain, instance);
        g.hasGaze = XR_SUCCEEDED(res);
        if (g.hasGaze) return res;
        g.refused = res;
    }
    return next(info, chain, instance);
}

void init(XrInstance instance, PFN_xrGetInstanceProcAddr next) {
    g.mode = Mode::kAbsent;
    g.settings.tracking = g.wanted;
    g.statusLines = 0;
    g.shown = {};
    g.message.clear();
    if (!g.wanted) return setStatus(Status::kOffAtStart);
    if (!g.hasGaze) {
        logf("eye: no instance with eye gaze (%d). Steam Frame: turn on eye tracking in the headset and, in Steam Link's "
             "settings, sharing eye tracking data with other apps on this PC", (int)g.refused);
        return setStatus(Status::kNoExtension);
    }
    if (!g.gaze.onInstance(instance, next)) return setStatus(Status::kFailed);
    g.mode = Mode::kOff;
}

void configure(const EyeSettings& s, bool foveated) {
    const bool switched = s.tracking != g.settings.tracking;
    if (!(s == g.settings)) g.filter.settingsChanged();
    g.settings = s;
    if (g.mode == Mode::kAbsent) {
        if (switched && s.tracking)
            g.message = g.shown.status == Status::kOffAtStart ? "Eye tracking: On from DCS's next start" : "Eye tracking: Not available";
        return;
    }
    const Mode mode = s.tracking && foveated ? Mode::kOn : Mode::kOff;
    if (mode != g.mode) {
        g.filter.reset();
        g.second = g.sinceLog = {};
        if (mode == Mode::kOn) g.gaze.resume();
        g.mode = mode;
    }
    const Status off = s.tracking ? Status::kNoFoveation : Status::kOff;
    if (mode == Mode::kOff && g.shown.status != off) setStatus(off);
}

void shutdown() {
    if (g.mode.exchange(Mode::kAbsent) != Mode::kAbsent) g.gaze.onDestroyInstance();
    withdrawEyeStatus();
}

void onSession(XrSession session, XrSystemId system) {
    if (g.mode == Mode::kAbsent) return;
    g.filter.reset();
    g.gaze.onSession(session, system);
}

void onDestroySession(XrSession session) {
    if (g.mode != Mode::kAbsent) g.gaze.onDestroySession(session);
}

void onSuggest(const XrInteractionProfileSuggestedBinding* suggested) {
    if (g.mode != Mode::kAbsent) g.gaze.onSuggest(suggested);
}

XrResult attach(XrSession session, const XrSessionActionSetsAttachInfo* info, PFN_xrAttachSessionActionSets next) {
    return g.mode == Mode::kAbsent ? next(session, info) : g.gaze.attach(session, info, next);
}

XrResult sync(XrSession session, const XrActionsSyncInfo* info, PFN_xrSyncActions next) {
    return g.mode == Mode::kOn ? g.gaze.sync(session, info, next) : next(session, info);
}

bool onEndFrame(XrSession session, XrTime displayTime, PFN_xrLocateViews locateViews, uint64_t nowMs, float statsSec,
                GazeRings& rings) {
    if (g.mode != Mode::kOn) return fixedRings(rings);
    const EyeSettings& s = g.settings;
    const EyeGaze::Frame f = g.gaze.frame(session, displayTime, locateViews);
    const bool moved = g.filter.step(s, f.valid, f.dir, nowMs) &&
                       gazeToCenters(g.filter.dir(), f.eyeRot, s.offsetX, s.offsetY, s.maxDeg, rings.center);

    Status status = g.gaze.status(session);
    if (status == Status::kNoGaze && g.filter.following()) status = Status::kFollowing;
    if (status != g.shown.status) setStatus(status);
    for (Counts* c : {&g.second, &g.sinceLog}) {
        if (!c->from) c->from = nowMs;
        c->frames++;
        c->valid += f.valid;
        c->moves += moved;
    }
    if (const uint64_t ms = nowMs - g.second.from; ms >= 1000) {
        g.shown = {status, 100 * g.second.valid / g.second.frames, g.second.moves * 1000.0f / ms};
        publishEyeStatus(g.shown);
        g.second = {nowMs};
    }
    if (const double sec = (nowMs - g.sinceLog.from) / 1000.0; statsSec > 0 && sec >= statsSec) {
        logf("eye stats %.1fs: %s %u%% of frames with a valid gaze, %.1f ring moves/s", sec, eye::describe(status),
             100 * g.sinceLog.valid / g.sinceLog.frames, g.sinceLog.moves / sec);
        g.sinceLog = {nowMs};
    }

    if (moved) {
        rings.on = true;
        rings.inner = s.inner, rings.outer = s.outer, rings.edge = s.edge;
        g.ringsMoved = true;
        return true;
    }
    return !g.filter.following() && fixedRings(rings);
}

std::string takeMessage() { return std::exchange(g.message, {}); }

}  // namespace bitxr::eyelayer
