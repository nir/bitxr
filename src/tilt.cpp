#include "tilt.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "log.h"
#include "tilt_buttons.h"
#include "tilt_math.h"

namespace bitxr::tilt {
namespace {

struct {
    PFN_xrPathToString PathToString = nullptr;
    PFN_xrStringToPath StringToPath = nullptr;
    PFN_xrLocateSpace LocateSpace = nullptr;
    PFN_xrCreateReferenceSpace CreateReferenceSpace = nullptr;
    PFN_xrDestroySpace DestroySpace = nullptr;
    PFN_xrGetActionStateBoolean GetActionStateBoolean = nullptr;
    PFN_xrGetActionStateFloat GetActionStateFloat = nullptr;
    PFN_xrGetActionStateVector2f GetActionStateVector2f = nullptr;
    PFN_xrCreateActionSet CreateActionSet = nullptr;
    PFN_xrCreateAction CreateAction = nullptr;
    PFN_xrDestroyActionSet DestroyActionSet = nullptr;
} fn;

enum Axis { kX = 1, kY = 2, kBoth = 3 };
enum Pose { kNone, kAim, kGrip };  // the better one is higher

struct Action {
    int axis[2] = {};       // by hand: which thumbstick axis it reads, 0 = none
    Pose pose[2] = {};      // by hand: which pose
    bool perHand = false;   // it can be asked for one hand
};

struct Space {
    XrAction action;
    int hand;  // -1: not known from the subaction path
    XrQuaternionf offset;  // the app's poseInActionSpace
};

struct Tilt {
    bool known = false, moved = false;
    float x = 0, y = 0;  // as a thumbstick: right and forward are +, -1 to 1
};

std::mutex g_mutex;
std::atomic<bool> g_on{false};
bool g_ready = false;
XrInstance g_instance = XR_NULL_HANDLE;
XrPath g_handPath[2] = {};
Settings g_set;
std::unordered_map<XrAction, Action> g_actions;
std::unordered_map<XrSpace, Space> g_spaces;
XrSpace g_local = XR_NULL_HANDLE;  // level; which way it faces doesn't matter
std::atomic<XrTime> g_time{0};
Tilt g_tilt[2];
Damper g_damper[2];
Lean g_center[2];  // from the settings, or a touch of the freeze button since

// The freeze button: BitXR's own actions.
XrActionSet g_restSet = XR_NULL_HANDLE;
XrAction g_rest = XR_NULL_HANDLE;
XrAction g_restPress = XR_NULL_HANDLE;  // the press of a button whose touch it is
const Button* g_button[2] = {&kButtons[0], &kButtons[0]};  // by hand, the one these are for; stays while the app runs
bool g_restBound = false;  // the runtime took its bindings
std::atomic<XrSession> g_restSession{XR_NULL_HANDLE};  // the set is attached to this one
bool g_touched[2] = {true, true};  // at the last look; at first as if touched, so a resting finger does nothing
XrTime g_touchedAt[2] = {};  // when that touch began; 0 = it can't count
constexpr XrTime kShortTouch = 300'000'000;  // ns; a longer one is a finger at rest
bool g_frozen[2] = {};       // held at the centre
XrTime g_moveAt[2] = {};     // since when it moves gently to the centre, or back to the hand; 0 = it doesn't
XrVector2f g_from[2] = {};
bool g_recentre[2] = {};     // the next pose is the new centre
Message g_message[2];
std::atomic<bool> g_haveMessage[2] = {};
bool g_tellsFlights = false;  // onNewFlight() is called in this game
int g_state[2] = {-1, -1};  // for the log: 0 no pose, 1 no tracking, 2 reading its aim pose, 3 its grip pose, 4 its real thumbstick
uint64_t g_nextLog = 0;

int handOf(const std::string& path) {
    return path.rfind("/user/hand/left", 0) == 0 ? 0 : path.rfind("/user/hand/right", 0) == 0 ? 1 : -1;
}

// Which hand's thumbstick the app asks for; -1: none, or both at once.
int sourceOf(const XrActionStateGetInfo* info, int& axis) {  // g_mutex held
    auto it = g_actions.find(info->action);
    if (it == g_actions.end()) return -1;
    const Action& a = it->second;
    int hand = -1;
    for (int h = 0; h < 2; h++) {
        if (!a.axis[h] || (info->subactionPath != XR_NULL_PATH && info->subactionPath != g_handPath[h])) continue;
        if (hand >= 0) return -1;
        hand = h;
    }
    if (hand >= 0) axis = a.axis[hand];
    return hand;
}

// From here the position moves gently instead of jumping.
void startMove(int hand) {  // g_mutex held
    g_moveAt[hand] = g_time;
    g_from[hand] = {g_tilt[hand].x, g_tilt[hand].y};
}

// Without a touch: the controller was switched off, or to its thumbstick or back.
void unfreeze(int hand) {  // g_mutex held
    if (g_frozen[hand] && g_tilt[hand].known) startMove(hand);
    g_frozen[hand] = false;
    g_recentre[hand] = false;
    g_touched[hand] = true;
    g_touchedAt[hand] = 0;
}

// As after a touch, but at once: DCS gets the centre until the first touch lets go. Only with a
// freeze button the runtime took, or nothing could.
void startFrozen(const char* when, bool say) {  // g_mutex held
    if (!g_on || g_restSession == XR_NULL_HANDLE) return;
    for (int h = 0; h < 2; h++) {
        if (!g_set.on[h] || g_set.useStick[h]) continue;
        g_frozen[h] = true;
        g_recentre[h] = false;
        g_moveAt[h] = 0;
        g_touched[h] = true;
        g_touchedAt[h] = 0;
        g_damper[h].reset();
        g_tilt[h].known = true;  // the centre, tracked or not
        logf("tilt: %s stick starts frozen: %s", h ? "right" : "left", when);
        if (say) {
            g_message[h] = {std::string(h ? "Right" : "Left") + " stick frozen. Tap to unfreeze", 5000};
            g_haveMessage[h] = true;
        }
    }
}

// On the way to a position, which may be moving itself. It starts and ends gently.
XrVector2f easeFrom(int hand, const XrVector2f& to, XrTime now) {  // g_mutex held
    if (!g_moveAt[hand]) return to;
    const float t = g_set.freezeMs > 0 ? float(now - g_moveAt[hand]) / 1e6f / g_set.freezeMs : 1.0f;
    if (t >= 1) {
        g_moveAt[hand] = 0;
        return to;
    }
    const float k = t * t * (3 - 2 * t);
    return {g_from[hand].x + (to.x - g_from[hand].x) * k, g_from[hand].y + (to.y - g_from[hand].y) * k};
}

// A short touch of the freeze button freezes the stick at its centre. The next one lets go,
// and the way the controller is held then is its centre. It counts when the finger
// lifts, and not if the button was pressed as well.
void checkFreezeButton(XrSession session, int hand) {  // g_mutex held
    if (g_restSession != session) return;
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO, nullptr, g_rest, g_handPath[hand]};
    XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
    if (XR_FAILED(fn.GetActionStateBoolean(session, &gi, &st)) || !st.isActive) {
        // As in the headset's own menu: that is no lift of the finger, and no touch begins with its end.
        g_touched[hand] = true;
        g_touchedAt[hand] = 0;
        return;
    }
    const bool touched = st.currentState, was = g_touched[hand];
    const XrTime now = g_time;
    g_touched[hand] = touched;
    if (touched && !was) g_touchedAt[hand] = now;
    if (touched && g_restPress != XR_NULL_HANDLE) {
        gi.action = g_restPress;
        XrActionStateBoolean press{XR_TYPE_ACTION_STATE_BOOLEAN};
        if (XR_SUCCEEDED(fn.GetActionStateBoolean(session, &gi, &press)) && press.isActive && press.currentState)
            g_touchedAt[hand] = 0;
    }
    if (touched || !was) return;
    const XrTime since = g_touchedAt[hand];
    g_touchedAt[hand] = 0;
    if (!since || now - since > kShortTouch || !g_tilt[hand].known) return;
    g_frozen[hand] = !g_frozen[hand];
    if (g_frozen[hand]) startMove(hand);
    else g_recentre[hand] = true;  // on its way to the centre still, it goes on from there
    g_message[hand] = {std::string(hand ? "Right" : "Left") + " stick " + (g_frozen[hand] ? "frozen" : "unfreezing and centering"), 2000};
    g_haveMessage[hand] = true;
    logf("tilt: %s for %.0f ms. %s", g_button[hand]->id, float(now - since) / 1e6f, g_message[hand].text.c_str());
}

// The hand's real thumbstick, from the app's own actions for it.
bool realStick(XrSession session, int hand, XrVector2f& v) {  // g_mutex held
    int have = 0;
    for (auto& [action, a] : g_actions) {
        const int axis = a.axis[hand];
        if (!axis || (have & axis) == axis || (!a.perHand && a.axis[1 - hand])) continue;
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO, nullptr, action, a.perHand ? g_handPath[hand] : XR_NULL_PATH};
        if (axis == kBoth) {
            XrActionStateVector2f st{XR_TYPE_ACTION_STATE_VECTOR2F};
            if (XR_FAILED(fn.GetActionStateVector2f(session, &gi, &st)) || !st.isActive) continue;
            v = st.currentState;
        } else {
            XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
            if (XR_FAILED(fn.GetActionStateFloat(session, &gi, &st)) || !st.isActive) continue;
            (axis == kX ? v.x : v.y) = st.currentState;
        }
        have |= axis;
    }
    return have != 0;
}

