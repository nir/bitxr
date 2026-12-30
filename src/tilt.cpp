#include "tilt.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

#include "log.h"

namespace bitxr::tilt {
namespace {

struct {
    PFN_xrPathToString PathToString = nullptr;
    PFN_xrStringToPath StringToPath = nullptr;
    PFN_xrLocateSpace LocateSpace = nullptr;
    PFN_xrCreateReferenceSpace CreateReferenceSpace = nullptr;
    PFN_xrDestroySpace DestroySpace = nullptr;
} fn;

enum Axis { kX = 1, kY = 2, kBoth = 3 };
enum Pose { kNone, kAim, kGrip };  // the better one is higher

struct Action {
    int axis[2] = {};       // by hand: which thumbstick axis it reads, 0 = none
    Pose pose[2] = {};      // by hand: which pose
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
XrSpace g_local = XR_NULL_HANDLE;  // level, and ahead is where the headset was last centred
std::atomic<XrTime> g_time{0};
Tilt g_tilt[2];
int g_state[2] = {-1, -1};  // for the log: 0 no pose, 1 no tracking, 2 reading
uint64_t g_nextLog = 0;

int handOf(const std::string& path) {
    return path.rfind("/user/hand/left", 0) == 0 ? 0 : path.rfind("/user/hand/right", 0) == 0 ? 1 : -1;
}

XrQuaternionf mul(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

XrVector3f rotate(const XrQuaternionf& q, const XrVector3f& v) {
    const XrQuaternionf r = mul(mul(q, {v.x, v.y, v.z, 0}), {-q.x, -q.y, -q.z, q.w});
    return {r.x, r.y, r.z};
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

void noteState(int hand, int state) {  // g_mutex held
    if (g_state[hand] == state) return;
    g_state[hand] = state;
    logf("tilt: %s controller: %s", hand ? "right" : "left",
         state == 2 ? "its tilt goes to the app as the thumbstick" :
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
}

void configure(const Settings& s) {
    std::lock_guard lock(g_mutex);
    const Settings& o = g_set;
    if (s.on[0] != o.on[0] || s.on[1] != o.on[1] || s.rangeDeg != o.rangeDeg ||
        s.centerForwardDeg != o.centerForwardDeg || s.centerInwardDeg != o.centerInwardDeg)
        logf("tilt: left %s, right %s; full at %.0f degrees from the centre, which is %.0f forward and %.0f inward",
             s.on[0] ? "on" : "off", s.on[1] ? "on" : "off", s.rangeDeg, s.centerForwardDeg, s.centerInwardDeg);
    g_set = s;
    for (int h = 0; h < 2; h++)
        if (!s.on[h]) g_tilt[h] = {}, g_state[h] = -1;
    g_on = g_ready && (s.on[0] || s.on[1]);
}

void onCreateAction(const XrActionCreateInfo*, XrAction action) {
    std::lock_guard lock(g_mutex);
    g_actions[action] = {};  // a handle may be used again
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
    for (int h = 0; h < 2; h++) g_tilt[h] = {}, g_state[h] = -1;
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
        XrSpace from = XR_NULL_HANDLE;
        Pose pose = kNone;
        for (auto& [space, s] : g_spaces) {
            auto a = g_actions.find(s.action);
            if (a == g_actions.end() || a->second.pose[h] <= pose) continue;
            // An action for both hands needs the space's hand to tell which one it is.
            if (s.hand >= 0 ? s.hand != h : a->second.pose[1 - h] != kNone) continue;
            from = space, pose = a->second.pose[h];
        }
        const Tilt was = g_tilt[h];
        g_tilt[h] = {};
        if (from == XR_NULL_HANDLE) {
            noteState(h, 0);
            continue;
        }
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        if (XR_FAILED(fn.LocateSpace(from, g_local, time, &loc)) ||
            !(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
            noteState(h, 1);
            continue;
        }
        const XrQuaternionf& o = g_spaces[from].offset;
        const XrQuaternionf q = mul(loc.pose.orientation, {-o.x, -o.y, -o.z, o.w});
        // The way the handle points, like a joystick's shaft: in a grip pose -Z goes from
        // the little finger to the thumb. An aim pose points ahead, its shaft is +Y.
        const XrVector3f up = rotate(q, pose == kGrip ? XrVector3f{0, 0, -1} : XrVector3f{0, 1, 0});
        const float deg = 57.29578f;
        // Sideways is the roll of a level forearm, so it is the same however far forward the handle leans.
        const float side = std::atan2(up.x, up.y) * deg;  // right +
        const float forward = std::asin(std::clamp(-up.z, -1.0f, 1.0f)) * deg;
        const float inward = h ? -g_set.centerInwardDeg : g_set.centerInwardDeg;
        Tilt& t = g_tilt[h];
        t.known = true;
        t.x = std::clamp((side - inward) / g_set.rangeDeg, -1.0f, 1.0f);
        t.y = std::clamp((forward - g_set.centerForwardDeg) / g_set.rangeDeg, -1.0f, 1.0f);
        t.moved = !was.known || t.x != was.x || t.y != was.y;
        angles[h][0] = side, angles[h][1] = forward;
        noteState(h, 2);
    }
    const uint64_t now = GetTickCount64();  // to find the centre and the range by
    if (now < g_nextLog) return;
    g_nextLog = now + 5000;
    for (int h = 0; h < 2; h++)
        if (g_tilt[h].known)
            logf("tilt: %s controller %.0f degrees to the right, %.0f forward: thumbstick %.2f, %.2f",
                 h ? "right" : "left", angles[h][0], angles[h][1], g_tilt[h].x, g_tilt[h].y);
}

void onState(const XrActionStateGetInfo* info, XrActionStateFloat* st) {
    if (!g_on.load(std::memory_order_relaxed) || !st->isActive) return;
    std::lock_guard lock(g_mutex);
    int axis = 0;
    const int h = sourceOf(info, axis);
    if (h < 0 || axis == kBoth || !g_tilt[h].known) return;
    st->currentState = axis == kX ? g_tilt[h].x : g_tilt[h].y;
    st->changedSinceLastSync = g_tilt[h].moved;
    if (g_tilt[h].moved) st->lastChangeTime = g_time;
}

void onState(const XrActionStateGetInfo* info, XrActionStateVector2f* st) {
    if (!g_on.load(std::memory_order_relaxed) || !st->isActive) return;
    std::lock_guard lock(g_mutex);
    int axis = 0;
    const int h = sourceOf(info, axis);
    if (h < 0 || axis != kBoth || !g_tilt[h].known) return;
    st->currentState = {g_tilt[h].x, g_tilt[h].y};
    st->changedSinceLastSync = g_tilt[h].moved;
    if (g_tilt[h].moved) st->lastChangeTime = g_time;
}

}  // namespace bitxr::tilt
