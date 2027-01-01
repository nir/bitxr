#include "ptt.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "dcs_binding.h"
#include "dcs_keys.h"
#include "log.h"
#include "ptt_shared.h"

namespace bitxr::ptt {
namespace {

// No controller read from the app for this long (it hangs, loads or quits):
// the key is released, so SRS doesn't keep transmitting.
constexpr uint64_t kStallMs = 500;

struct Action {
    XrActionSet set = XR_NULL_HANDLE;
    XrActionType type = XR_ACTION_TYPE_BOOLEAN_INPUT;
    std::vector<XrPath> subactions;
};

// One of the app's actions on one button of one hand.
struct Source {
    XrAction action;
    int hand;             // 0 left, 1 right
    std::string control;  // "Left Y"
};

// A physical button; pressed when any of its sources is.
struct Control {
    std::string name;
    std::vector<Source> sources;
    bool down = false;
};

struct {
    PFN_xrPathToString PathToString = nullptr;
    PFN_xrStringToPath StringToPath = nullptr;
    PFN_xrGetCurrentInteractionProfile GetCurrentInteractionProfile = nullptr;
    PFN_xrGetActionStateBoolean GetActionStateBoolean = nullptr;
    PFN_xrGetActionStateFloat GetActionStateFloat = nullptr;
} fn;

std::mutex g_mutex;  // everything below up to the key worker
std::atomic<bool> g_enabled{false};
std::atomic<bool> g_reads{false};  // the controllers, for push-to-talk, the trigger that fires or the stutter button
bool g_ready = false;
XrInstance g_instance = XR_NULL_HANDLE;
XrPath g_handPath[2] = {};
std::unordered_map<XrAction, Action> g_actions;
std::unordered_map<XrPath, std::vector<Source>> g_bindings;  // per interaction profile
XrPath g_profile[2] = {};
std::vector<Control> g_controls;
std::vector<std::string> g_held;  // in the order they were pressed
DcsBinding g_binding;               // the aircraft and its push-to-talk
std::map<std::string, bool> g_aircraft;  // on or off for each
std::vector<std::string> g_talking;  // the buttons the key is held for: one for each binding in use
// The trigger that fires.
bool g_fire = false, g_firing = false;
bool (*g_flying)() = nullptr;
const PttKey* g_fireWith = nullptr;  // null: the aircraft has none
// The stutter button.
bool g_marker = false;
uint64_t g_markedSince = 0;  // 0: not pressed
int g_marks = 0;
uint64_t g_nextProfileCheck = 0;
uint64_t g_syncs = 0;

HANDLE g_mapping = nullptr;
PttShared* g_shared = nullptr;

// The key is sent from a thread of its own: SendInput waits for every program
// with a keyboard hook, which must not hold up the app's frames.
struct HeldKey {
    std::mutex m;
    std::condition_variable cv;
    bool wanted = false, started = false;
    const PttKey* key = nullptr;
};
HeldKey g_talkKey, g_fireKey;

// The aircraft and its binding are read from files, on a thread of their own.
std::mutex g_bindingMutex;
std::condition_variable g_bindingCv;
bool g_bindingOn = false, g_fireBinding = false, g_bindingStarted = false;
void (*g_onFlight)(bool flying) = nullptr;  // for others who follow the aircraft, also with push-to-talk off
std::atomic<uint64_t> g_lastSync{0};

void openShared() {
    if (g_shared) return;
    g_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(PttShared), pttSharedName());
    if (!g_mapping) {
        logf("ptt: no shared memory (error %lu); the app can't show events", GetLastError());
        return;
    }
    g_shared = (PttShared*)MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(PttShared));
    if (!g_shared) return;
    // The settings app may have kept the block of an earlier DCS alive.
    g_shared->magic = 0;
    MemoryBarrier();
    memset(g_shared, 0, sizeof(PttShared));
    g_shared->pid = GetCurrentProcessId();
    MemoryBarrier();
    g_shared->magic = kPttMagic;
}

