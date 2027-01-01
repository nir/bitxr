#include "eye.h"

#include <algorithm>
#include <cstdio>

#include "log.h"

namespace bitxr {
namespace {

constexpr XrPosef kIdentity = {{0, 0, 0, 1}, {0, 0, 0}};
// The eyes' orientations change only if the runtime changes its displays.
constexpr int kRotationsEvery = 300, kRotationsRetry = 30;  // frames
constexpr int kFailedSyncs = 3;

}  // namespace

bool EyeGaze::onInstance(XrInstance instance, PFN_xrGetInstanceProcAddr next) {
    std::lock_guard lock(m_mutex);
    m_instance = instance;
    bool ok = true;
#define BITXR_EYE_FN(fn) \
    ok = ok && XR_SUCCEEDED(next(instance, "xr" #fn, reinterpret_cast<PFN_xrVoidFunction*>(&m_fn.fn))) && m_fn.fn;
    BITXR_EYE_FN(GetSystemProperties)
    BITXR_EYE_FN(StringToPath)
    BITXR_EYE_FN(CreateActionSet)
    BITXR_EYE_FN(DestroyActionSet)
    BITXR_EYE_FN(CreateAction)
    BITXR_EYE_FN(SuggestInteractionProfileBindings)
    BITXR_EYE_FN(CreateActionSpace)
    BITXR_EYE_FN(CreateReferenceSpace)
    BITXR_EYE_FN(DestroySpace)
    BITXR_EYE_FN(LocateSpace)
#undef BITXR_EYE_FN
    ok = ok && XR_SUCCEEDED(m_fn.StringToPath(instance, "/interaction_profiles/ext/eye_gaze_interaction", &m_profile)) &&
         XR_SUCCEEDED(m_fn.StringToPath(instance, "/user/eyes_ext/input/gaze_ext/pose", &m_binding));
    if (!ok) logf("eye: the runtime lacks a function or a path for the eye gaze; unavailable");
    return ok;
}

// The action set and the spaces go with the instance.
void EyeGaze::onDestroyInstance() {
    std::lock_guard lock(m_mutex);
    m_appBindings.clear();
    m_set = XR_NULL_HANDLE;
    m_gaze = XR_NULL_HANDLE;
    m_session = XR_NULL_HANDLE;
    m_state = State::kIdle;
    m_gazeSpace = m_viewSpace = XR_NULL_HANDLE;
}

void EyeGaze::onSession(XrSession session, XrSystemId system) {
    std::lock_guard lock(m_mutex);
    destroySpaces();
    m_session = session;
    m_state = State::kIdle;
    m_failedSyncs = 0;
    m_framesToRotations = 0;
    m_watch.reset();
    XrSystemEyeGazeInteractionPropertiesEXT eg{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES, &eg};
    if (XR_SUCCEEDED(m_fn.GetSystemProperties(m_instance, system, &sp)))  // some say no until eye tracking is switched on
        logf("eye: %s says it %s eye gaze; trying either way", sp.systemName, eg.supportsEyeGazeInteraction ? "has" : "has no");
}

void EyeGaze::onDestroySession(XrSession session) {
    std::lock_guard lock(m_mutex);
    if (session != m_session) return;
    destroySpaces();
    m_session = XR_NULL_HANDLE;
    m_state = State::kIdle;
}

void EyeGaze::destroySpaces() {
    for (XrSpace* s : {&m_gazeSpace, &m_viewSpace}) {
        if (*s != XR_NULL_HANDLE) m_fn.DestroySpace(*s);
        *s = XR_NULL_HANDLE;
    }
}

void EyeGaze::onSuggest(const XrInteractionProfileSuggestedBinding* suggested) {
    std::lock_guard lock(m_mutex);
    if (suggested->interactionProfile != m_profile) return;
    m_appBindings.assign(suggested->suggestedBindings, suggested->suggestedBindings + suggested->countSuggestedBindings);
}

bool EyeGaze::createActions() {
    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    snprintf(si.actionSetName, sizeof(si.actionSetName), "bitxr_eye_gaze");
    snprintf(si.localizedActionSetName, sizeof(si.localizedActionSetName), "BitXR eye gaze");
    XrResult r = m_fn.CreateActionSet(m_instance, &si, &m_set);
    if (XR_SUCCEEDED(r)) {
        XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
        ai.actionType = XR_ACTION_TYPE_POSE_INPUT;
        snprintf(ai.actionName, sizeof(ai.actionName), "eye_gaze");
        snprintf(ai.localizedActionName, sizeof(ai.localizedActionName), "BitXR eye gaze");
        r = m_fn.CreateAction(m_set, &ai, &m_gaze);
        if (XR_SUCCEEDED(r)) {
            std::vector<XrActionSuggestedBinding> bindings = m_appBindings;
            bindings.push_back({m_gaze, m_binding});
            XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
            sb.interactionProfile = m_profile;
            sb.countSuggestedBindings = (uint32_t)bindings.size();
            sb.suggestedBindings = bindings.data();
            r = m_fn.SuggestInteractionProfileBindings(m_instance, &sb);
        }
        if (XR_FAILED(r)) m_fn.DestroyActionSet(m_set);
    }
    if (XR_FAILED(r)) {
        logf("eye: the runtime refused the gaze action (%d)", (int)r);
        m_set = XR_NULL_HANDLE;
    }
    return XR_SUCCEEDED(r);
}

XrResult EyeGaze::attach(XrSession session, const XrSessionActionSetsAttachInfo* info, PFN_xrAttachSessionActionSets next) {
    std::lock_guard lock(m_mutex);
    if (session != m_session || m_state != State::kIdle) return next(session, info);
    if (m_set == XR_NULL_HANDLE && !createActions()) {
        m_state = State::kFailed;
        return next(session, info);
    }
    std::vector<XrActionSet> sets(info->actionSets, info->actionSets + info->countActionSets);
    sets.push_back(m_set);
    XrSessionActionSetsAttachInfo with = *info;
    with.countActionSets = (uint32_t)sets.size();
    with.actionSets = sets.data();
    const XrResult r = next(session, &with);
    if (XR_FAILED(r)) {
        const XrResult alone = next(session, info);
        logf("eye: the runtime refused to attach the gaze action (%d); without it: %d", (int)r, (int)alone);
        // Refused both ways, it wasn't the gaze: the app may attach again, and then it gets another try.
        if (XR_SUCCEEDED(alone)) m_state = State::kFailed;
        return alone;
    }
    m_watch.attached();
    XrActionSpaceCreateInfo asi{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    asi.action = m_gaze;
    asi.poseInActionSpace = kIdentity;
    XrReferenceSpaceCreateInfo rsi{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rsi.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    rsi.poseInReferenceSpace = kIdentity;
    XrResult made = m_fn.CreateActionSpace(session, &asi, &m_gazeSpace);
    if (XR_SUCCEEDED(made)) made = m_fn.CreateReferenceSpace(session, &rsi, &m_viewSpace);
    if (XR_SUCCEEDED(made)) {
        m_state = State::kReady;
        logf("eye: gaze action attached");
    } else {
        destroySpaces();
        m_state = State::kFailed;
        logf("eye: the runtime refused a space for the gaze (%d)", (int)made);
    }
    return r;
}

XrResult EyeGaze::sync(XrSession session, const XrActionsSyncInfo* info, PFN_xrSyncActions next) {
    XrActionSet set = XR_NULL_HANDLE;
    bool failing = false;
    {
        std::lock_guard lock(m_mutex);
        if (session == m_session) {
            m_watch.synced();
            failing = m_failedSyncs > 0;
            if (m_state == State::kReady && m_failedSyncs < kFailedSyncs) set = m_set;
        }
    }
    XrResult with = XR_SUCCESS;
    if (set != XR_NULL_HANDLE) {
        std::vector<XrActiveActionSet> active(info->activeActionSets, info->activeActionSets + info->countActiveActionSets);
        active.push_back({set, XR_NULL_PATH});
        XrActionsSyncInfo mine = *info;
        mine.countActiveActionSets = (uint32_t)active.size();
        mine.activeActionSets = active.data();
        with = next(session, &mine);
        if (XR_SUCCEEDED(with) && failing) {
            std::lock_guard lock(m_mutex);
            m_failedSyncs = 0;
        }
        if (XR_SUCCEEDED(with) || with == XR_ERROR_SESSION_LOST || with == XR_ERROR_INSTANCE_LOST) return with;
    }
    const XrResult alone = next(session, info);
    std::lock_guard lock(m_mutex);
    if (session != m_session || m_state != State::kReady) return alone;
    if (XR_SUCCEEDED(alone) && XR_FAILED(with)) {
        logf("eye: the runtime refused to sync the gaze action (%d)", (int)with);
        m_state = State::kFailed;
    }
    m_failedSyncs = XR_FAILED(alone) ? std::min(m_failedSyncs + 1, kFailedSyncs) : 0;
    return alone;
}

EyeGaze::Frame EyeGaze::frame(XrSession session, XrTime t, PFN_xrLocateViews locateViews) {
    std::lock_guard lock(m_mutex);
    Frame f;
    if (session != m_session || m_state == State::kFailed) return f;
    switch (m_watch.frame()) {
        case eye::CallWatch::kNothing: break;
        case eye::CallWatch::kNoAttach:
            logf("eye: the app hasn't attached its action sets (xrAttachSessionActionSets) in %d frames; no gaze without that",
                 eye::CallWatch::kFrames);
            break;
        case eye::CallWatch::kNoSync:
            logf("eye: the app hasn't synced its actions (xrSyncActions) for %d frames; no gaze until it does",
                 eye::CallWatch::kFrames);
            break;
    }
    if (m_state != State::kReady) return f;
    if (--m_framesToRotations <= 0) readEyeRotations(t, locateViews);
    f.eyeRot[0] = m_eyeRot[0];
    f.eyeRot[1] = m_eyeRot[1];
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(m_fn.LocateSpace(m_gazeSpace, m_viewSpace, t, &loc))) return f;
    const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    if ((loc.locationFlags & need) != need) return f;
    const float forward[3] = {0, 0, -1};
    rotate(loc.pose.orientation, forward, f.dir);
    f.valid = f.dir[2] < 0 && f.dir[0] == f.dir[0] && f.dir[1] == f.dir[1];  // ahead, and no NaN
    return f;
}

void EyeGaze::readEyeRotations(XrTime t, PFN_xrLocateViews locateViews) {
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = t;
    li.space = m_viewSpace;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    m_framesToRotations = kRotationsRetry;
    if (XR_FAILED(locateViews(m_session, &li, &vs, 2, &n, views)) || n != 2 ||
        !(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
        return;
    m_framesToRotations = kRotationsEvery;
    for (int e = 0; e < 2; e++) m_eyeRot[e] = views[e].pose.orientation;
}

void EyeGaze::resume() {
    std::lock_guard lock(m_mutex);
    m_watch.synced();
}

eye::Status EyeGaze::status(XrSession session) {
    std::lock_guard lock(m_mutex);
    if (m_state == State::kFailed) return eye::Status::kFailed;
    if (session != m_session || m_state == State::kIdle) return eye::Status::kWaitingAttach;
    return m_watch.syncing() ? eye::Status::kNoGaze : eye::Status::kNotSyncing;
}

}  // namespace bitxr