void noteState(int hand, int state) {  // g_mutex held
    if (g_state[hand] == state) return;
    g_state[hand] = state;
    logf("tilt: %s controller: %s", hand ? "right" : "left",
         state == 4 ? "its real thumbstick, steadied, goes to the app" :
         state == 3 ? "its tilt goes to the app as the thumbstick (grip pose)" :
         state == 2 ? "its tilt goes to the app as the thumbstick (aim pose)" :
         state == 1 ? "not tracked, the app gets the real thumbstick" :
                      "the app has no pose for it, it gets the real thumbstick");
}

}  // namespace

void init(XrInstance instance, PFN_xrGetInstanceProcAddr next) {
    std::lock_guard lock(g_mutex);
    g_instance = instance;
    bool ok = true;
#define BITXR_TILT_NEXT(f)                                                                               \
    ok &= XR_SUCCEEDED(next(instance, "xr" #f, reinterpret_cast<PFN_xrVoidFunction*>(&fn.f))) && fn.f;
    BITXR_TILT_NEXT(PathToString)
    BITXR_TILT_NEXT(StringToPath)
    BITXR_TILT_NEXT(LocateSpace)
    BITXR_TILT_NEXT(CreateReferenceSpace)
    BITXR_TILT_NEXT(DestroySpace)
    BITXR_TILT_NEXT(GetActionStateBoolean)
    BITXR_TILT_NEXT(GetActionStateFloat)
    BITXR_TILT_NEXT(GetActionStateVector2f)
    BITXR_TILT_NEXT(CreateActionSet)
    BITXR_TILT_NEXT(CreateAction)
    BITXR_TILT_NEXT(DestroyActionSet)
#undef BITXR_TILT_NEXT
    ok = ok && XR_SUCCEEDED(fn.StringToPath(instance, "/user/hand/left", &g_handPath[0])) &&
         XR_SUCCEEDED(fn.StringToPath(instance, "/user/hand/right", &g_handPath[1]));
    g_ready = ok;
    if (!ok) logf("tilt: the runtime lacks a function; unavailable");
}

void shutdown() {
    std::lock_guard lock(g_mutex);
    g_on = false;
    g_ready = false;
    g_actions.clear();
    g_spaces.clear();
    g_local = XR_NULL_HANDLE;
    g_restSet = XR_NULL_HANDLE;  // they go with the instance
    g_rest = g_restPress = XR_NULL_HANDLE;
    g_restBound = false;
    g_restSession = XR_NULL_HANDLE;
    for (int h = 0; h < 2; h++) unfreeze(h);
}

void configure(const Settings& s, bool tellsFlights) {
    std::lock_guard lock(g_mutex);
    g_tellsFlights = tellsFlights;
    const Settings& o = g_set;
    bool changed = s.rangeDeg != o.rangeDeg || s.dampeningMs != o.dampeningMs || s.freezeMs != o.freezeMs || s.deadZonePct != o.deadZonePct;
    for (int h = 0; h < 2; h++)
        changed |= s.on[h] != o.on[h] || s.useStick[h] != o.useStick[h] || s.freezeButton[h] != o.freezeButton[h] || s.centerForwardDeg[h] != o.centerForwardDeg[h] || s.centerRightDeg[h] != o.centerRightDeg[h];
    if (changed)
        logf("tilt: left %s, centre %.0f forward and %.0f to the right; right %s, centre %.0f and %.0f; full at %.0f degrees from it; dampening %.0f ms; dead zone %.0f%%; freeze buttons %s and %s, centred in %.0f ms",
             s.on[0] ? s.useStick[0] ? "on, thumbstick" : "on" : "off", s.centerForwardDeg[0], s.centerRightDeg[0], s.on[1] ? s.useStick[1] ? "on, thumbstick" : "on" : "off",
             s.centerForwardDeg[1], s.centerRightDeg[1], s.rangeDeg, s.dampeningMs,
             s.deadZonePct, s.freezeButton[0].c_str(), s.freezeButton[1].c_str(), s.freezeMs);
    for (int h = 0; h < 2; h++)  // a centre set by a touch stays until the settings bring another
        if (s.centerForwardDeg[h] != o.centerForwardDeg[h] || s.centerRightDeg[h] != o.centerRightDeg[h])
            g_center[h] = {s.centerRightDeg[h], s.centerForwardDeg[h]};
    bool switched[2];
    for (int h = 0; h < 2; h++) switched[h] = s.useStick[h] != o.useStick[h];
    g_set = s;
    for (int h = 0; h < 2; h++)
        if (switched[h]) g_damper[h].reset();
    for (int h = 0; h < 2; h++)
        if (!s.on[h]) g_tilt[h] = {}, g_state[h] = -1, g_damper[h].reset();
    for (int h = 0; h < 2; h++)
        if (!s.on[h] || switched[h]) unfreeze(h);
    g_on = g_ready && (s.on[0] || s.on[1]);
}

void onCreateAction(const XrActionCreateInfo* info, XrAction action) {
    std::lock_guard lock(g_mutex);
    Action a;
    a.perHand = info->countSubactionPaths > 0;
    g_actions[action] = a;  // a handle may be used again
}

void onDestroyAction(XrAction action) {
    std::lock_guard lock(g_mutex);
    g_actions.erase(action);
}

void onSuggestBindings(const XrInteractionProfileSuggestedBinding* s) {
    std::lock_guard lock(g_mutex);
    if (!g_ready) return;
    for (uint32_t i = 0; i < s->countSuggestedBindings; i++) {
        char path[XR_MAX_PATH_LENGTH] = "";
        uint32_t n = 0;
        if (XR_FAILED(fn.PathToString(g_instance, s->suggestedBindings[i].binding, sizeof(path), &n, path))) continue;
        const std::string p = path;
        const int hand = handOf(p);
        auto it = g_actions.find(s->suggestedBindings[i].action);
        const size_t at = p.find("/input/");
        if (hand < 0 || it == g_actions.end() || at == std::string::npos) continue;
        const std::string in = p.substr(at + 7);
        Action& a = it->second;
        if (in == "thumbstick") a.axis[hand] = kBoth;
        else if (in == "thumbstick/x") a.axis[hand] = kX;
        else if (in == "thumbstick/y") a.axis[hand] = kY;
        else if (in == "grip/pose" || in == "grip") a.pose[hand] = kGrip;
        else if (in == "aim/pose" || in == "aim") a.pose[hand] = std::max(a.pose[hand], kAim);
    }
}

void onCreateActionSpace(XrSession, const XrActionSpaceCreateInfo* info, XrSpace space) {
    std::lock_guard lock(g_mutex);
    const int hand = info->subactionPath == XR_NULL_PATH      ? -1
                     : info->subactionPath == g_handPath[0]   ? 0
                     : info->subactionPath == g_handPath[1]   ? 1
                                                              : -1;
    g_spaces[space] = {info->action, hand, info->poseInActionSpace.orientation};
}

void onDestroySpace(XrSpace space) {
    std::lock_guard lock(g_mutex);
    g_spaces.erase(space);
}

void onDestroySession() {
    std::lock_guard lock(g_mutex);
    if (g_local != XR_NULL_HANDLE) fn.DestroySpace(g_local);
    g_local = XR_NULL_HANDLE;
    g_spaces.clear();
    g_time = 0;
    g_restSession = XR_NULL_HANDLE;
    for (int h = 0; h < 2; h++) g_tilt[h] = {}, g_state[h] = -1, g_damper[h].reset(), unfreeze(h), g_moveAt[h] = 0;
}

XrResult suggestBindings(XrInstance instance, const XrInteractionProfileSuggestedBinding* s,
                         PFN_xrSuggestInteractionProfileBindings next) {
    std::vector<XrActionSuggestedBinding> list;
    {
        std::lock_guard lock(g_mutex);
        XrPath touch = XR_NULL_PATH;
        if (g_ready && (g_set.on[0] || g_set.on[1]) && XR_SUCCEEDED(fn.StringToPath(instance, kTouchProfile, &touch)) &&
            s->interactionProfile == touch) {
            if (g_restSet == XR_NULL_HANDLE) {
                for (int h = 0; h < 2; h++) g_button[h] = &buttonOf(h, g_set.freezeButton[h]);
                XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
                strcpy_s(si.actionSetName, "bitxr");
                strcpy_s(si.localizedActionSetName, "BitXR");
                auto create = [&](const char* name, const char* shown, XrAction& out) {
                    XrActionCreateInfo ai{XR_TYPE_ACTION_CREATE_INFO};
                    ai.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
                    strcpy_s(ai.actionName, name);
                    strcpy_s(ai.localizedActionName, shown);
                    ai.countSubactionPaths = 2;
                    ai.subactionPaths = g_handPath;
                    return XR_SUCCEEDED(fn.CreateAction(g_restSet, &ai, &out));
                };
                if (XR_FAILED(fn.CreateActionSet(instance, &si, &g_restSet))) {
                    g_restSet = XR_NULL_HANDLE;
                } else if (!create("freeze", "Freeze the controller's tilt", g_rest) ||
                           ((g_button[0]->press || g_button[1]->press) && !create("freeze_press", "Not a freeze: the button is pressed", g_restPress))) {
                    fn.DestroyActionSet(g_restSet);
                    g_restSet = XR_NULL_HANDLE;
                    g_rest = g_restPress = XR_NULL_HANDLE;
                }
            }
            if (g_restSet != XR_NULL_HANDLE) {
                list.assign(s->suggestedBindings, s->suggestedBindings + s->countSuggestedBindings);
                auto add = [&](XrAction action, int hand, const char* input) {
                    XrPath p = XR_NULL_PATH;
                    if (input && XR_SUCCEEDED(fn.StringToPath(instance, inputPath(hand, input).c_str(), &p))) list.push_back({action, p});
                };
                for (int h = 0; h < 2; h++)  // both, as the other may be switched on later
                    add(g_rest, h, g_button[h]->input), add(g_restPress, h, g_button[h]->press);
            }
        }
    }
    if (!list.empty()) {
        XrInteractionProfileSuggestedBinding with = *s;
        with.countSuggestedBindings = (uint32_t)list.size();
        with.suggestedBindings = list.data();
        const XrResult res = next(instance, &with);
        std::lock_guard lock(g_mutex);
        g_restBound = XR_SUCCEEDED(res);
        logf("tilt: the freeze button (left %s, right %s) %s", g_button[0]->id, g_button[1]->id,
             g_restBound ? "is asked for with the app's buttons" : "was refused by the runtime");
        if (g_restBound) return res;
    }
    return next(instance, s);
}

XrResult attachActionSets(XrSession session, const XrSessionActionSetsAttachInfo* info, PFN_xrAttachSessionActionSets next) {
    std::vector<XrActionSet> sets;
    {
        std::lock_guard lock(g_mutex);
        if (g_restBound) {
            sets.assign(info->actionSets, info->actionSets + info->countActionSets);
            sets.push_back(g_restSet);
        }
    }
    if (!sets.empty()) {
        XrSessionActionSetsAttachInfo with = *info;
        with.countActionSets = (uint32_t)sets.size();
        with.actionSets = sets.data();
        const XrResult res = next(session, &with);
        if (XR_SUCCEEDED(res)) {
            std::lock_guard lock(g_mutex);
            g_restSession = session;
            startFrozen("the game starts", !g_tellsFlights);
            return res;
        }
        logf("tilt: the runtime wouldn't attach the freeze button (%d)", (int)res);
    }
    return next(session, info);
}

XrResult syncActions(XrSession session, const XrActionsSyncInfo* info, PFN_xrSyncActions next) {
    if (g_restSession.load(std::memory_order_relaxed) != session || session == XR_NULL_HANDLE) return next(session, info);
    std::vector<XrActiveActionSet> sets(info->activeActionSets, info->activeActionSets + info->countActiveActionSets);
    sets.push_back({g_restSet, XR_NULL_PATH});
    XrActionsSyncInfo with = *info;
    with.countActiveActionSets = (uint32_t)sets.size();
    with.activeActionSets = sets.data();
    return next(session, &with);
}

bool rightFlies() {
    std::lock_guard lock(g_mutex);
    return g_on && g_set.on[1] && !g_set.useStick[1] && !g_frozen[1] && g_tilt[1].known;
}

Message takeMessage(int hand) {
    if (!g_haveMessage[hand].load(std::memory_order_relaxed)) return {};
    std::lock_guard lock(g_mutex);
    g_haveMessage[hand] = false;
    return std::move(g_message[hand]);
}

void onNewFlight(bool flying) {
    std::lock_guard lock(g_mutex);
    startFrozen(flying ? "a flight begins" : "the mission ended", flying);
}

void onWaitFrame(XrTime t) { g_time = t; }

void onSync(XrSession session) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_mutex);
    const XrTime time = g_time;
    if (!g_on || !time) return;
    if (g_local == XR_NULL_HANDLE) {
        XrReferenceSpaceCreateInfo ci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        ci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        ci.poseInReferenceSpace.orientation.w = 1;
        if (XR_FAILED(fn.CreateReferenceSpace(session, &ci, &g_local))) {
            g_local = XR_NULL_HANDLE;
            return;
        }
    }
    float angles[2][2] = {};
    for (int h = 0; h < 2; h++) {
        if (!g_set.on[h]) continue;
        if (!g_set.useStick[h]) checkFreezeButton(session, h);  // a real thumbstick centres itself
        if (g_frozen[h] && g_tilt[h].known) {  // to the centre and held there, tracked or not
            Tilt& t = g_tilt[h];
            const XrVector2f v = easeFrom(h, {0, 0}, time);
            t.moved = t.x != v.x || t.y != v.y;
            t.x = v.x, t.y = v.y;
            g_damper[h].reset();  // let go, it starts at the hand
            continue;
        }
        const Tilt was = g_tilt[h];
        auto take = [&](const XrVector2f& v) {
            Tilt& t = g_tilt[h];
            t.known = true;
            t.x = v.x, t.y = v.y;
            t.moved = !was.known || t.x != was.x || t.y != was.y;
        };
        if (g_set.useStick[h]) {
            g_tilt[h] = {};
            XrVector2f v{};
            if (!realStick(session, h, v)) {
                g_damper[h].reset();
                continue;
            }
            take(easeFrom(h, deadZone(g_set, g_damper[h].follow(v, time, g_set.dampeningMs)), time));
            angles[h][0] = v.x, angles[h][1] = v.y;
            noteState(h, 4);
            continue;
        }
        XrSpace from = XR_NULL_HANDLE;
        Pose pose = kNone;
        for (auto& [space, s] : g_spaces) {
            auto a = g_actions.find(s.action);
            if (a == g_actions.end() || a->second.pose[h] <= pose) continue;
            // An action for both hands needs the space's hand to tell which one it is.
            if (s.hand >= 0 ? s.hand != h : a->second.pose[1 - h] != kNone) continue;
            from = space, pose = a->second.pose[h];
        }
        g_tilt[h] = {};
        if (from == XR_NULL_HANDLE) {
            noteState(h, 0);
            g_damper[h].reset();
            continue;
        }
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        if (XR_FAILED(fn.LocateSpace(from, g_local, time, &loc)) ||
            !(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            noteState(h, 1);
            g_damper[h].reset();
            continue;
        }
        const XrQuaternionf& o = g_spaces[from].offset;
        const XrQuaternionf q = mul(loc.pose.orientation, {-o.x, -o.y, -o.z, o.w});
        const Lean l = lean(q, pose == kGrip);
        if (g_recentre[h]) {
            g_recentre[h] = false;
            g_center[h] = l;
            logf("tilt: %s controller's centre is now %.0f forward and %.0f to the right", h ? "right" : "left", l.forward, l.right);
        }
        Settings set = g_set;
        set.centerForwardDeg[h] = g_center[h].forward, set.centerRightDeg[h] = g_center[h].right;
        take(easeFrom(h, deadZone(set, stick(set, g_damper[h].follow(fromCenter(set, h, l), time, set.dampeningMs))), time));
        angles[h][0] = l.right, angles[h][1] = l.forward;
        noteState(h, pose == kGrip ? 3 : 2);
    }
    const uint64_t now = GetTickCount64();  // to find the centre and the range by
    if (now < g_nextLog) return;
    g_nextLog = now + 5000;
    for (int h = 0; h < 2; h++)
        if (g_tilt[h].known && !g_frozen[h])
            logf(g_set.useStick[h] ? "tilt: %s real thumbstick %.2f, %.2f: the app gets %.2f, %.2f"
                                   : "tilt: %s controller %.0f degrees to the right, %.0f forward: thumbstick %.2f, %.2f",
                 h ? "right" : "left", angles[h][0], angles[h][1], g_tilt[h].x, g_tilt[h].y);
}

// Frozen, and the app has had the centre: from then on its thumbstick is not active, as if
// the controller were off, so that it doesn't get in the way of real rudders.
template <class State>
bool silent(int hand, State* st) {  // g_mutex held
    if (!g_frozen[hand] || g_moveAt[hand] || g_tilt[hand].moved) return false;
    st->currentState = {};
    st->isActive = st->changedSinceLastSync = XR_FALSE;
    st->lastChangeTime = 0;
    return true;
}

void onState(const XrActionStateGetInfo* info, XrActionStateFloat* st) {
    if (!g_on.load(std::memory_order_relaxed) || !st->isActive) return;
    std::lock_guard lock(g_mutex);
    int axis = 0;
    const int h = sourceOf(info, axis);
    if (h < 0 || axis == kBoth || !g_tilt[h].known || silent(h, st)) return;
    st->currentState = axis == kX ? g_tilt[h].x : g_tilt[h].y;
    st->changedSinceLastSync = g_tilt[h].moved;
    if (g_tilt[h].moved) st->lastChangeTime = g_time;
}

void onState(const XrActionStateGetInfo* info, XrActionStateVector2f* st) {
    if (!g_on.load(std::memory_order_relaxed) || !st->isActive) return;
    std::lock_guard lock(g_mutex);
    int axis = 0;
    const int h = sourceOf(info, axis);
    if (h < 0 || axis != kBoth || !g_tilt[h].known || silent(h, st)) return;
    st->currentState = {g_tilt[h].x, g_tilt[h].y};
    st->changedSinceLastSync = g_tilt[h].moved;
    if (g_tilt[h].moved) st->lastChangeTime = g_time;
}

}  // namespace bitxr::tilt