// Serialised by its own lock: events come from the app's thread and the key worker.
void event(const std::string& text, bool isKey = false) {
    static std::mutex m;
    std::lock_guard lock(m);
    logf("ptt: %s", text.c_str());
    if (!g_shared) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    const uint32_t n = g_shared->eventCount;
    PttEvent& e = g_shared->ring[n % kPttEvents];
    e.seq = 0;
    MemoryBarrier();
    e.hour = t.wHour, e.minute = t.wMinute, e.second = t.wSecond, e.ms = t.wMilliseconds;
    e.isKey = isKey;
    strncpy_s(e.text, text.c_str(), _TRUNCATE);
    MemoryBarrier();
    e.seq = n + 1;
    g_shared->eventCount = n + 1;
}

void sendKey(const PttKey& key, bool down, bool talk) {
    // Tests must not type into whatever window is in front.
    static const bool dry = GetEnvironmentVariableW(L"BITXR_PTT_NOKEY", nullptr, 0) > 0;
    const bool ok = dry || sendPttKey(key, down);
    const DWORD err = ok ? 0 : GetLastError();
    if (!talk) {
        if (ok) logf("fire: %s %s", key.name, down ? "held down" : "released");
        else logf("fire: Windows refused the key %s (error %lu)", key.name, err);
        return;
    }
    if (g_shared) {
        if (down) strncpy_s(g_shared->key, key.name, _TRUNCATE);
        g_shared->keyDown = down && ok;
    }
    if (ok) event(std::string(key.name) + (down ? " held down" : " released"), true);
    else event("Windows refused the key " + std::string(key.name) + " (error " + std::to_string(err) + ")", true);
}

void keyWorker(HeldKey& k) {
    bool down = false;
    const PttKey* key = nullptr;  // the one pressed, to release the same
    std::unique_lock lock(k.m);
    for (;;) {
        if (down) k.cv.wait_for(lock, std::chrono::milliseconds(100), [&] { return k.wanted != down; });
        else k.cv.wait(lock, [&] { return k.wanted != down; });
        bool stalled = false;
        if (down && k.wanted && GetTickCount64() - g_lastSync.load() > kStallMs) {
            k.wanted = false;
            stalled = true;
        }
        if (k.wanted == down) continue;
        down = k.wanted;
        if (down) key = k.key;
        lock.unlock();
        const bool talk = &k == &g_talkKey;
        if (stalled && talk) event("DCS stopped reading the controllers");
        else if (stalled) logf("fire: DCS stopped reading the controllers");
        sendKey(*key, down, talk);
        lock.lock();
    }
}

void wantKey(HeldKey& k, bool down) {
    std::lock_guard lock(k.m);
    if (!k.started) {
        if (!down) return;
        k.started = true;
        std::thread([&k] { keyWorker(k); }).detach();  // logInit pinned the DLL, so it never unloads under the thread
    }
    k.wanted = down;
    k.cv.notify_one();
}

void holdFire() {  // g_mutex held
    if (!g_firing) return;
    g_firing = false;
    wantKey(g_fireKey, false);
}

void endMark() {  // g_mutex held
    if (!g_markedSince) return;
    logf("stutter: %d released after %.2f s", g_marks, (GetTickCount64() - g_markedSince) / 1000.0);
    g_markedSince = 0;
}

std::string pathString(XrPath path) {
    char buf[XR_MAX_PATH_LENGTH] = "";
    uint32_t n = 0;
    if (path == XR_NULL_PATH || XR_FAILED(fn.PathToString(g_instance, path, sizeof(buf), &n, buf))) return {};
    return buf;
}

// "/user/hand/left/input/y/click" -> "Left Y". Empty for what isn't a button
// press: poses, touches, stick directions, haptics.
std::string controlName(const std::string& path, int& hand) {
    const char* kHands[2] = {"/user/hand/left/input/", "/user/hand/right/input/"};
    hand = path.rfind(kHands[0], 0) == 0 ? 0 : path.rfind(kHands[1], 0) == 0 ? 1 : -1;
    if (hand < 0) return {};
    const std::string rest = path.substr(strlen(kHands[hand]));
    const size_t slash = rest.find('/');
    const std::string part = rest.substr(0, slash), comp = slash == std::string::npos ? "" : rest.substr(slash + 1);
    if (comp != "" && comp != "click" && comp != "value") return {};
    static const struct {
        const char *part, *name;
    } kNames[] = {{"a", "A"},           {"b", "B"},       {"x", "X"},       {"y", "Y"},
                  {"menu", "menu"},     {"system", "system"}, {"trigger", "trigger"}, {"squeeze", "grip"},
                  {"thumbstick", "stick click"}, {"trackpad", "trackpad click"}};
    for (auto& k : kNames)
        if (part == k.part) return std::string(hand ? "Right " : "Left ") + k.name;
    return {};
}

