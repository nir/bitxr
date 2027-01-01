#pragma once
// Eye tracking in the layer: the foveated rings follow the gaze (eye.h) as far
// as the settings say (eye_settings.h). layer.cpp calls this from its hooks.
//
// Off when the app starts: the instance is made as the app asked, and every
// call here passes the app's on at once. It takes a new start to come on, since
// actions can only be attached when a session begins. Switched off later, or
// with nothing foveated: the app's sync is passed on as it is and the gaze isn't
// asked for.

#include <openxr/openxr_loader_negotiation.h>

#include <string>

#include "eye.h"

namespace bitxr {
struct GazeRings;
}

namespace bitxr::eyelayer {

// createApiLayerInstance: next, with the eye gaze extension added if wanted,
// and as the app asked if that fails.
XrResult createInstance(PFN_xrCreateApiLayerInstance next, const XrInstanceCreateInfo* info,
                        const XrApiLayerCreateInfo* chain, XrInstance* instance, bool wanted);
// For the instance made last, once the log is open; then the settings.
void init(XrInstance instance, PFN_xrGetInstanceProcAddr next);
// Also whenever they change; the layer's mutex held. foveated: there are rings to move.
void configure(const EyeSettings& s, bool foveated);
void shutdown();

void onSession(XrSession session, XrSystemId system);
void onDestroySession(XrSession session);
void onSuggest(const XrInteractionProfileSuggestedBinding* suggested);
XrResult attach(XrSession session, const XrSessionActionSetsAttachInfo* info, PFN_xrAttachSessionActionSets next);
XrResult sync(XrSession session, const XrActionsSyncInfo* info, PFN_xrSyncActions next);

// xrEndFrame, the layer's mutex held: the rings for the gaze at the frame's
// display time. True: they changed. locateViews: the runtime's own. statsSec: a
// line in the log this often; 0 = none.
bool onEndFrame(XrSession session, XrTime displayTime, PFN_xrLocateViews locateViews, uint64_t nowMs, float statsSec,
                GazeRings& rings);

// Something to say in the headset, once; mostly empty.
std::string takeMessage();

}  // namespace bitxr::eyelayer
