// A controller's tilt instead of its thumbstick ([tilt], proof of concept): the app
// (DCS) asks for the thumbstick's position and gets how far the controller leans to the
// side and forward, as if it were a joystick. So any axis the app can bind to a
// thumbstick can be flown with the hand, a rudder say.
//
// It works on the values OpenXR hands the app, below anything DCS does with them: it is
// the same whether DCS counts the hand as free, on the stick or on the throttle.
//
// No action or binding of its own: the tilt comes from the space the app made for its
// own grip (or aim) pose action.
#pragma once

#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>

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

void onWaitFrame(XrTime predictedDisplayTime);
void onSync(XrSession session);  // after the app's successful xrSyncActions: reads the tilt

// After the runtime's answer: puts the tilt in, if the action is a thumbstick it is on
// for. With no tracking the thumbstick's own value stays. One atomic load when off.
void onState(const XrActionStateGetInfo* info, XrActionStateFloat* state);
void onState(const XrActionStateGetInfo* info, XrActionStateVector2f* state);

}  // namespace bitxr::tilt