std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (auto& i : v) s += (s.empty() ? "" : " + ") + i;
    return s;
}

void publishHeld() {
    if (g_shared) strncpy_s(g_shared->held, join(g_held).c_str(), _TRUNCATE);
}

void releaseAll() {  // g_mutex held
    for (auto& c : g_controls) c.down = false;
    if (!g_talking.empty()) {
        g_talking.clear();
        wantKey(g_talkKey, false);
    }
    holdFire();
    endMark();
    g_held.clear();
    publishHeld();
}

// Push-to-talk is on for the aircraft flown.
bool onHere() {  // g_mutex held
    auto it = g_aircraft.find(g_binding.profile);
    return g_binding.state != DcsBinding::kNoAircraft && it != g_aircraft.end() && it->second;
}

void endCombo() {  // g_mutex held
    if (g_talking.empty()) return;
    g_talking.clear();
    wantKey(g_talkKey, false);
}

void applyFire(const DcsBinding& b) {
    std::lock_guard lock(g_mutex);
    const PttKey* key = dcsKey(b.triggerKey.c_str());
    if (key != g_fireWith) holdFire();
    g_fireWith = key;
    if (b.state == DcsBinding::kNoAircraft) return;
    logf("fire: %s: \"Stick: Trigger\" is on %s, %s%s", b.aircraft.c_str(), b.trigger.empty() ? "nothing" : ("\"" + b.trigger + "\"").c_str(),
         key ? "whose key is " : "with no key of its own on the keyboard: the trigger won't fire", key ? key->name : "");
}

void applyBinding(const DcsBinding& b) {
    std::lock_guard lock(g_mutex);
    if (b.combos != g_binding.combos || b.profile != g_binding.profile) endCombo();
    g_binding = b;
    if (b.state == DcsBinding::kNoAircraft) event("Not in an aircraft");
    else event(b.aircraft + ": " + (b.state == DcsBinding::kBound ? b.text : "not bound on the controllers") +
               (onHere() ? "" : "  (switched off)"));
    if (!g_shared) return;
    g_shared->bindingSeq = g_shared->bindingSeq + 1;
    MemoryBarrier();
    g_shared->bindingState = b.state;
    strncpy_s(g_shared->aircraft, b.aircraft.c_str(), _TRUNCATE);
    strncpy_s(g_shared->profile, b.profile.c_str(), _TRUNCATE);
    strncpy_s(g_shared->binding, b.text.c_str(), _TRUNCATE);
    MemoryBarrier();
    g_shared->bindingSeq = g_shared->bindingSeq + 1;
}

void bindingWorker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    DcsWatcher watcher;
    bool news = false, fireNews = false, following = false;
    uint32_t flights = 0;
    auto idle = [] { return !g_bindingOn && !g_fireBinding && !g_onFlight; };
    std::unique_lock lock(g_bindingMutex);
    for (;;) {
        g_bindingCv.wait(lock, [&] { return !idle(); });
        const bool binding = g_bindingOn, fire = g_fireBinding;
        const auto onFlight = g_onFlight;
        lock.unlock();
        if (watcher.poll()) news = fireNews = true;
        if (binding && news) applyBinding(watcher.current()), news = false;
        if (fire && fireNews) applyFire(watcher.current()), fireNews = false;
        // Not for what was in the log before it was asked for.
        if (onFlight && following && watcher.flights() != flights) onFlight(watcher.flying());
        following = onFlight != nullptr;
        flights = watcher.flights();
        lock.lock();
        g_bindingCv.wait_for(lock, std::chrono::milliseconds(onFlight ? 250 : 1000), idle);
    }
}

void startBindingWorker() {  // g_bindingMutex held
    if (!g_bindingStarted) {
        g_bindingStarted = true;
        std::thread(bindingWorker).detach();
    }
    g_bindingCv.notify_one();
}

void followBinding(bool on) {
    std::lock_guard lock(g_bindingMutex);
    g_bindingOn = on;
    if (on) startBindingWorker();
}

void followFire(bool on) {
    std::lock_guard lock(g_bindingMutex);
    g_fireBinding = on;
    if (on) startBindingWorker();
}

