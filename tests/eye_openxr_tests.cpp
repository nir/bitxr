// The OpenXR side of eye tracking (eye.cpp, eye_layer.cpp), alone and chained
// with controller tilt (tilt.cpp) as layer.cpp does it, against a strict fake
// runtime: one attach per session, attached sets are fixed, only they can be
// synced. See eye_tests.cpp.
#include <cmath>
#include <cstring>
#include <map>
#include <set>

#include "config.h"
#include "eye_check.h"
#include "eye_layer.h"
#include "eye_mask.h"
#include "eye_status.h"
#include "tilt.h"

using namespace bitxr;
using eye::Status;

// ------------------------------------------------------------------ what eye_layer.cpp calls
static EyeStatus g_status;
static bool g_statusThere = false;
namespace bitxr {
void publishEyeStatus(const EyeStatus& s) { g_status = s, g_statusThere = true; }
void withdrawEyeStatus() { g_statusThere = false; }
bool readEyeStatus(EyeStatus&) { return false; }
std::wstring dataDir() { return L"."; }  // tilt.cpp's
}  // namespace bitxr

// ------------------------------------------------------------------ the runtime
namespace rt {
using Handle = uint64_t;
template <class T>
Handle h(T handle) { return (Handle)handle; }

std::set<Handle> attached, fixedSets;
std::map<Handle, std::set<Handle>> sessionSets;
std::map<Handle, std::string> setName, pathName;
std::map<Handle, Handle> actionSet;
Handle next = 100;
int creates, gazeCreates, spaces, suggested, attaches, syncs, locates, viewLocates;
std::set<std::string> synced;  // by the last sync that worked
bool hasExtension, refuseSpaces, viewsFail;
std::string refuseAttach, refuseSync;  // the set the runtime won't take
XrResult syncAlways;                   // != 0: what every sync gives
XrSpaceLocationFlags flags;
XrQuaternionf gaze, eyes[2];

void reset() {
    attached.clear(), fixedSets.clear(), sessionSets.clear(), actionSet.clear(), setName.clear(), synced.clear();
    creates = gazeCreates = spaces = suggested = attaches = syncs = locates = viewLocates = 0;
    hasExtension = true, refuseSpaces = viewsFail = false;
    refuseAttach = refuseSync = "";
    syncAlways = XR_SUCCESS;
    flags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    gaze = eyes[0] = eyes[1] = {0, 0, 0, 1};
    g_log.clear();
}

XrResult XRAPI_CALL Create(const XrInstanceCreateInfo* i, const XrApiLayerCreateInfo*, XrInstance* o) {
    creates++;
    for (uint32_t k = 0; k < i->enabledExtensionCount; k++)
        if (!strcmp(i->enabledExtensionNames[k], XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME)) {
            gazeCreates++;
            if (!hasExtension) return XR_ERROR_EXTENSION_NOT_PRESENT;
        }
    *o = (XrInstance)(uintptr_t)1;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL GetSystemProperties(XrInstance, XrSystemId, XrSystemProperties* p) {
    snprintf(p->systemName, sizeof(p->systemName), "fake headset");
    return XR_SUCCESS;
}
XrResult XRAPI_CALL StringToPath(XrInstance, const char* s, XrPath* p) {
    for (const auto& [path, name] : pathName)
        if (name == s) return *p = path, XR_SUCCESS;
    pathName[*p = next++] = s;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL PathToString(XrInstance, XrPath p, uint32_t cap, uint32_t* n, char* s) {
    *n = (uint32_t)snprintf(s, cap, "%s", pathName[p].c_str()) + 1;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL CreateActionSet(XrInstance, const XrActionSetCreateInfo* i, XrActionSet* s) {
    *s = (XrActionSet)next++;
    setName[h(*s)] = i->actionSetName;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL DestroyActionSet(XrActionSet) { return XR_SUCCESS; }
XrResult XRAPI_CALL CreateAction(XrActionSet s, const XrActionCreateInfo*, XrAction* a) {
    if (fixedSets.count(h(s))) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    *a = (XrAction)next++;
    actionSet[h(*a)] = h(s);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL SuggestBindings(XrInstance, const XrInteractionProfileSuggestedBinding* b) {
    for (uint32_t i = 0; i < b->countSuggestedBindings; i++)
        if (fixedSets.count(actionSet[h(b->suggestedBindings[i].action)])) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    suggested = (int)b->countSuggestedBindings;
    return XR_SUCCESS;
}
XrResult makeSpace(XrSpace* s) {
    if (refuseSpaces && spaces > 0) return XR_ERROR_OUT_OF_MEMORY;
    spaces++;
    *s = (XrSpace)next++;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL CreateActionSpace(XrSession, const XrActionSpaceCreateInfo*, XrSpace* s) { return makeSpace(s); }
XrResult XRAPI_CALL CreateReferenceSpace(XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* s) { return makeSpace(s); }
XrResult XRAPI_CALL DestroySpace(XrSpace) {
    spaces--;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL LocateSpace(XrSpace, XrSpace, XrTime, XrSpaceLocation* l) {
    locates++;
    l->pose.orientation = gaze;
    l->locationFlags = flags;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL LocateViews(XrSession, const XrViewLocateInfo*, XrViewState* s, uint32_t, uint32_t* n, XrView* v) {
    viewLocates++;
    if (viewsFail) return XR_ERROR_RUNTIME_FAILURE;
    *n = 2;
    s->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT;
    for (int e = 0; e < 2; e++) v[e].pose.orientation = eyes[e];
    return XR_SUCCESS;
}
XrResult XRAPI_CALL Attach(XrSession s, const XrSessionActionSetsAttachInfo* i) {
    attaches++;
    if (attached.count(h(s))) return XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
    for (uint32_t k = 0; k < i->countActionSets; k++) {
        const std::string& name = setName[h(i->actionSets[k])];
        if (name.empty()) return XR_ERROR_HANDLE_INVALID;
        if (name == refuseAttach) return XR_ERROR_RUNTIME_FAILURE;
    }
    attached.insert(h(s));
    for (uint32_t k = 0; k < i->countActionSets; k++) {
        sessionSets[h(s)].insert(h(i->actionSets[k]));
        fixedSets.insert(h(i->actionSets[k]));
    }
    return XR_SUCCESS;
}
XrResult XRAPI_CALL Sync(XrSession s, const XrActionsSyncInfo* i) {
    syncs++;
    if (syncAlways) return syncAlways;
    std::set<std::string> names;
    for (uint32_t k = 0; k < i->countActiveActionSets; k++) {
        const Handle set = h(i->activeActionSets[k].actionSet);
        if (!sessionSets[h(s)].count(set)) return XR_ERROR_ACTIONSET_NOT_ATTACHED;
        if (setName[set] == refuseSync) return XR_ERROR_RUNTIME_FAILURE;
        names.insert(setName[set]);
    }
    synced = names;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL Unused() { return XR_ERROR_RUNTIME_FAILURE; }
XrResult XRAPI_CALL Gipa(XrInstance, const char* n, PFN_xrVoidFunction* f) {
    static const std::map<std::string, PFN_xrVoidFunction> all = {
#define FN(name) {"xr" #name, reinterpret_cast<PFN_xrVoidFunction>(name)}
        FN(GetSystemProperties), FN(StringToPath), FN(PathToString), FN(CreateActionSet), FN(DestroyActionSet),
        FN(CreateAction), FN(CreateActionSpace), FN(CreateReferenceSpace), FN(DestroySpace), FN(LocateSpace),
#undef FN
        {"xrSuggestInteractionProfileBindings", reinterpret_cast<PFN_xrVoidFunction>(SuggestBindings)},
        {"xrGetActionStateBoolean", reinterpret_cast<PFN_xrVoidFunction>(Unused)},
        {"xrGetActionStateFloat", reinterpret_cast<PFN_xrVoidFunction>(Unused)},
        {"xrGetActionStateVector2f", reinterpret_cast<PFN_xrVoidFunction>(Unused)}};
    const auto it = all.find(n);
    *f = it == all.end() ? nullptr : it->second;
    return *f ? XR_SUCCESS : XR_ERROR_FUNCTION_UNSUPPORTED;
}
}  // namespace rt

// ------------------------------------------------------------------ DCS, with the layer's hooks
static XrResult XRAPI_CALL attachWithEyes(XrSession s, const XrSessionActionSetsAttachInfo* i) { return eyelayer::attach(s, i, rt::Attach); }
static XrResult XRAPI_CALL syncWithEyes(XrSession s, const XrActionsSyncInfo* i) { return eyelayer::sync(s, i, rt::Sync); }

static const XrActionSet kNotASet = (XrActionSet)(uintptr_t)5;

struct App {
    Config cfg;
    XrInstance instance = XR_NULL_HANDLE;
    XrSession session = (XrSession)(uintptr_t)11;
    XrActionSet set = XR_NULL_HANDLE;
    GazeRings rings;  // as last given to Vrs
    int ringCalls = 0;
    uint64_t now = 1000;
    App() { cfg.eye.tracking = true; }

    void start() {
        const char* own[] = {"XR_KHR_D3D11_enable"};
        XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
        ci.enabledExtensionCount = 1;
        ci.enabledExtensionNames = own;
        CHECK(eyelayer::createInstance(rt::Create, &ci, nullptr, &instance, cfg.eye.tracking) == XR_SUCCESS, "create");
        tilt::init(instance, rt::Gipa);
        tilt::configure(cfg.tilt);
        eyelayer::init(instance, rt::Gipa);
        configure();
        CHECK(eyelayer::takeMessage().empty(), "a message at the start");
        XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
        snprintf(si.actionSetName, sizeof(si.actionSetName), "app");
        rt::CreateActionSet(instance, &si, &set);
        suggest("/interaction_profiles/oculus/touch_controller");
        eyelayer::onSession(session, 1);
    }
    void configure() { eyelayer::configure(cfg.eye, cfg.vrs || cfg.ssaoFoveate || cfg.xFoveate); }  // as layer.cpp does
    void suggest(const char* profile) {
        XrAction action;
        XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
        rt::CreateAction(set, &ai, &action);
        const XrActionSuggestedBinding b{action, 1};
        XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        rt::StringToPath(instance, profile, &sb.interactionProfile);
        sb.countSuggestedBindings = 1;
        sb.suggestedBindings = &b;
        CHECK(tilt::suggestBindings(instance, &sb, rt::SuggestBindings) == XR_SUCCESS, "suggest");
        eyelayer::onSuggest(&sb);
    }
    XrResult attach(XrActionSet s) {
        const XrSessionActionSetsAttachInfo i{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO, nullptr, 1, &s};
        return tilt::attachActionSets(session, &i, attachWithEyes);
    }
    XrResult attach() { return attach(set); }
    XrResult sync(XrActionSet s) {
        const XrActiveActionSet active{s, XR_NULL_PATH};
        const XrActionsSyncInfo i{XR_TYPE_ACTIONS_SYNC_INFO, nullptr, 1, &active};
        return tilt::syncActions(session, &i, syncWithEyes);
    }
    XrResult sync() { return sync(set); }
    void endFrame() {
        GazeRings r;
        if (eyelayer::onEndFrame(session, 1, rt::LocateViews, now += 12, cfg.statsIntervalSec, r)) rings = r, ringCalls++;
    }
    void frames(int n) {
        for (int i = 0; i < n; i++) {
            CHECK(sync() == XR_SUCCESS, "sync");
            endFrame();
        }
    }
    void set_(bool tracking) {
        cfg.eye.tracking = tracking;
        configure();
    }
    void endSession() {
        eyelayer::onDestroySession(session);
        tilt::onDestroySession();
        rt::attached.erase(rt::h(session));
        rt::sessionSets.erase(rt::h(session));
    }
    void stop() {
        endSession();
        tilt::shutdown();
        eyelayer::shutdown();
        CHECK(rt::spaces == 0 && !g_statusThere, "%d spaces left, status %d", rt::spaces, g_statusThere);
        endFrame();  // the next run's first frame lets go of this one's rings
        CHECK(!rings.on, "rings left over from the last run");
        ringCalls = 0;
    }
};

using Names = std::set<std::string>;
static const Names kApp = {"app"}, kAppEye = {"app", "bitxr_eye_gaze"}, kAll = {"app", "bitxr", "bitxr_eye_gaze"};

static XrQuaternionf yaw(float deg) {  // + = left
    const float a = deg * 3.14159265f / 360;
    return {0, std::sin(a), 0, std::cos(a)};
}

static void usualRun() {
    rt::reset();
    App a;
    a.start();
    CHECK(rt::creates == 1 && rt::gazeCreates == 1 && !g_statusThere, "one create; nothing to say yet");
    a.endFrame();
    CHECK(g_status.status == Status::kWaitingAttach && !a.rings.on, "before the attach");
    CHECK(a.attach() == XR_SUCCESS && rt::attaches == 1 && rt::suggested == 1, "attach");
    a.frames(1);
    CHECK(rt::synced == kAppEye && a.rings.on && g_status.status == Status::kFollowing, "follows the gaze");
    a.frames(99);
    CHECK(a.ringCalls == 1 && g_status.validPct >= 98, "a still gaze: %d ring calls, %u%% valid", a.ringCalls, g_status.validPct);
    rt::gaze = yaw(-20);  // to the right
    a.frames(1);
    CHECK(a.ringCalls == 2 && std::abs(a.rings.center[0][0] - std::tan(20 * 3.14159265f / 180)) < 1e-4f, "20 degrees right: %g", a.rings.center[0][0]);
    // The offsets: + is right and up.
    a.cfg.eye.offsetY = 5, a.cfg.eye.offsetX = 2, a.cfg.eye.inner = 12;
    a.configure();
    a.frames(1);
    CHECK(a.ringCalls == 3 && a.rings.center[1][1] > 0.08f && a.rings.center[1][0] > 0.4f && a.rings.inner == 12 && a.rings.outer < 0,
          "offsets and radii count at once");
    // A gaze must be valid and tracked. A lost one is held, then let go once.
    for (const XrSpaceLocationFlags f : {XR_SPACE_LOCATION_ORIENTATION_VALID_BIT, XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT}) {
        a.ringCalls = 0;
        rt::flags = f;
        a.frames(30);
        CHECK(a.ringCalls == 0 && a.rings.on && g_status.status == Status::kFollowing, "a blink");
        a.frames(10);
        CHECK(a.ringCalls == 1 && !a.rings.on && g_status.status == Status::kNoGaze, "lost (flags %d)", (int)f);
        rt::flags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
        a.frames(1);
        CHECK(a.rings.on, "back");
    }
    // Behind the head is no gaze.
    rt::gaze = yaw(170);
    a.frames(40);
    CHECK(!a.rings.on, "a gaze behind the head");
    rt::gaze = yaw(0);
    // Nothing foveated: the gaze isn't read. Any one of the three brings it back.
    for (bool Config::*one : {&Config::vrs, &Config::ssaoFoveate, &Config::xFoveate}) {
        a.cfg.vrs = a.cfg.ssaoFoveate = a.cfg.xFoveate = false;
        a.configure();
        const int locates = rt::locates;
        a.frames(100);
        CHECK(!a.rings.on && g_status.status == Status::kNoFoveation && rt::locates == locates && rt::synced == kApp,
              "nothing foveated, but the gaze is read");
        a.cfg.*one = true;
        a.configure();
        a.frames(1);
        CHECK(a.rings.on && rt::synced == kAppEye && g_status.status == Status::kFollowing, "foveated again");
    }
    a.cfg.vrs = true;
    a.configure();
    // The app attaches twice, its mistake: it gets its error, and the gaze goes on.
    CHECK(a.attach() == XR_ERROR_ACTIONSETS_ALREADY_ATTACHED, "second attach");
    a.frames(1);
    CHECK(rt::synced == kAppEye && a.rings.on && g_status.status == Status::kFollowing, "second attach must change nothing");
    // A new session in the same instance: the rings start fixed, then follow again.
    a.endSession();
    CHECK(rt::spaces == 0, "%d spaces left after the session", rt::spaces);
    a.session = (XrSession)(uintptr_t)12;
    eyelayer::onSession(a.session, 1);
    a.endFrame();
    CHECK(!a.rings.on, "a new session starts with the fixed rings");
    CHECK(a.attach() == XR_SUCCESS, "second session's attach");
    a.frames(1);
    CHECK(rt::synced == kAppEye && a.rings.on, "second session");
    a.stop();
}

static void offAtStart() {
    rt::reset();
    App a;
    a.cfg.eye.tracking = false;
    a.cfg.statsIntervalSec = 1;
    a.start();
    CHECK(a.attach() == XR_SUCCESS, "attach");
    a.frames(500);
    CHECK(rt::creates == 1 && !rt::gazeCreates && rt::attaches == 1 && rt::syncs == 500 && rt::synced == kApp && !rt::spaces && !rt::locates &&
              !rt::viewLocates && !a.ringCalls && !logged("gaze") && !logged("stats"),
          "off at start must be as if it weren't there");
    CHECK(g_status.status == Status::kOffAtStart, "status");
    a.set_(true);
    CHECK(eyelayer::takeMessage() == "Eye tracking: On from DCS's next start" && eyelayer::takeMessage().empty(), "said once");
    a.frames(10);
    CHECK(rt::synced == kApp && !a.ringCalls, "it can't come on in flight");
    a.set_(false);
    CHECK(eyelayer::takeMessage().empty(), "off: nothing to add");
    a.stop();
    a.set_(true);
    a.start();
    a.attach();
    a.frames(1);
    CHECK(a.rings.on, "on at the next start");
    a.stop();
}

// Set up at the start, but switched off or without rings to move until later.
static void onLater() {
    rt::reset();
    App a;
    a.cfg.vrs = a.cfg.ssaoFoveate = a.cfg.xFoveate = false;
    a.start();
    CHECK(g_statusThere && g_status.status == Status::kNoFoveation, "nothing foveated at the start: status");
    CHECK(a.attach() == XR_SUCCESS && rt::attaches == 1, "attach with nothing foveated");
    a.frames(500);
    CHECK(!rt::locates && rt::synced == kApp && !a.ringCalls && !logged("hasn't"), "nothing foveated: the gaze is read");
    a.cfg.vrs = true;
    a.configure();
    a.endFrame();
    CHECK(g_status.status != Status::kNotSyncing, "foveated later: no false alarm before the next sync");
    a.frames(1);
    CHECK(a.rings.on && rt::synced == kAppEye && g_status.status == Status::kFollowing, "foveated later: follows");
    a.stop();

    rt::reset();
    a.start();
    a.set_(false);
    CHECK(g_statusThere && g_status.status == Status::kOff, "off before the first frame: the app must be told");
    CHECK(a.attach() == XR_SUCCESS, "attach while off");
    a.frames(50);
    CHECK(!rt::locates && rt::synced == kApp, "off before the attach: the gaze is read");
    a.set_(true);
    a.frames(1);
    CHECK(a.rings.on && g_status.status == Status::kFollowing && eyelayer::takeMessage().empty(), "on after the attach: follows");
    const int calls = a.ringCalls;
    for (int i = 0; i < 50; i++) a.configure(), a.frames(1);
    CHECK(a.ringCalls == calls, "the same settings again move the rings");
    a.stop();
}

static void offInFlight() {
    rt::reset();
    App a;
    a.start();
    a.attach();
    a.frames(10);
    a.set_(false);
    const int locates = rt::locates, views = rt::viewLocates, calls = a.ringCalls;
    a.frames(500);
    CHECK(rt::locates == locates && rt::viewLocates == views && rt::synced == kApp, "the gaze is read while off");
    CHECK(a.ringCalls == calls + 1 && !a.rings.on && g_status.status == Status::kOff, "off: the fixed rings, once");
    rt::flags = 0;
    a.set_(true);
    a.frames(1);
    CHECK(!a.rings.on && g_status.status == Status::kNoGaze, "on again without a gaze: %s", eye::describe(g_status.status));
    rt::flags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    a.frames(400);
    CHECK(a.rings.on && rt::synced == kAppEye && !logged("hasn't synced") && eyelayer::takeMessage().empty(), "on again");
    a.stop();
}

static void withoutTheExtension() {
    rt::reset();
    rt::hasExtension = false;
    App a;
    a.start();
    CHECK(rt::creates == 2 && g_status.status == Status::kNoExtension && logged("no instance with eye gaze (-9)"), "%d creates", rt::creates);
    a.attach();
    a.frames(10);
    CHECK(rt::attaches == 1 && rt::synced == kApp && !rt::locates && !a.ringCalls, "no extension: every call as the app made it");
    a.set_(false), a.set_(true);
    CHECK(eyelayer::takeMessage() == "Eye tracking: Not available", "no extension: said when switched on");
    a.stop();
    // The app asks for the extension itself: nothing to add. Its error is its own.
    const char* own[] = {XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME};
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    ci.enabledExtensionCount = 1;
    ci.enabledExtensionNames = own;
    rt::creates = 0;
    CHECK(eyelayer::createInstance(rt::Create, &ci, nullptr, &a.instance, true) == XR_ERROR_EXTENSION_NOT_PRESENT && rt::creates == 1,
          "the app's own extension");
}

static void attachRefused() {
    // The gaze's set: the app's own attach goes through, and it stays off.
    rt::reset();
    App a;
    a.start();
    rt::refuseAttach = "bitxr_eye_gaze";
    CHECK(a.attach() == XR_SUCCESS && rt::attaches == 2, "refused: the app's own attach");
    a.frames(10);
    CHECK(rt::synced == kApp && rt::syncs == 10 && !a.rings.on && g_status.status == Status::kFailed, "refused: sync untouched");
    a.stop();
    // The app's own first attach is wrong: it gets its error, and its next one takes the gaze along.
    rt::reset();
    a.start();
    CHECK(a.attach(kNotASet) == XR_ERROR_HANDLE_INVALID, "the app's own error");
    CHECK(a.attach() == XR_SUCCESS, "the app's second try");
    a.frames(1);
    CHECK(rt::synced == kAppEye && a.rings.on, "eye tracking after the app's failed first attach");
    a.stop();
    // A space is refused: no gaze, nothing left over.
    rt::reset();
    rt::refuseSpaces = true;
    a.start();
    CHECK(a.attach() == XR_SUCCESS && rt::spaces == 0, "space refused");
    a.frames(10);
    CHECK(rt::synced == kApp && g_status.status == Status::kFailed, "space refused: failed");
    a.stop();
}

static void syncRefused() {
    // The gaze's set: the app's sync goes through, from then on without it.
    rt::reset();
    App a;
    a.start();
    a.attach();
    a.frames(10);
    rt::refuseSync = "bitxr_eye_gaze";
    rt::syncs = 0;
    a.frames(40);
    CHECK(rt::syncs == 41 && rt::synced == kApp && !a.rings.on && g_status.status == Status::kFailed, "sync refused: %d calls", rt::syncs);
    a.stop();
    // The app's own sync is wrong for a while: its error, one call each, and the gaze comes back after it.
    rt::reset();
    a.start();
    a.attach();
    a.frames(10);
    rt::syncs = 0;
    for (int i = 0; i < 100; i++) CHECK(a.sync(kNotASet) == XR_ERROR_ACTIONSET_NOT_ATTACHED, "the app's own error");
    CHECK(rt::syncs == 103, "a failing sync costs %d calls in 100 frames", rt::syncs);
    a.frames(2);
    CHECK(rt::synced == kAppEye && a.rings.on, "back after the app's failed syncs");
    // Failing every other time, it still takes the gaze along when it works.
    for (int i = 0; i < 20; i++) {
        a.sync(kNotASet);
        rt::synced.clear();
        CHECK(a.sync() == XR_SUCCESS && rt::synced == kAppEye, "every other sync fails: no gaze in the others");
    }
    // A lost session isn't tried twice, and isn't the gaze's fault.
    rt::syncAlways = XR_ERROR_SESSION_LOST;
    rt::syncs = 0;
    CHECK(a.sync() == XR_ERROR_SESSION_LOST && rt::syncs == 1, "session lost: %d calls", rt::syncs);
    rt::syncAlways = XR_SESSION_NOT_FOCUSED;
    CHECK(a.sync() == XR_SESSION_NOT_FOCUSED && rt::syncs == 2, "not focused is no failure");
    rt::syncAlways = XR_SUCCESS;
    // Another session's sync isn't ours to change.
    a.session = (XrSession)(uintptr_t)99;
    CHECK(a.sync() == XR_ERROR_ACTIONSET_NOT_ATTACHED && rt::syncs == 3, "another session");
    a.session = (XrSession)(uintptr_t)11;
    a.stop();
}

static void appCallsMissing() {
    rt::reset();
    App a;
    a.start();
    for (int i = 0; i < 1000; i++) a.endFrame();
    CHECK(logged("hasn't attached") == 1 && rt::attaches == 0, "no attach: said once, and none by the layer");
    a.session = (XrSession)(uintptr_t)99;
    CHECK(a.attach() == XR_SUCCESS && rt::sessionSets[99].size() == 1, "another session's attach isn't ours to change");
    a.session = (XrSession)(uintptr_t)11;
    a.attach();
    for (int i = 0; i < 1000; i++) a.endFrame();
    CHECK(logged("hasn't synced") == 1 && rt::syncs == 0 && g_status.status == Status::kNotSyncing, "no sync: said once, and none by the layer");
    a.stop();
}

static void eyeRotations() {
    rt::reset();
    App a;
    a.start();
    a.attach();
    rt::viewsFail = true;
    a.frames(301);
    CHECK(rt::viewLocates == 11, "failing xrLocateViews: asked %d times in 301 frames", rt::viewLocates);
    CHECK(a.rings.center[0][0] == 0, "straight ahead");
    rt::viewsFail = false;
    rt::eyes[0] = yaw(10), rt::eyes[1] = yaw(-10);  // displays canted outward
    a.frames(30);
    rt::viewLocates = 0;
    rt::gaze = yaw(-2);
    a.frames(2);
    CHECK(a.rings.center[0][0] > 0.17f && a.rings.center[1][0] < -0.1f, "canted displays: %g %g", a.rings.center[0][0], a.rings.center[1][0]);
    a.frames(600);
    CHECK(rt::viewLocates == 2, "asked %d times in 600 frames", rt::viewLocates);
    a.stop();
}

static void appsOwnGazeBinding() {
    rt::reset();
    App a;
    a.start();
    a.suggest("/interaction_profiles/ext/eye_gaze_interaction");
    CHECK(a.attach() == XR_SUCCESS && rt::suggested == 2, "the app's eye gaze binding was dropped (%d suggested)", rt::suggested);
    a.stop();
}

// Controller tilt adds a set of its own around ours.
static void withTilt() {
    App a;
    a.cfg.tilt.on[0] = a.cfg.tilt.on[1] = true;
    rt::reset();
    a.start();
    CHECK(a.attach() == XR_SUCCESS && rt::attaches == 1, "both: one attach");
    a.frames(5);
    CHECK(rt::synced == kAll && rt::syncs == 5 && a.rings.on, "both: one sync a frame");
    a.set_(false);
    a.frames(1);
    CHECK(rt::synced == (Names{"app", "bitxr"}), "eye tracking off: tilt stays");
    a.set_(true);
    a.stop();
    // The runtime refuses one of them: the other still works.
    rt::reset();
    a.start();
    rt::refuseAttach = "bitxr";
    CHECK(a.attach() == XR_SUCCESS, "tilt refused");
    a.frames(1);
    CHECK(rt::synced == kAppEye && a.rings.on, "tilt refused: eye tracking works");
    a.stop();
    rt::reset();
    a.start();
    rt::refuseAttach = "bitxr_eye_gaze";
    CHECK(a.attach() == XR_SUCCESS, "eye tracking refused");
    a.frames(1);
    CHECK(rt::synced == (Names{"app", "bitxr"}) && !a.rings.on, "eye tracking refused: tilt works");
    a.stop();
}

void openxrTests() {
    usualRun();
    offAtStart();
    onLater();
    offInFlight();
    withoutTheExtension();
    attachRefused();
    syncRefused();
    appCallsMissing();
    eyeRotations();
    appsOwnGazeBinding();
    withTilt();
}
