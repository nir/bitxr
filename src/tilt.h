// A controller's tilt instead of its thumbstick ([tilt], proof of concept): the app
// (DCS) asks for the thumbstick's position and gets how far the controller leans to the
// side and forward, as if it were a joystick. So any axis the app can bind to a
// thumbstick can be flown with the hand, a rudder say.
//
// It works on the values OpenXR hands the app, below anything DCS does with them: it is
// the same whether DCS counts the hand as free, on the stick or on the throttle.
//
// The tilt comes from the space the app made for its own grip (or aim) pose action. Only
// for the freeze button (Settings::freezeButton), which DCS may not ask OpenXR for, are
// there actions of BitXR's own, in a set of its own, added to what the app hands the runtime.
// That can only be done while the app sets up its controllers, and is only done if freeze
// is on then; if the runtime refuses it, the app's own call is made unchanged.
#pragma once

#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>

#include <string>

#include "config.h"

namespace bitxr::tilt {

using Settings = TiltSettings;  // config.h

// Looks up the runtime functions needed. Call once per instance.
void init(XrInstance instance, PFN_xrGetInstanceProcAddr next);
void shutdown();
void configure(const Settings& s);

// What the app sets up; recorded also while off, since apps do it only once.
void onCreateAction(const XrActionCreateInfo* info, XrAction action);
void onDestroyAction(XrAction action);
void onSuggestBindings(const XrInteractionProfileSuggestedBinding* suggested);
void onCreateActionSpace(XrSession session, const XrActionSpaceCreateInfo* info, XrSpace space);
void onDestroySpace(XrSpace space);
void onDestroySession();  // before the runtime destroys it

// The app's calls, made with the freeze button added where it is wanted.
XrResult suggestBindings(XrInstance instance, const XrInteractionProfileSuggestedBinding* suggested,
                         PFN_xrSuggestInteractionProfileBindings next);
XrResult attachActionSets(XrSession session, const XrSessionActionSetsAttachInfo* info, PFN_xrAttachSessionActionSets next);
XrResult syncActions(XrSession session, const XrActionsSyncInfo* info, PFN_xrSyncActions next);

// "Left stick frozen" after a short touch of the freeze button, once; mostly empty.
std::string takeMessage();

void onWaitFrame(XrTime predictedDisplayTime);
void onSync(XrSession session);  // after the app's successful xrSyncActions: reads the tilt

// After the runtime's answer: puts the tilt in, if the action is a thumbstick it is on
// for. With no tracking the thumbstick's own value stays. One atomic load when off.
void onState(const XrActionStateGetInfo* info, XrActionStateFloat* state);
void onState(const XrActionStateGetInfo* info, XrActionStateVector2f* state);

}  // namespace bitxr::tilt