void rebuildControls() {  // g_mutex held
    releaseAll();
    g_controls.clear();
    for (int h = 0; h < 2; h++) {
        auto it = g_bindings.find(g_profile[h]);
        if (it == g_bindings.end()) continue;
        for (const Source& s : it->second) {
            if (s.hand != h) continue;
            auto c = std::find_if(g_controls.begin(), g_controls.end(), [&](auto& x) { return x.name == s.control; });
            if (c == g_controls.end()) c = g_controls.insert(g_controls.end(), Control{s.control, {}, false});
            c->sources.push_back(s);
        }
    }
    std::string list;
    for (auto& c : g_controls) list += (list.empty() ? "" : ", ") + c.name;
    logf("ptt: controllers left \"%s\" right \"%s\"; buttons the app reads: %s", pathString(g_profile[0]).c_str(),
         pathString(g_profile[1]).c_str(), list.empty() ? "(none)" : list.c_str());
    if (g_shared) g_shared->controls = (uint32_t)g_controls.size();
}

void checkProfile(XrSession session) {  // g_mutex held
    XrPath now[2] = {g_profile[0], g_profile[1]};
    for (int h = 0; h < 2; h++) {
        XrInteractionProfileState st{XR_TYPE_INTERACTION_PROFILE_STATE};
        if (XR_SUCCEEDED(fn.GetCurrentInteractionProfile(session, g_handPath[h], &st))) now[h] = st.interactionProfile;
    }
    if (now[0] == g_profile[0] && now[1] == g_profile[1]) return;
    g_profile[0] = now[0], g_profile[1] = now[1];
    rebuildControls();
}

bool pressed(XrSession session, const Source& s, bool wasDown) {  // g_mutex held
    auto it = g_actions.find(s.action);
    if (it == g_actions.end()) return false;
    const Action& a = it->second;
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = s.action;
    // An action shared by both hands is told apart by its subaction path.
    if (std::find(a.subactions.begin(), a.subactions.end(), g_handPath[s.hand]) != a.subactions.end())
        gi.subactionPath = g_handPath[s.hand];
    if (a.type == XR_ACTION_TYPE_BOOLEAN_INPUT) {
        XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
        return XR_SUCCEEDED(fn.GetActionStateBoolean(session, &gi, &st)) && st.isActive && st.currentState;
    }
    XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
    return XR_SUCCEEDED(fn.GetActionStateFloat(session, &gi, &st)) && st.isActive &&
           st.currentState > (wasDown ? 0.4f : 0.6f);
}

}  // namespace

