// A controller's tilt instead of its thumbstick ([tilt], proof of concept): the app
// (DCS) asks for the thumbstick's position and gets how far the controller leans to the
// side and forward, as if it were a joystick. So any axis the app can bind to a
// thumbstick can be flown with the hand, a rudder say.
//
// It works on the values OpenXR hands the app, below anything DCS does with them: it is
// the same whether DCS counts the hand as free, on the stick or on the throttle.
//
// The tilt comes from the space the app made for its own grip (or aim) pose action. Only
// for the switch button (Settings::switchButton), which DCS may not ask OpenXR for, are
// there actions of BitXR's own, in a set of its own, added to what the app hands the runtime.
// That can only be done while the app sets up its controllers, and is only done if tilt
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
// tellsFlights: onNewFlight() will be called for this game.
void configure(const Settings& s, bool tellsFlights = false);

// What the app sets up; recorded also while off, since apps do it only once.
void onCreateAction(const XrActionCreateInfo* info, XrAction action);
void onDestroyAction(XrAction action);
void onSuggestBindings(const XrInteractionProfileSuggestedBinding* suggested);
void onCreateActionSpace(XrSession session, const XrActionSpaceCreateInfo* info, XrSpace space);
void onDestroySpace(XrSpace space);
void onDestroySession();  // before the runtime destroys it

// The app's calls, made with the switch button added where it is wanted.
XrResult suggestBindings(XrInstance instance, const XrInteractionProfileSuggestedBinding* suggested,
                         PFN_xrSuggestInteractionProfileBindings next);
XrResult attachActionSets(XrSession session, const XrSessionActionSetsAttachInfo* info, PFN_xrAttachSessionActionSets next);
XrResult syncActions(XrSession session, const XrActionsSyncInfo* info, PFN_xrSyncActions next);

// DCS put the user in an aircraft (flying), or a mission ended: the real thumbsticks are on until the
// next tap of the switch button, as they are when the game starts. The hands aren't in place yet then.
void onNewFlight(bool flying);

// The right controller's tilt moves its thumbstick: on, and not switched to the thumbstick.
bool rightFlies();

// "Left on thumbstick" after a tap of the switch button or as a flight begins, once;
// mostly empty. ms: how long to show it.
struct Message {
    std::string text;
    uint32_t ms = 0;
};
Message takeMessage(int hand);

void onWaitFrame(XrTime predictedDisplayTime);
void onSync(XrSession session);  // after the app's successful xrSyncActions: reads the tilt

// After the runtime's answer: puts the tilt in, if the action is a thumbstick it is on
// for. With no tracking the thumbstick's own value stays. One atomic load when off.
void onState(const XrActionStateGetInfo* info, XrActionStateFloat* state);
void onState(const XrActionStateGetInfo* info, XrActionStateVector2f* state);

}  // namespace bitxr::tilt
