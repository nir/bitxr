// Push-to-talk from the VR controllers ([ptt]): watches the controller buttons
// the app (DCS) already reads through OpenXR, and holds a keyboard key (Space)
// for a button combo (left Y + right stick click), for apps that can't see VR
// controllers, such as SRS. The combo's last button holds the key: it goes down
// when the stick is clicked while Y is held, and up when the stick is let go,
// whatever Y does meanwhile.
//
// Read only towards OpenXR: no action set, action or binding of its own. It
// remembers which of the app's actions sit on which button, and after each of
// the app's xrSyncActions reads those actions' states.
#pragma once

#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>

namespace bitxr::ptt {

// Looks up the runtime functions needed. Call once per instance.
void init(XrInstance instance, PFN_xrGetInstanceProcAddr next);
void shutdown();  // instance destroyed: forgets everything, releases the key

void setEnabled(bool on);

// What the app sets up; recorded also while off, since apps do it only once.
void onCreateAction(XrActionSet set, const XrActionCreateInfo* info, XrAction action);
void onSuggestBindings(const XrInteractionProfileSuggestedBinding* suggested);
// Before the runtime destroys them.
void onDestroyAction(XrAction action);
void onDestroyActionSet(XrActionSet set);
void onDestroySession();

// After the app's successful xrSyncActions. Costs one atomic load when off.
void onSync(XrSession session, const XrActionsSyncInfo* info, XrResult result);

}  // namespace bitxr::ptt
