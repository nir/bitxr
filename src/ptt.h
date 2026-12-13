// Push-to-talk from the VR controllers ([ptt]): watches the controller buttons
// the app (DCS) already reads through OpenXR, and holds a keyboard key for the
// combo that DCS's "COMM Push to talk (VOIP)" is bound to in the aircraft flown
// (dcs_binding.h), for apps that can't see VR controllers, such as SRS. The
// combo's last button holds the key: with left Y + right stick click, it goes
// down when the stick is clicked while Y is held, and up when the stick is let
// go, whatever Y does meanwhile.
//
// Read only towards OpenXR: no action set, action or binding of its own. It
// remembers which of the app's actions sit on which button, and after each of
// the app's xrSyncActions reads those actions' states.
#pragma once

#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>

#include <map>
#include <string>

namespace bitxr::ptt {

// Looks up the runtime functions needed. Call once per instance.
void init(XrInstance instance, PFN_xrGetInstanceProcAddr next);
void shutdown();  // instance destroyed: forgets everything, releases the key

// The switch, the key to hold (a kPttKeys name), and the aircraft it is on or
// off for (DcsBinding::profile names; off for those not in it).
void configure(bool on, const std::string& key, const std::map<std::string, bool>& aircraft);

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
