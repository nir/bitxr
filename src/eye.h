#pragma once
// The gaze, through XR_EXT_eye_gaze_interaction, from any runtime that has it.
//
// The gaze is an input action, so it needs an action set, which goes along with
// the app's own in its xrAttachSessionActionSets and xrSyncActions calls. The
// app always gets the result its own call would have got: whatever the runtime
// says about the added set, the app's call is then made as the app made it. The
// layer never attaches or syncs by itself, since a session's sets can be
// attached only once and the app's own attach would then fail.
//
// Calls may come from any thread.

#ifndef XR_NO_PROTOTYPES
#define XR_NO_PROTOTYPES
#endif
#include <openxr/openxr.h>

#include <mutex>
#include <vector>

#include "eye_logic.h"
#include "eye_math.h"

namespace bitxr {

class EyeGaze {
public:
    // The instance has the extension. False: it can't be used after all (the log says why).
    bool onInstance(XrInstance instance, PFN_xrGetInstanceProcAddr next);
    void onDestroyInstance();
    void onSession(XrSession session, XrSystemId system);  // after xrCreateSession
    void onDestroySession(XrSession session);              // before xrDestroySession

    // The app's calls, made through next with the gaze's action set added.
    XrResult attach(XrSession session, const XrSessionActionSetsAttachInfo* info, PFN_xrAttachSessionActionSets next);
    XrResult sync(XrSession session, const XrActionsSyncInfo* info, PFN_xrSyncActions next);
    // The app's bindings for the eye gaze profile, if it makes any. A later
    // suggestion for a profile replaces the earlier one, so ours repeats them.
    void onSuggest(const XrInteractionProfileSuggestedBinding* suggested);

    struct Frame {
        bool valid = false;
        float dir[3] = {0, 0, -1};  // the gaze in head (VIEW) space, unit, -Z forward
        XrQuaternionf eyeRot[2] = {{0, 0, 0, 1}, {0, 0, 0, 1}};  // the eyes' views relative to the head
    };
    // Once a frame: the gaze at time t.
    Frame frame(XrSession session, XrTime t, PFN_xrLocateViews locateViews);

    // sync() is called again after a while without: the app counts as syncing for now.
    void resume();

    // What keeps the gaze from arriving: kWaitingAttach, kNotSyncing or kFailed; kNoGaze if nothing does.
    eye::Status status(XrSession session);

private:
    enum class State { kIdle, kReady, kFailed };  // of the session: before the attach, spaces made, given up

    bool createActions();  // once per instance, before the first attach
    void destroySpaces();
    void readEyeRotations(XrTime t, PFN_xrLocateViews locateViews);

    std::mutex m_mutex;
    XrInstance m_instance = XR_NULL_HANDLE;
    XrPath m_profile = XR_NULL_PATH, m_binding = XR_NULL_PATH;
    std::vector<XrActionSuggestedBinding> m_appBindings;
    XrActionSet m_set = XR_NULL_HANDLE;
    XrAction m_gaze = XR_NULL_HANDLE;

    XrSession m_session = XR_NULL_HANDLE;
    State m_state = State::kIdle;
    XrSpace m_gazeSpace = XR_NULL_HANDLE, m_viewSpace = XR_NULL_HANDLE;
    int m_failedSyncs = 0;  // in a row, with and without our set; after a few only the app's until one works again
    XrQuaternionf m_eyeRot[2] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
    int m_framesToRotations = 0;
    eye::CallWatch m_watch;

    struct Fn {
        PFN_xrGetSystemProperties GetSystemProperties;
        PFN_xrStringToPath StringToPath;
        PFN_xrCreateActionSet CreateActionSet;
        PFN_xrDestroyActionSet DestroyActionSet;
        PFN_xrCreateAction CreateAction;
        PFN_xrSuggestInteractionProfileBindings SuggestInteractionProfileBindings;
        PFN_xrCreateActionSpace CreateActionSpace;
        PFN_xrCreateReferenceSpace CreateReferenceSpace;
        PFN_xrDestroySpace DestroySpace;
        PFN_xrLocateSpace LocateSpace;
    } m_fn{};
};

}  // namespace bitxr