void init(XrInstance instance, PFN_xrGetInstanceProcAddr next) {
    std::lock_guard lock(g_mutex);
    g_instance = instance;
    bool ok = true;
#define BITXR_PTT_NEXT(f)                                                                                \
    ok &= XR_SUCCEEDED(next(instance, "xr" #f, reinterpret_cast<PFN_xrVoidFunction*>(&fn.f))) && fn.f;
    BITXR_PTT_NEXT(PathToString)
    BITXR_PTT_NEXT(StringToPath)
    BITXR_PTT_NEXT(GetCurrentInteractionProfile)
    BITXR_PTT_NEXT(GetActionStateBoolean)
    BITXR_PTT_NEXT(GetActionStateFloat)
#undef BITXR_PTT_NEXT
    ok = ok && XR_SUCCEEDED(fn.StringToPath(instance, "/user/hand/left", &g_handPath[0])) &&
         XR_SUCCEEDED(fn.StringToPath(instance, "/user/hand/right", &g_handPath[1]));
    g_ready = ok;
    if (!ok) logf("ptt: the runtime lacks a function; push-to-talk is unavailable");
}

void shutdown() {
    watchFlights(nullptr);
    std::lock_guard lock(g_mutex);
    releaseAll();
    wantKey(g_talkKey, false);
    followBinding(false);
    followFire(false);
    g_enabled = g_reads = g_fire = g_marker = false;
    g_ready = false;
    g_controls.clear();
    g_actions.clear();
    g_bindings.clear();
    g_profile[0] = g_profile[1] = XR_NULL_PATH;
    if (g_shared) g_shared->enabled = 0, g_shared->controls = 0;
}

void watchFlights(void (*onFlight)(bool flying)) {
    std::lock_guard lock(g_bindingMutex);
    if (onFlight == g_onFlight) return;
    g_onFlight = onFlight;
    if (onFlight) startBindingWorker();
}

void configure(bool on, const std::string& keyName, const std::map<std::string, bool>& aircraft) {
    std::lock_guard lock(g_mutex);
    const bool wasOnHere = onHere();
    g_aircraft = aircraft;
    if (onHere() != wasOnHere) {
        if (wasOnHere) endCombo();
        if (g_enabled) event(g_binding.aircraft + (wasOnHere ? " switched off" : " switched on"));
    }
    const PttKey* key = &pttKey(keyName.c_str());
    bool changed;
    {
        std::lock_guard keyLock(g_talkKey.m);
        changed = key != g_talkKey.key;
        g_talkKey.key = key;
    }
    if (changed) releaseAll();  // a held key is let go; the next press holds the new one
    on = on && g_ready;
    if (on == g_enabled) return;
    if (on) {
        openShared();
        g_nextProfileCheck = 0;
        g_syncs = 0;
        // Found again at the next sync, with a line in the log.
        g_profile[0] = g_profile[1] = XR_NULL_PATH;
        g_controls.clear();
    } else {
        releaseAll();
    }
    g_enabled = on;
    g_reads = on || g_fire || g_marker;
    followBinding(on);
    if (g_shared) g_shared->enabled = on;
    event(on ? "Push-to-talk on" : "Push-to-talk off");
}

void configureFire(bool on, bool (*flying)()) {
    std::lock_guard lock(g_mutex);
    g_flying = flying;
    on = on && g_ready && flying;
    if (on == g_fire) return;
    if (on && !g_reads) {  // found again at the next sync
        g_nextProfileCheck = 0;
        g_profile[0] = g_profile[1] = XR_NULL_PATH;
        g_controls.clear();
    }
    if (!on) holdFire();
    g_fire = on;
    g_reads = on || g_enabled || g_marker;
    followFire(on);
    logf("fire: the right trigger %s without the stick in hand", on ? "fires" : "doesn't fire");
}

void configureMarker(bool on) {
    std::lock_guard lock(g_mutex);
    on = on && g_ready;
    if (on == g_marker) return;
    if (on && !g_reads) {  // found again at the next sync
        g_nextProfileCheck = 0;
        g_profile[0] = g_profile[1] = XR_NULL_PATH;
        g_controls.clear();
    }
    if (!on) endMark();
    g_marker = on;
    g_reads = on || g_enabled || g_fire;
    logf("stutter: the left trigger alone %s", on ? "marks stutters here" : "no longer marks stutters");
}

void onCreateAction(XrActionSet set, const XrActionCreateInfo* info, XrAction action) {
    std::lock_guard lock(g_mutex);
    Action a;
    a.set = set;
    a.type = info->actionType;
    a.subactions.assign(info->subactionPaths, info->subactionPaths + info->countSubactionPaths);
    g_actions[action] = std::move(a);
}

void onSuggestBindings(const XrInteractionProfileSuggestedBinding* s) {
    std::lock_guard lock(g_mutex);
    if (!g_ready) return;
    std::vector<Source> list;
    for (uint32_t i = 0; i < s->countSuggestedBindings; i++) {
        const XrActionSuggestedBinding& b = s->suggestedBindings[i];
        auto it = g_actions.find(b.action);
        if (it == g_actions.end() || (it->second.type != XR_ACTION_TYPE_BOOLEAN_INPUT &&
                                      it->second.type != XR_ACTION_TYPE_FLOAT_INPUT))
            continue;
        int hand;
        std::string name = controlName(pathString(b.binding), hand);
        if (!name.empty()) list.push_back({b.action, hand, std::move(name)});
    }
    logf("ptt: app binds %u inputs for \"%s\", %zu of them buttons", s->countSuggestedBindings,
         pathString(s->interactionProfile).c_str(), list.size());
    g_bindings[s->interactionProfile] = std::move(list);  // a later call replaces the earlier one
    g_profile[0] = g_profile[1] = XR_NULL_PATH;           // rebuild the buttons at the next sync
    g_nextProfileCheck = 0;
}

namespace {
void forget(XrAction action) {  // g_mutex held
    for (auto& [profile, list] : g_bindings) std::erase_if(list, [&](const Source& s) { return s.action == action; });
    for (auto& c : g_controls) std::erase_if(c.sources, [&](const Source& s) { return s.action == action; });
}
}  // namespace

void onDestroyAction(XrAction action) {
    std::lock_guard lock(g_mutex);
    g_actions.erase(action);
    forget(action);
}

void onDestroyActionSet(XrActionSet set) {
    std::lock_guard lock(g_mutex);
    for (auto it = g_actions.begin(); it != g_actions.end();) {
        if (it->second.set != set) {
            ++it;
            continue;
        }
        forget(it->first);
        it = g_actions.erase(it);
    }
}

void onDestroySession() {
    std::lock_guard lock(g_mutex);
    releaseAll();
    g_controls.clear();
    g_profile[0] = g_profile[1] = XR_NULL_PATH;
    g_nextProfileCheck = 0;
    if (g_shared) g_shared->controls = 0;
}

void onSync(XrSession session, const XrActionsSyncInfo* info, XrResult result) {
    if (!g_reads.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_mutex);
    if (!g_reads) return;
    const uint64_t t = GetTickCount64();
    g_lastSync = t;
    if (g_shared) g_shared->lastSyncMs = t;
    if (g_syncs++ == 0) logf("ptt: first controller read, %u action set(s)", info->countActiveActionSets);
    if (result == XR_SESSION_NOT_FOCUSED) {  // e.g. the headset's menu is open
        if (!g_held.empty()) {
            if (g_enabled) event("Released: DCS lost the controllers to the headset");
            releaseAll();
        }
        return;
    }
    if (t >= g_nextProfileCheck) {  // which controllers are in use; changes when they wake up
        g_nextProfileCheck = t + 1000;
        checkProfile(session);
    }

    std::vector<std::string> newlyDown;
    for (Control& c : g_controls) {
        bool down = false;
        for (const Source& src : c.sources) down = down || pressed(session, src, c.down);
        if (down == c.down) continue;
        c.down = down;
        if (down) {
            g_held.push_back(c.name);
            newlyDown.push_back(c.name);
            if (g_enabled) event(c.name + " pressed" + (g_held.size() > 1 ? "  (holding " + join(g_held) + ")" : ""));
        } else {
            std::erase(g_held, c.name);
            if (g_enabled) event(c.name + " released" + (g_held.empty() ? "" : "  (still holding " + join(g_held) + ")"));
        }
        publishHeld();
    }

    // Starts when a combo's last button goes down with the others held; then
    // that button alone keeps the key down. With several bindings, the key is up
    // once no binding's button is held.
    auto has = [](const std::vector<std::string>& v, const std::string& name) {
        return std::find(v.begin(), v.end(), name) != v.end();
    };
    const bool wasTalking = !g_talking.empty();
    std::erase_if(g_talking, [&](const std::string& b) { return !has(g_held, b); });
    for (const ButtonCombo& c : g_binding.combos) {
        if (!g_enabled || !onHere()) break;
        if (has(newlyDown, c.button) &&
            std::all_of(c.modifiers.begin(), c.modifiers.end(), [&](auto& m) { return has(g_held, m); })) {
            if (!has(g_talking, c.button)) g_talking.push_back(c.button);
        }
    }
    if (g_talking.empty() == wasTalking) wantKey(g_talkKey, !wasTalking);

    // As with the trigger that fires, other buttons count only as it begins.
    const std::string marker = "Left trigger";
    if (!has(g_held, marker)) endMark();
    if (g_marker && !g_markedSince && g_held.size() == 1 && has(newlyDown, marker)) {
        g_markedSince = t;
        logf("stutter: %d pressed", ++g_marks);
    }

    // A pull counts only as it begins; other buttons pressed later don't end it.
    const std::string trigger = "Right trigger";
    if (g_firing && (!has(g_held, trigger) || !g_flying())) holdFire();
    if (g_fire && !g_firing && g_fireWith && has(newlyDown, trigger) && g_flying() &&
        std::none_of(g_held.begin(), g_held.end(), [&](auto& b) { return b != trigger && b.rfind("Right ", 0) == 0; })) {
        g_firing = true;
        {
            std::lock_guard keyLock(g_fireKey.m);
            g_fireKey.key = g_fireWith;
        }
        wantKey(g_fireKey, true);
    }
}

}  // namespace bitxr::ptt
