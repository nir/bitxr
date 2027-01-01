// Offline test for bitxr: loads bitxr.dll, puts a fake OpenXR runtime
// underneath it (backed by a real D3D11 device), and drives frames the way
// DCS would. Checks that the layer leaves the recommended size, swapchains,
// views and pixels alone (or only tints them with vrs_debug), leaves the
// app's D3D11 state alone, and (BITXR_HARNESS_VRS) that VRS really changes
// the shading rate of an eye pass. Writes crops as BMP files for eyeballing.
//
// Usage: bitxr_harness.exe <path-to-bitxr.dll> <out-dir> [double-wide]

#include <functional>
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")

#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <cstring>
#include <string>
#include <vector>

#include "../src/pacing_shared.h"
#include "../src/dcs_binding.h"
#include "../src/ptt_shared.h"
#include "../src/ui/tiltpanel.h"
#include "../src/tilt_buttons.h"

using Microsoft::WRL::ComPtr;

static int g_failures = 0;
#define CHECK(cond, ...)                         \
    do {                                         \
        if (!(cond)) {                           \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                 \
            printf("\n");                        \
            g_failures++;                        \
        }                                        \
    } while (0)

// ------------------------------------------------------------- fake runtime

constexpr uint32_t kRecW = 3072, kRecH = 3216;
ComPtr<ID3D11Device> g_device;
ComPtr<ID3D11DeviceContext> g_ctx;

struct FakeSwapchain {
    XrSwapchainCreateInfo info;
    std::vector<ComPtr<ID3D11Texture2D>> images;
    uint32_t next = 0;
};
std::vector<FakeSwapchain*> g_fakeSwapchains;
XrFrameEndInfo g_lastEnd{};
int64_t g_periodNs = 13888889;
int64_t g_lastDisplay = 0;  // the last predicted display time, handed back at xrEndFrame  // what the fake runtime's xrWaitFrame reports
std::vector<XrCompositionLayerProjection> g_lastProj;
std::vector<XrCompositionLayerProjectionView> g_lastViews;
std::vector<XrCompositionLayerQuad> g_lastQuads, g_lastMessages;  // the stats panel; the message after a shortcut
bool g_refuseQuads = false;  // xrEndFrame fails while a quad layer is in it
int g_spaces = 0;

XrResult XRAPI_CALL rt_EnumerateViewConfigurationViews(XrInstance, XrSystemId, XrViewConfigurationType, uint32_t cap,
                                                       uint32_t* count, XrViewConfigurationView* views) {
    *count = 2;
    if (cap == 0) return XR_SUCCESS;
    for (int i = 0; i < 2; i++) {
        views[i] = {XR_TYPE_VIEW_CONFIGURATION_VIEW};
        views[i].recommendedImageRectWidth = kRecW;
        views[i].recommendedImageRectHeight = kRecH;
        views[i].maxImageRectWidth = 8192;
        views[i].maxImageRectHeight = 8192;
        views[i].recommendedSwapchainSampleCount = 1;
        views[i].maxSwapchainSampleCount = 1;
    }
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_CreateSession(XrInstance, const XrSessionCreateInfo*, XrSession* s) {
    *s = (XrSession)(uintptr_t)0x5E55;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_DestroySession(XrSession) { return XR_SUCCESS; }
XrResult XRAPI_CALL rt_DestroyInstance(XrInstance) { return XR_SUCCESS; }

XrResult XRAPI_CALL rt_EnumerateSwapchainFormats(XrSession, uint32_t cap, uint32_t* n, int64_t* f) {
    *n = 2;
    if (cap >= 2) f[0] = DXGI_FORMAT_R10G10B10A2_UNORM, f[1] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_CreateReferenceSpace(XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* s) {
    g_spaces++;
    *s = (XrSpace)(uintptr_t)0x5BACE;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_DestroySpace(XrSpace) {
    g_spaces--;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_CreateSwapchain(XrSession, const XrSwapchainCreateInfo* ci, XrSwapchain* out) {
    auto* sc = new FakeSwapchain{*ci};
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = ci->width;
    td.Height = ci->height;
    td.MipLevels = ci->mipCount;
    td.ArraySize = ci->arraySize;
    td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;  // like real runtimes: typeless backing
    td.SampleDesc.Count = 1;
    if (ci->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) td.BindFlags |= D3D11_BIND_RENDER_TARGET;
    if (ci->usageFlags & XR_SWAPCHAIN_USAGE_SAMPLED_BIT) td.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    for (int i = 0; i < 3; i++) {
        ComPtr<ID3D11Texture2D> t;
        if (FAILED(g_device->CreateTexture2D(&td, nullptr, &t))) return XR_ERROR_RUNTIME_FAILURE;
        sc->images.push_back(t);
    }
    g_fakeSwapchains.push_back(sc);
    *out = (XrSwapchain)sc;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_DestroySwapchain(XrSwapchain h) {
    auto* sc = (FakeSwapchain*)h;
    std::erase(g_fakeSwapchains, sc);
    delete sc;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_EnumerateSwapchainImages(XrSwapchain h, uint32_t cap, uint32_t* count,
                                                XrSwapchainImageBaseHeader* imgs) {
    auto* sc = (FakeSwapchain*)h;
    *count = (uint32_t)sc->images.size();
    if (cap == 0) return XR_SUCCESS;
    auto* d3d = reinterpret_cast<XrSwapchainImageD3D11KHR*>(imgs);
    for (uint32_t i = 0; i < *count && i < cap; i++) d3d[i].texture = sc->images[i].Get();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_AcquireSwapchainImage(XrSwapchain h, const XrSwapchainImageAcquireInfo*, uint32_t* idx) {
    auto* sc = (FakeSwapchain*)h;
    *idx = sc->next;
    sc->next = (sc->next + 1) % sc->images.size();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_WaitSwapchainImage(XrSwapchain, const XrSwapchainImageWaitInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL rt_ReleaseSwapchainImage(XrSwapchain, const XrSwapchainImageReleaseInfo*) { return XR_SUCCESS; }
std::atomic<int> g_rtBegins{0}, g_rtWaits{0};
bool g_rtStuck = false;  // a fake xrWaitFrame waited 3 s for the last xrBeginFrame
// BITXR_HARNESS_LOOP: the fake runtime checks the order of the frame calls.
std::atomic<bool> g_loop{false};
std::atomic<int> g_rtJump{0};         // 1 or -1: the answers come a refresh later or earlier from the next one on
std::atomic<int64_t> g_rtOff{0};      // added to every predicted display time, ns
std::atomic<bool> g_rtLate{false};    // every 4th xrWaitFrame returns 3 ms late
std::atomic<bool> g_rtSteady{false};  // no display times a few ms off
std::atomic<int> g_rtInWait{0}, g_rtEnds{0}, g_rtOrder{0}, g_rtWrongTime{0}, g_rtHang{0};
std::atomic<int64_t> g_rtLetGo[4096];    // and when it was let go
std::atomic<int64_t> g_rtDisplay[4096];  // by frame number: the display time given
XrResult XRAPI_CALL rt_BeginFrame(XrSession, const XrFrameBeginInfo*) {
    g_rtBegins++;
    if (g_loop && (g_rtBegins > g_rtWaits || g_rtBegins != g_rtEnds + 1)) g_rtOrder++;
    return XR_SUCCESS;
}
LARGE_INTEGER g_lastWaitQpc;  // when rt_WaitFrame last returned
// Every frame is due 37 ms after rt_WaitFrame returned it (for the panel's latency).
XrResult XRAPI_CALL rt_ConvertTimeToWin32PerformanceCounterKHR(XrInstance, XrTime t, LARGE_INTEGER* qpc) {
    if (t != g_lastDisplay) return XR_ERROR_TIME_INVALID;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    qpc->QuadPart = g_lastWaitQpc.QuadPart + f.QuadPart * 37 / 1000;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_WaitFrame(XrSession, const XrFrameWaitInfo*, XrFrameState* st) {
    // Display times one period apart, skipping one refresh every 50 frames
    // (a missed frame, for [pacing]).
    static int64_t display = 1000000000;
    static int n = 0;
    // BITXR_HARNESS_REALTIME: block like a runtime, until the next period
    // boundary (for [pacing] wait_shift_ms, whose early release needs a wait
    // that takes time).
    static const bool realtime = getenv("BITXR_HARNESS_REALTIME") != nullptr;
    if (realtime || g_loop) {
        using namespace std::chrono;
        if (g_loop && ++g_rtInWait > 1) g_rtOrder++;
        if (g_loop && g_rtHang) std::this_thread::sleep_for(milliseconds(g_rtHang.exchange(0)));
        // As OpenXR requires: no new frame before the last one's xrBeginFrame.
        const auto give = steady_clock::now() + seconds(3);
        while (g_rtWaits > 0 && g_rtBegins < g_rtWaits && steady_clock::now() < give)
            std::this_thread::sleep_for(microseconds(200));
        if (g_rtWaits > 0 && g_rtBegins < g_rtWaits) g_rtStuck = true;
        static const auto t0 = steady_clock::now();
        const auto period = nanoseconds(g_periodNs);
        auto next = t0 + period * ((steady_clock::now() - t0) / period + 1);
        if (const int jump = g_loop ? g_rtJump.exchange(0) : 0) next += jump * period;
        std::this_thread::sleep_until(next);
        if (g_loop) {
            if (g_rtLate && g_rtWaits % 4 == 0) std::this_thread::sleep_for(milliseconds(3));
            // Like VD: the refresh after next, and now and then a few ms off.
            // From the PC's own clock, like VD.
            const int64_t tick = t0.time_since_epoch().count() + (steady_clock::now() - t0) / period * g_periodNs + 4 * g_periodNs;
            const int f = g_rtWaits + 1;
            st->predictedDisplayTime = tick + g_rtOff + (g_rtSteady ? 0 : f % 7 == 0 ? 6500000 : f % 11 == 0 ? -6500000 : 0);
            st->predictedDisplayPeriod = g_periodNs;
            st->shouldRender = XR_TRUE;
            g_rtLetGo[f % 4096] = steady_clock::now().time_since_epoch().count();
            g_rtDisplay[f % 4096] = st->predictedDisplayTime;
            g_rtInWait--;
            g_rtWaits++;
            return XR_SUCCESS;
        }
        g_rtWaits++;
    }
    display += g_periodNs * (++n % 50 == 0 ? 2 : 1);
    st->predictedDisplayTime = display;
    g_lastDisplay = display;
    QueryPerformanceCounter(&g_lastWaitQpc);
    st->predictedDisplayPeriod = g_periodNs;
    st->shouldRender = XR_TRUE;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_LocateViews(XrSession, const XrViewLocateInfo*, XrViewState*, uint32_t cap, uint32_t* count,
                                   XrView* views) {
    *count = 2;
    if (cap < 2) return XR_SUCCESS;
    // Asymmetric, mirrored per eye, roughly like a Quest 3.
    views[0].fov = {-0.95f, 0.80f, 0.85f, -0.90f};
    views[1].fov = {-0.80f, 0.95f, 0.85f, -0.90f};
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_EndSession(XrSession) { return XR_SUCCESS; }
XrResult XRAPI_CALL rt_EndFrame(XrSession, const XrFrameEndInfo* info) {
    if (g_loop) {
        const int f = ++g_rtEnds;
        if (g_rtBegins != f) g_rtOrder++;
        if (info->displayTime != g_rtDisplay[f % 4096]) g_rtWrongTime++;
    }
    g_lastQuads.clear();
    g_lastMessages.clear();
    for (uint32_t i = 0; i < info->layerCount; i++)
        if (info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            if (g_refuseQuads) return XR_ERROR_LAYER_INVALID;
            auto& q = *(const XrCompositionLayerQuad*)info->layers[i];
            (std::fabs(q.pose.position.x) < 1e-4f ? g_lastMessages : g_lastQuads).push_back(q);  // the message is in the middle
        }
    g_lastEnd = *info;
    g_lastProj.clear();
    g_lastViews.clear();
    for (uint32_t i = 0; i < info->layerCount; i++) {
        if (info->layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        auto* p = (const XrCompositionLayerProjection*)info->layers[i];
        g_lastProj.push_back(*p);
        g_lastViews.assign(p->views, p->views + p->viewCount);
    }
    return XR_SUCCESS;
}

// ------------------------------------------------------------- push-to-talk
// BITXR_HARNESS_PTT: the app binds controller buttons the way DCS does; the
// fake runtime presses them, and the layer's events and (dry) key are checked.
struct FakeAction {
    XrActionType type;
    std::vector<XrPath> sub;
};
std::vector<std::string> g_paths = {""};
std::vector<FakeAction*> g_fakeActions;
std::vector<std::pair<XrAction, XrPath>> g_fakeBindings;  // of the Touch profile
std::vector<std::string> g_pressed;                       // full paths of the buttons held down
bool g_focused = true;
uint32_t g_lastSyncSets = 0;

XrResult XRAPI_CALL rt_StringToPath(XrInstance, const char* s, XrPath* p) {
    auto it = std::find(g_paths.begin(), g_paths.end(), s);
    if (it == g_paths.end()) it = g_paths.insert(it, s);
    *p = (XrPath)(it - g_paths.begin());
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_PathToString(XrInstance, XrPath p, uint32_t cap, uint32_t* n, char* out) {
    if (p == 0 || p >= g_paths.size()) return XR_ERROR_PATH_INVALID;
    *n = (uint32_t)g_paths[p].size() + 1;
    if (cap) strcpy_s(out, cap, g_paths[p].c_str());
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_CreateAction(XrActionSet, const XrActionCreateInfo* i, XrAction* a) {
    g_fakeActions.push_back(new FakeAction{i->actionType, {i->subactionPaths, i->subactionPaths + i->countSubactionPaths}});
    *a = (XrAction)g_fakeActions.back();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_DestroyAction(XrAction) { return XR_SUCCESS; }
XrResult XRAPI_CALL rt_DestroyActionSet(XrActionSet) { return XR_SUCCESS; }
XrResult XRAPI_CALL rt_SuggestInteractionProfileBindings(XrInstance, const XrInteractionProfileSuggestedBinding* s) {
    if (g_paths[s->interactionProfile] != "/interaction_profiles/oculus/touch_controller") return XR_SUCCESS;
    g_fakeBindings.clear();
    for (uint32_t i = 0; i < s->countSuggestedBindings; i++)
        g_fakeBindings.push_back({s->suggestedBindings[i].action, s->suggestedBindings[i].binding});
    return XR_SUCCESS;
}
std::vector<XrActionSet> g_attached;
XrResult XRAPI_CALL rt_CreateActionSet(XrInstance, const XrActionSetCreateInfo*, XrActionSet* s) {
    *s = (XrActionSet)(uintptr_t)0xB17;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_AttachSessionActionSets(XrSession, const XrSessionActionSetsAttachInfo* i) {
    g_attached.assign(i->actionSets, i->actionSets + i->countActionSets);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_SyncActions(XrSession, const XrActionsSyncInfo* i) {
    for (uint32_t k = 0; k < i->countActiveActionSets && !g_attached.empty(); k++)
        if (std::find(g_attached.begin(), g_attached.end(), i->activeActionSets[k].actionSet) == g_attached.end())
            return XR_ERROR_ACTIONSET_NOT_ATTACHED;
    g_lastSyncSets = i->countActiveActionSets;
    return g_focused ? XR_SUCCESS : XR_SESSION_NOT_FOCUSED;
}
XrResult XRAPI_CALL rt_GetCurrentInteractionProfile(XrSession, XrPath, XrInteractionProfileState* st) {
    return rt_StringToPath(XR_NULL_HANDLE, "/interaction_profiles/oculus/touch_controller", &st->interactionProfile);
}
XrVector2f g_thumb[2] = {};  // the real thumbsticks
bool fakeDown(const XrActionStateGetInfo* i) {
    for (auto& [a, p] : g_fakeBindings)
        if (a == i->action && (!i->subactionPath || g_paths[p].rfind(g_paths[i->subactionPath] + "/", 0) == 0) &&
            std::find(g_pressed.begin(), g_pressed.end(), g_paths[p]) != g_pressed.end())
            return true;
    return false;
}
XrResult XRAPI_CALL rt_GetActionStateBoolean(XrSession, const XrActionStateGetInfo* i, XrActionStateBoolean* st) {
    if (((FakeAction*)i->action)->type != XR_ACTION_TYPE_BOOLEAN_INPUT) return XR_ERROR_ACTION_TYPE_MISMATCH;
    st->isActive = g_focused;
    st->currentState = g_focused && fakeDown(i);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_GetActionStateFloat(XrSession, const XrActionStateGetInfo* i, XrActionStateFloat* st) {
    if (((FakeAction*)i->action)->type != XR_ACTION_TYPE_FLOAT_INPUT) return XR_ERROR_ACTION_TYPE_MISMATCH;
    st->isActive = g_focused;
    st->currentState = g_focused && fakeDown(i) ? 1.0f : 0.0f;
    for (auto& [act, p] : g_fakeBindings) {  // the real thumbsticks
        const std::string& in = g_paths[p];
        const size_t at = in.find("/input/thumbstick/");
        if (act != i->action || at == std::string::npos || in.substr(0, at) != g_paths[i->subactionPath]) continue;
        const XrVector2f& t = g_thumb[in.rfind("/user/hand/right", 0) == 0];
        if (in.ends_with("/x")) st->currentState = t.x;
        if (in.ends_with("/y")) st->currentState = t.y;
    }
    return XR_SUCCESS;
}

// BITXR_HARNESS_TILT: controllers that lean, for [tilt]. "stick": switched by touching the thumbstick.
XrQuaternionf quatMul(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
XrQuaternionf quatAbout(char axis, float deg) {
    const float s = std::sin(deg / 114.59156f), c = std::cos(deg / 114.59156f);
    return {axis == 'x' ? s : 0, axis == 'y' ? s : 0, axis == 'z' ? s : 0, c};
}
struct FakeSpace {
    int hand;
    XrQuaternionf offset;
};
std::vector<FakeSpace*> g_actionSpaces;
XrQuaternionf g_grip[2] = {{0, 0, 0, 1}, {0, 0, 0, 1}};  // where the grip poses point
bool g_tracked = true;
XrResult XRAPI_CALL rt_CreateActionSpace(XrSession, const XrActionSpaceCreateInfo* i, XrSpace* s) {
    g_spaces++;
    g_actionSpaces.push_back(new FakeSpace{g_paths[i->subactionPath] == "/user/hand/right", i->poseInActionSpace.orientation});
    *s = (XrSpace)g_actionSpaces.back();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_LocateSpace(XrSpace s, XrSpace, XrTime, XrSpaceLocation* l) {
    if (std::find(g_actionSpaces.begin(), g_actionSpaces.end(), (FakeSpace*)s) == g_actionSpaces.end()) return XR_ERROR_HANDLE_INVALID;
    const auto* f = (FakeSpace*)s;
    l->locationFlags = g_tracked ? XR_SPACE_LOCATION_ORIENTATION_VALID_BIT : 0;
    l->pose.orientation = quatMul(g_grip[f->hand], f->offset);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_GetActionStateVector2f(XrSession, const XrActionStateGetInfo* i, XrActionStateVector2f* st) {
    if (((FakeAction*)i->action)->type != XR_ACTION_TYPE_VECTOR2F_INPUT) return XR_ERROR_ACTION_TYPE_MISMATCH;
    st->isActive = g_focused;
    st->currentState = g_thumb[g_paths[i->subactionPath] == "/user/hand/right"];
    return XR_SUCCESS;
}

XrResult XRAPI_CALL rt_GetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
#define RT(f)                                                   \
    if (strcmp(name, "xr" #f) == 0) {                           \
        *fn = reinterpret_cast<PFN_xrVoidFunction>(rt_##f);     \
        return XR_SUCCESS;                                      \
    }
    RT(EnumerateViewConfigurationViews) RT(CreateSession) RT(DestroySession) RT(DestroyInstance)
    RT(CreateSwapchain) RT(DestroySwapchain) RT(EnumerateSwapchainImages) RT(AcquireSwapchainImage)
    RT(WaitSwapchainImage) RT(ReleaseSwapchainImage) RT(EndFrame) RT(GetInstanceProcAddr)
    RT(BeginFrame) RT(LocateViews) RT(WaitFrame) RT(EndSession)
    RT(EnumerateSwapchainFormats) RT(CreateReferenceSpace) RT(DestroySpace)
    RT(StringToPath) RT(PathToString) RT(CreateAction) RT(DestroyAction) RT(DestroyActionSet)
    RT(SuggestInteractionProfileBindings) RT(SyncActions) RT(GetCurrentInteractionProfile)
    RT(GetActionStateBoolean) RT(GetActionStateFloat) RT(GetActionStateVector2f)
    RT(CreateActionSpace) RT(LocateSpace) RT(CreateActionSet) RT(AttachSessionActionSets)
    if (getenv("BITXR_HARNESS_PANEL")) { RT(ConvertTimeToWin32PerformanceCounterKHR) }
#undef RT
    *fn = nullptr;
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}
XrResult XRAPI_CALL rt_CreateApiLayerInstance(const XrInstanceCreateInfo*, const XrApiLayerCreateInfo*,
                                              XrInstance* inst) {
    *inst = (XrInstance)(uintptr_t)0x1257;
    return XR_SUCCESS;
}

// ------------------------------------------------------------- helpers

// Zone plate plus a few hard edges: shows aliasing, ringing and blur clearly.
uint8_t pattern(int x, int y, int w, int h, int eye) {
    double cx = x - w / 2.0, cy = y - h / 2.0;
    double r2 = (cx * cx + cy * cy) / (w * 2.5);
    double v = 0.5 + 0.5 * std::cos(r2);
    if (std::abs(cx) < w * 0.1 && std::abs(cy - h * 0.25) < h * 0.05) v = eye ? 0.0 : 1.0;  // a solid block
    if (((x / 16) + (y / 16)) % 2 == 0 && y > h * 0.75) v = 1.0 - v;                     // checker band
    if (y >= h * 0.6 && y < h * 0.7) v = x % 37 == 0 ? 1.0 : 0.0;  // 1-pixel lines ("rivers") on black
    return (uint8_t)std::lround(std::clamp(v, 0.0, 1.0) * 255);
}

void fill(ID3D11Texture2D* tex, UINT slice, int x0, int y0, int w, int h, int eye) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    std::vector<uint32_t> px((size_t)w * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t v = pattern(x, y, w, h, eye);
            px[(size_t)y * w + x] = 0xff000000u | (v << 16) | (v << 8) | v;
        }
    D3D11_BOX box{(UINT)x0, (UINT)y0, 0, (UINT)(x0 + w), (UINT)(y0 + h), 1};
    g_ctx->UpdateSubresource(tex, D3D11CalcSubresource(0, slice, d.MipLevels), &box, px.data(), w * 4, 0);
}

std::vector<uint32_t> readback(ID3D11Texture2D* tex, UINT slice, int& w, int& h) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    w = d.Width;
    h = d.Height;
    d.ArraySize = 1;
    d.MipLevels = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    g_device->CreateTexture2D(&d, nullptr, &staging);
    D3D11_TEXTURE2D_DESC src;
    tex->GetDesc(&src);
    g_ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex, D3D11CalcSubresource(0, slice, src.MipLevels),
                                 nullptr);
    D3D11_MAPPED_SUBRESOURCE m;
    std::vector<uint32_t> out((size_t)w * h);
    if (SUCCEEDED(g_ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        for (int y = 0; y < h; y++) memcpy(&out[(size_t)y * w], (uint8_t*)m.pData + (size_t)y * m.RowPitch, w * 4);
        g_ctx->Unmap(staging.Get(), 0);
    }
    return out;
}

void writeBmp(const std::string& path, const std::vector<uint32_t>& px, int stride, int x0, int y0, int w, int h) {
    int rowBytes = (w * 3 + 3) & ~3;
    BITMAPFILEHEADER fh = {};
    BITMAPINFOHEADER ih = {};
    fh.bfType = 0x4d42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + rowBytes * h;
    ih.biSize = sizeof(ih);
    ih.biWidth = w;
    ih.biHeight = -h;
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    std::vector<uint8_t> row(rowBytes);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t p = px[(size_t)(y0 + y) * stride + x0 + x];  // RGBA8 in memory: R lowest byte
            row[x * 3 + 0] = (p >> 16) & 0xff;
            row[x * 3 + 1] = (p >> 8) & 0xff;
            row[x * 3 + 2] = p & 0xff;
        }
        fwrite(row.data(), rowBytes, 1, f);
    }
    fclose(f);
}

// ------------------------------------------------------------- test

int main(int argc, char** argv) {
    if (argc < 3) {
        printf("usage: %s <bitxr.dll> <out-dir> [double-wide]\n", argv[0]);
        return 2;
    }
    std::string outDir = argv[2];
    // Keep the layer's log out of %LOCALAPPDATA% so tests never clobber a real flight log.
    if (!getenv("BITXR_LOG")) SetEnvironmentVariableA("BITXR_LOG", (outDir + "\\bitxr.log").c_str());
    bool doubleWide = argc > 3 && strcmp(argv[3], "double-wide") == 0;
    // BITXR_HARNESS_TIMING: the layer reads a harness-written ini, which the
    // timing test switches to vrs_trace=3 and back while frames run.
    const std::string timingIni = outDir + "\\timing.ini";
    if (getenv("BITXR_HARNESS_PANEL")) SetEnvironmentVariableA("BITXR_FAKE_KEYS", "0");
    DeleteFileA((timingIni + ".keys").c_str());
    DeleteFileA((timingIni + ".ptt").c_str());  // the last run's push-to-talk settings
    // BITXR_HARNESS_DOWNSAMPLE: same ini with downsample=1; the test also
    // switches dump_frame on once.
    const bool downMode = getenv("BITXR_HARNESS_DOWNSAMPLE") != nullptr;
    // BITXR_HARNESS_BINOCULAR (with BITXR_HARNESS_VRS): writes the mask's
    // section to the ini live and checks the nose-side stretch in both eyes.
    const bool binoMode = getenv("BITXR_HARNESS_BINOCULAR") != nullptr;
    // BITXR_HARNESS_CYCLE (with BITXR_HARNESS_VRS): switches vrs_cycle on live.
    const bool cycleMode = getenv("BITXR_HARNESS_CYCLE") != nullptr;
    // BITXR_HARNESS_DLSS (with BITXR_HARNESS_SSAO): the scene and SSAO at 2/3 of
    // those sizes, as with an upscaler at Quality, and VRS on that scene.
    // BITXR_HARNESS_SSAO (with BITXR_HARNESS_VRS): [effects] ssao_foveate and
    // ssao_off on a DCS-style half-size SSAO pass, switched on live.
    const bool ssaoMode = getenv("BITXR_HARNESS_SSAO") != nullptr;
    bool iniVrs = true;  // vrs=, the geometry passes
    auto writeIni = [&](int trace, int dump = 0, bool binocular = false, const char* extra = "") {
        FILE* f = fopen(timingIni.c_str(), "w");
        fprintf(f, "[bitxr]\napps=*\nvrs=%d\nstats_interval_sec=1\nvrs_trace=%d\ndownsample=%d\ndump_frame=%d\n", iniVrs, trace,
                downMode ? 1 : 0, dump);
        fputs(extra, f);
        if (binocular) fprintf(f, "\n[mask.binocular]\nnear=0.35\n");
        fclose(f);
    };
    // BITXR_HARNESS_PTT: push-to-talk, without sending real keys.
    SetEnvironmentVariableA("BITXR_PTT_NAME", "Local\\BitXR_ptt_harness");
    SetEnvironmentVariableA("BITXR_PTT_NOKEY", "1");
    const std::string dcsDir = outDir + "\\dcs";  // its log and bindings
    SetEnvironmentVariableA("BITXR_DCS_DIR", dcsDir.c_str());
    // BITXR_HARNESS_PANEL: the stats panel, switched on and off live.
    if (getenv("BITXR_HARNESS_PANEL") || getenv("BITXR_HARNESS_PTT") || getenv("BITXR_HARNESS_TILT") || getenv("BITXR_HARNESS_TIMING") || downMode || binoMode || cycleMode || ssaoMode) {
        writeIni(0, 0, false, getenv("BITXR_HARNESS_TILT") ? (std::string("[tilt]\nleft=1\nright=1\nright_switch_button=a_press\n") + (*getenv("BITXR_HARNESS_TILT") == 's' ? "left_switch_button=thumbstick_touch\n" : "")).c_str() : "");
        SetEnvironmentVariableA("BITXR_CONFIG", timingIni.c_str());
    }
    printf("mode: %s\n", doubleWide ? "one double-wide swapchain" : "one swapchain per eye");

    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &g_device,
                                 nullptr, &g_ctx))) {
        printf("no D3D11 device\n");
        return 2;
    }

    HMODULE dll = LoadLibraryA(argv[1]);
    if (!dll) {
        printf("cannot load %s\n", argv[1]);
        return 2;
    }
    auto negotiate = (PFN_xrNegotiateLoaderApiLayerInterface)GetProcAddress(dll, "xrNegotiateLoaderApiLayerInterface");
    CHECK(negotiate, "negotiate export missing");
    if (!negotiate) return 1;

    XrNegotiateLoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION,
                             sizeof(XrNegotiateLoaderInfo), 1, 1, XR_MAKE_VERSION(1, 0, 0), XR_CURRENT_API_VERSION};
    XrNegotiateApiLayerRequest req{XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST, XR_API_LAYER_INFO_STRUCT_VERSION,
                                   sizeof(XrNegotiateApiLayerRequest)};
    CHECK(XR_SUCCEEDED(negotiate(&li, "XR_APILAYER_NIR_bitxr", &req)), "negotiate failed");

    XrApiLayerNextInfo next{XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO, XR_API_LAYER_NEXT_INFO_STRUCT_VERSION,
                            sizeof(XrApiLayerNextInfo)};
    strcpy_s(next.layerName, "XR_APILAYER_NIR_bitxr");
    next.nextGetInstanceProcAddr = rt_GetInstanceProcAddr;
    next.nextCreateApiLayerInstance = rt_CreateApiLayerInstance;
    XrApiLayerCreateInfo lci{XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO, XR_API_LAYER_CREATE_INFO_STRUCT_VERSION,
                             sizeof(XrApiLayerCreateInfo)};
    lci.nextInfo = &next;

    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
    const char* appName = getenv("BITXR_HARNESS_APP");  // a game other than DCS, for [games]
    strcpy_s(ici.applicationInfo.applicationName, appName ? appName : "DCS World");
    strcpy_s(ici.applicationInfo.engineName, "DCS");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    XrInstance instance;
    CHECK(XR_SUCCEEDED(req.createApiLayerInstance(&ici, &lci, &instance)), "create instance failed");

    auto gipa = req.getInstanceProcAddr;
#define GET(f)              \
    PFN_xr##f xr##f = nullptr; \
    gipa(instance, "xr" #f, (PFN_xrVoidFunction*)&xr##f);
    GET(EnumerateViewConfigurationViews) GET(CreateSession) GET(CreateSwapchain) GET(EnumerateSwapchainImages)
    GET(AcquireSwapchainImage) GET(WaitSwapchainImage) GET(ReleaseSwapchainImage) GET(EndFrame)
    GET(DestroySwapchain) GET(DestroySession) GET(DestroyInstance) GET(BeginFrame) GET(LocateViews)
    GET(WaitFrame)
#undef GET
    CHECK(xrEndFrame != rt_EndFrame, "layer did not hook xrEndFrame (app not matched?)");

    // 1. Recommended size is the runtime's, untouched.
    XrViewConfigurationView vcv[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t n = 0;
    xrEnumerateViewConfigurationViews(instance, 1, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, vcv);
    uint32_t w = vcv[0].recommendedImageRectWidth, h = vcv[0].recommendedImageRectHeight;
    printf("app sees recommended %ux%u (runtime %ux%u)\n", w, h, kRecW, kRecH);
    CHECK(w == kRecW && h == kRecH, "recommended size changed to %ux%u", w, h);
    // Simulate DCS pixel density: the app renders at PD x the recommended size.
    double pd = 1.0;
    if (const char* pe = getenv("BITXR_HARNESS_PD")) pd = atof(pe);
    uint32_t sw = (uint32_t)std::lround(w * pd), sh = (uint32_t)std::lround(h * pd);
    // BITXR_HARNESS_OVERLAY: the ini has vrs_debug=1, so the image should be tinted.
    bool expectOverlay = getenv("BITXR_HARNESS_OVERLAY") != nullptr;
    printf("app renders %ux%u (pd %.2f)%s\n", sw, sh, pd, expectOverlay ? ", expecting the VRS overlay" : "");

    // 2. Session + swapchains, as DCS would create them.
    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR, nullptr, g_device.Get()};
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO, &binding};
    XrSession session;
    xrCreateSession(instance, &sci, &session);

    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    ci.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    ci.sampleCount = 1;
    ci.width = doubleWide ? 2 * sw : sw;
    ci.height = sh;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    int numSc = doubleWide ? 1 : 2;
    XrSwapchain sc[2] = {};
    std::vector<ID3D11Texture2D*> scImages[2];
    for (int i = 0; i < numSc; i++) {
        CHECK(XR_SUCCEEDED(xrCreateSwapchain(session, &ci, &sc[i])), "create swapchain");
        uint32_t cnt = 0;
        xrEnumerateSwapchainImages(sc[i], 0, &cnt, nullptr);
        std::vector<XrSwapchainImageD3D11KHR> imgs(cnt, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        xrEnumerateSwapchainImages(sc[i], cnt, &cnt, (XrSwapchainImageBaseHeader*)imgs.data());
        for (auto& im : imgs) scImages[i].push_back(im.texture);
    }

    // 3. Render a frame: two frames actually, so the image index moves past 0.
    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                              {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    D3D11_VIEWPORT appVp = {1, 2, 3, 4, 0, 1};
    // BITXR_HARNESS_FRAMES runs more frames (e.g. to exercise the stats log); images are
    // filled only until every swapchain image has content.
    int frames = 2;
    if (const char* fe = getenv("BITXR_HARNESS_FRAMES")) frames = std::max(2, atoi(fe));
    if (downMode) frames = std::max(frames, 80);  // time for the live dump_frame switch
    {
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        XrView xv[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t nv = 0;
        xrLocateViews(session, &li, &vs, 2, &nv, xv);
    }
    // BITXR_HARNESS_PACING (with an ini that has [pacing] on=1 live=1): the
    // loop calls xrWaitFrame too, and the live block must show the frames and
    // the missed refreshes.
    const bool pacingMode = getenv("BITXR_HARNESS_PACING") != nullptr;
    if (pacingMode) frames = std::max(frames, getenv("BITXR_HARNESS_FRAMES") ? atoi(getenv("BITXR_HARNESS_FRAMES")) : 200);
    // BITXR_HARNESS_STALL: a 60 ms stall every 100 frames (a hitch in the app).
    const bool stall = getenv("BITXR_HARNESS_STALL") != nullptr;
    for (int frame = 0; frame < frames; frame++) {
        if (stall && frame % 100 == 50) Sleep(60);
        if (downMode && frame == 10) writeIni(0, 1);
        if (pacingMode && frame == 0) {  // later frames are waited for before the last one ends, as DCS does
            XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
            XrFrameState fs{XR_TYPE_FRAME_STATE};
            CHECK(XR_SUCCEEDED(xrWaitFrame(session, &fwi, &fs)), "xrWaitFrame failed");
        }
        const int64_t frameDisplay = g_lastDisplay;  // this frame's, before the next frame's wait
        XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
        xrBeginFrame(session, &fbi);
        if (pacingMode) {
            XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
            li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            li.displayTime = frameDisplay;
            XrViewState vs{XR_TYPE_VIEW_STATE};
            XrView xv[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
            uint32_t nv = 0;
            xrLocateViews(session, &li, &vs, 2, &nv, xv);
        }
        for (int eye = 0; eye < 2; eye++) {
            int s = doubleWide ? 0 : eye;
            if (eye == 0 || !doubleWide) {
                uint32_t idx;
                XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                xrAcquireSwapchainImage(sc[s], &ai, &idx);
                XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
                xrWaitSwapchainImage(sc[s], &wi);
                if (frame < 3) {
                    fill(scImages[s][idx], 0, 0, 0, sw, sh, doubleWide ? 0 : eye);
                    if (doubleWide) fill(scImages[s][idx], 0, sw, 0, sw, sh, 1);
                }
                XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                xrReleaseSwapchainImage(sc[s], &ri);
            }
            pv[eye].subImage.swapchain = sc[s];
            pv[eye].subImage.imageRect = {{doubleWide ? eye * (int)sw : 0, 0}, {(int)sw, (int)sh}};
            pv[eye].subImage.imageArrayIndex = 0;
        }
        XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        proj.viewCount = 2;
        proj.views = pv;
        const XrCompositionLayerBaseHeader* layers[] = {(const XrCompositionLayerBaseHeader*)&proj};
        XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
        fei.displayTime = frameDisplay;
        fei.layerCount = 1;
        fei.layers = layers;
        g_ctx->RSSetViewports(1, &appVp);
        if (pacingMode) {
            XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
            XrFrameState fs{XR_TYPE_FRAME_STATE};
            CHECK(XR_SUCCEEDED(xrWaitFrame(session, &fwi, &fs)), "xrWaitFrame failed");
        }
        CHECK(XR_SUCCEEDED(xrEndFrame(session, &fei)), "xrEndFrame failed");
        if (pacingMode) g_ctx->Flush();  // as a runtime's submit would
        if (frames > 2) Sleep(11);  // ~90 Hz pacing so stats windows hold a realistic frame count
    }
    if (pacingMode) {
        bitxr::PacingShared p{};
        bool got = false;
        if (HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, bitxr::kPacingShmName)) {
            if (auto* v = (const bitxr::PacingShared*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(bitxr::PacingShared))) {
                memcpy(&p, (const void*)v, sizeof(p));
                got = !(p.seq & 1) && p.version == 2;
                UnmapViewOfFile(v);
            }
            CloseHandle(m);
        }
        printf("pacing live: %u frames, %.0f Hz, %.1f fps, missed %u (total %llu of %llu frames), cpu %.2f/%.2f ms, "
               "gpu %.3f/%.3f ms, done %.2f/%.2f ms, display times %u\n",
               p.frames, p.refreshHz, p.fps, p.missed, (unsigned long long)p.missedTotal,
               (unsigned long long)p.framesTotal, p.cpuMs[0], p.cpuMs[1], p.gpuMs[0], p.gpuMs[1], p.doneMs[0],
               p.doneMs[1], p.haveDisplayTime);
        CHECK(got && p.frames > 50, "pacing: no live numbers");
        CHECK(p.missedTotal >= 3, "pacing: missed refreshes not counted");
        printf("pacing odd: %llu repeated, %llu other frame's time, %llu view time off, %llu uneven\n",
               (unsigned long long)p.oddTotal[0], (unsigned long long)p.oddTotal[1], (unsigned long long)p.oddTotal[2],
               (unsigned long long)p.oddTotal[3]);
        CHECK(!p.oddTotal[0] && !p.oddTotal[1] && !p.oddTotal[2], "pacing: odd frames counted in a clean run");
        CHECK(p.dropFrames >= 3 && std::isfinite(p.dropMs[2]), "pacing: frames before missed refreshes not collected");
        CHECK(p.haveGpu && std::isfinite(p.doneMs[0]), "pacing: no GPU times");
    }

    // 4. App state untouched.
    UINT nvp = 1;
    D3D11_VIEWPORT vpAfter{};
    g_ctx->RSGetViewports(&nvp, &vpAfter);
    CHECK(nvp == 1 && memcmp(&vpAfter, &appVp, sizeof(appVp)) == 0, "app viewport was clobbered");

    // 5-6 with downsampling: the app swapchains are unchanged, each eye went to a
    //    new runtime swapchain at downsample_scale x the recommended size, FOV
    //    unchanged, and every 1-pixel line survived (area-correct filter).
    const int tw = (int)std::lround(kRecW * 0.667), th = (int)std::lround(kRecH * 0.667);
    const bool expectDown = downMode && (int)sw > tw * 1.02 && (int)sh > th * 1.02;
    if (downMode && !expectDown) {
        CHECK(g_fakeSwapchains.size() == (size_t)numSc, "downsampled although the eye is not larger than the target");
        for (int eye = 0; eye < 2 && eye < (int)g_lastViews.size(); eye++)
            CHECK(g_lastViews[eye].subImage.swapchain == pv[eye].subImage.swapchain, "eye %d view was changed", eye);
        printf("downsample: eye %ux%u not larger than target %dx%d, passed through\n", sw, sh, tw, th);
    }
    if (expectDown) {
        CHECK(g_fakeSwapchains.size() == (size_t)numSc * 2, "expected %d output swapchains, have %zu", numSc,
              g_fakeSwapchains.size() - numSc);
        for (int i = 0; i < numSc; i++)
            CHECK(g_fakeSwapchains[i]->info.width == ci.width && g_fakeSwapchains[i]->info.usageFlags == ci.usageFlags,
                  "app swapchain create info was changed");
        for (int eye = 0; eye < 2 && eye < (int)g_lastViews.size(); eye++) {
            auto& v = g_lastViews[eye];
            auto& r = v.subImage.imageRect;
            printf("eye %d -> output %p rect (%d,%d %dx%d), target %dx%d\n", eye, (void*)v.subImage.swapchain,
                   r.offset.x, r.offset.y, r.extent.width, r.extent.height, tw, th);
            CHECK(v.subImage.swapchain != pv[eye].subImage.swapchain, "eye %d not redirected", eye);
            CHECK(r.extent.width == tw && r.extent.height == th, "eye %d rect is not the target size", eye);
            CHECK(memcmp(&v.fov, &pv[eye].fov, sizeof(XrFovf)) == 0, "eye %d FOV changed", eye);
            auto* out = (FakeSwapchain*)v.subImage.swapchain;
            uint32_t last = (out->next + (uint32_t)out->images.size() - 1) % (uint32_t)out->images.size();
            int ow, oh;
            auto px = readback(out->images[last].Get(), 0, ow, oh);
            // Every line in the "rivers" band must show up in the output.
            const double sx = double(tw) / sw;
            const int row = r.offset.y + (int)std::lround(sh * 0.65 * double(th) / sh);
            int lines = 0, missed = 0, minPeak = 255;
            for (int x = 0; x < (int)sw - 4; x += 37) {
                int c = (int)(x * sx), peak = 0;
                for (int dx = -2; dx <= 2; dx++) {
                    int ox = std::clamp(c + dx, 0, tw - 1) + r.offset.x;
                    peak = std::max(peak, (int)(px[(size_t)row * ow + ox] & 0xff));
                }
                lines++;
                missed += peak < 60;
                minPeak = std::min(minPeak, peak);
            }
            // Smooth area (the zone plate's centre): the average brightness is kept.
            double inSum = 0, outSum = 0;
            int nIn = 0, nOut = 0;
            for (int y = (int)(sh * 0.45); y < (int)(sh * 0.55); y++)
                for (int x = (int)(sw * 0.45); x < (int)(sw * 0.55); x++, nIn++) inSum += pattern(x, y, sw, sh, eye);
            for (int y = (int)(th * 0.45) + 1; y < (int)(th * 0.55) - 1; y++)
                for (int x = (int)(tw * 0.45) + 1; x < (int)(tw * 0.55) - 1; x++, nOut++)
                    outSum += px[(size_t)(y + r.offset.y) * ow + x + r.offset.x] & 0xff;
            double inMean = inSum / nIn, outMean = outSum / nOut;
            printf("eye %d: %d/%d thin lines kept (weakest peak %d), centre mean %.1f -> %.1f\n", eye, lines - missed,
                   lines, minPeak, inMean, outMean);
            CHECK(missed == 0, "eye %d: %d thin lines lost in downsampling", eye, missed);
            CHECK(std::abs(inMean - outMean) < 12, "eye %d: brightness changed by downsampling", eye);
            writeBmp(outDir + "\\eye" + std::to_string(eye) + "_downsampled.bmp", px, ow, r.offset.x, r.offset.y,
                     r.extent.width, r.extent.height);
        }
        // dump_frame was switched on during the run: two PNGs next to the log.
        Sleep(500);
        WIN32_FIND_DATAA fd;
        int pngs = 0;
        HANDLE fh = FindFirstFileA((outDir + "\\dump_*.png").c_str(), &fd);
        if (fh != INVALID_HANDLE_VALUE) {
            do {
                printf("dump: %s (%lu bytes)\n", fd.cFileName, fd.nFileSizeLow);
                pngs += fd.nFileSizeLow > 1000;
            } while (FindNextFileA(fh, &fd));
            FindClose(fh);
        }
        CHECK(pngs == 2, "expected 2 dump PNGs, found %d", pngs);
    }

    if (!downMode) {
    // 5. Swapchains were created as asked, and the frame went to the runtime as submitted.
    for (auto* fs : g_fakeSwapchains)
        CHECK(fs->info.usageFlags == ci.usageFlags && fs->info.width == ci.width && fs->info.height == ci.height,
              "swapchain create info was changed");
    CHECK(g_fakeSwapchains.size() == (size_t)numSc, "layer created %zu extra swapchains",
          g_fakeSwapchains.size() - numSc);
    CHECK(g_lastViews.size() == 2, "runtime got %zu views", g_lastViews.size());
    for (int eye = 0; eye < 2 && eye < (int)g_lastViews.size(); eye++) {
        auto& v = g_lastViews[eye];
        printf("eye %d -> swapchain %p rect (%d,%d %dx%d)\n", eye, (void*)v.subImage.swapchain,
               v.subImage.imageRect.offset.x, v.subImage.imageRect.offset.y, v.subImage.imageRect.extent.width,
               v.subImage.imageRect.extent.height);
        CHECK(v.subImage.swapchain == pv[eye].subImage.swapchain &&
                  memcmp(&v.subImage.imageRect, &pv[eye].subImage.imageRect, sizeof(XrRect2Di)) == 0,
              "eye %d view was changed", eye);
    }

    // 6. Pixels: identical to what the app rendered, or, with the overlay, the
    //    centre identical and the periphery tinted.
    for (int eye = 0; eye < 2 && eye < (int)g_lastViews.size(); eye++) {
        auto& v = g_lastViews[eye];
        auto* out = (FakeSwapchain*)v.subImage.swapchain;
        int ow, oh;
        // the most recently acquired image is the one before 'next'
        uint32_t last = (out->next + (uint32_t)out->images.size() - 1) % (uint32_t)out->images.size();
        auto px = readback(out->images[last].Get(), 0, ow, oh);
        int rx = v.subImage.imageRect.offset.x, rw = v.subImage.imageRect.extent.width,
            rh = v.subImage.imageRect.extent.height;

        auto diffIn = [&](int x0, int y0, int x1, int y1) {
            int changed = 0, cnt = 0;
            for (int y = y0; y < y1; y += 3)
                for (int x = x0; x < x1; x += 3) {
                    int ideal = pattern(x, y, (int)sw, (int)sh, eye);
                    uint32_t got = px[(size_t)y * ow + rx + x];
                    if ((got & 0xff) != (uint32_t)ideal || ((got >> 8) & 0xff) != (uint32_t)ideal) changed++;
                    cnt++;
                }
            return cnt ? double(changed) / cnt : 0.0;
        };
        double centre = diffIn(rw / 2 - 128, rh / 2 - 128, rw / 2 + 128, rh / 2 + 128);
        double corner = diffIn(0, 0, 256, 256);
        double whole = diffIn(0, 0, rw, rh);
        printf("eye %d: pixels changed: centre %.3f, corner %.3f, whole %.3f\n", eye, centre, corner, whole);
        if (expectOverlay) {
            CHECK(centre == 0.0, "eye %d: overlay touched the full-rate centre", eye);
            CHECK(corner > 0.9, "eye %d: corner not tinted by the overlay", eye);
        } else {
            CHECK(whole == 0.0, "eye %d: image was modified", eye);
        }

        writeBmp(outDir + "\\eye" + std::to_string(eye) + "_output_crop.bmp", px, ow, rx + rw / 2 - 256, rh / 2 - 256,
                 512, 512);
        if (getenv("BITXR_HARNESS_FULLBMP"))
            writeBmp(outDir + "\\eye" + std::to_string(eye) + "_output_full.bmp", px, ow, rx, 0, rw, rh);
    }
    {
        int iw, ih;
        uint32_t last = (((FakeSwapchain*)sc[0])->next + 2) % 3;
        auto in = readback(((FakeSwapchain*)sc[0])->images[last].Get(), 0, iw, ih);
        writeBmp(outDir + "\\eye0_input_crop.bmp", in, iw, sw / 2 - 171, sh / 2 - 171, 342, 342);
    }

    }  // !downMode

    // 7. VRS: render an eye-size pass the way DCS would and check that pixels
    //    are shaded per pixel in the centre and per 2x2 block in the corner.
    //    Skipped unless BITXR_HARNESS_VRS is set (needs an NVIDIA GPU with VRS).
    if (getenv("BITXR_HARNESS_VRS")) {
        const char* src = R"(
            float4 vs(uint id : SV_VertexID) : SV_Position {
                float2 uv = float2((id << 1) & 2, id & 2);
                return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
            }
            float h(float2 p, float k) { return frac(sin(dot(p, float2(12.9898, 78.233)) + k) * 43758.5453); }
            float4 ps(float4 pos : SV_Position) : SV_Target {
                return float4(h(pos.xy, 0), h(pos.xy, 1.7), h(pos.xy, 3.1), 1);
            })";
        ComPtr<ID3DBlob> vsb, psb, err;
        D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsb, &err);
        D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psb, &err);
        ComPtr<ID3D11VertexShader> tvs;
        ComPtr<ID3D11PixelShader> tps;
        g_device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &tvs);
        g_device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &tps);

        D3D11_TEXTURE2D_DESC td = {};
        td.Width = sw;
        td.Height = sh;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> rt, ds;
        g_device->CreateTexture2D(&td, nullptr, &rt);
        td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        g_device->CreateTexture2D(&td, nullptr, &ds);
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11DepthStencilView> dsv;
        g_device->CreateRenderTargetView(rt.Get(), nullptr, &rtv);
        g_device->CreateDepthStencilView(ds.Get(), nullptr, &dsv);

        auto drawPassTo = [&](ID3D11RenderTargetView* target, ID3D11Texture2D* targetTex, bool withDepth) {
            ID3D11RenderTargetView* r = target;
            g_ctx->OMSetRenderTargets(1, &r, withDepth ? dsv.Get() : nullptr);  // the hook sees this
            const float black[4] = {0, 0, 0, 0};
            g_ctx->ClearRenderTargetView(target, black);
            g_ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
            D3D11_VIEWPORT vp = {0, 0, (float)sw, (float)sh, 0, 1};
            g_ctx->RSSetViewports(1, &vp);
            g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_ctx->IASetInputLayout(nullptr);
            g_ctx->VSSetShader(tvs.Get(), nullptr, 0);
            g_ctx->PSSetShader(tps.Get(), nullptr, 0);
            g_ctx->Draw(3, 0);
            ID3D11RenderTargetView* none = nullptr;
            g_ctx->OMSetRenderTargets(1, &none, nullptr);  // and this turns VRS off again
            int rw, rh;
            return readback(targetTex, 0, rw, rh);
        };
        auto drawPass = [&](bool withDepth) { return drawPassTo(rtv.Get(), rt.Get(), withDepth); };
        // Fraction of horizontal / vertical neighbour pairs inside 2x2 blocks that are identical.
        auto sameness = [&](const std::vector<uint32_t>& px, int x0, int y0, int n, double& horiz, double& vert) {
            int hs = 0, vsame = 0, cnt = 0;
            for (int y = y0; y < y0 + n; y += 2)
                for (int x = x0; x < x0 + n; x += 2) {
                    hs += px[(size_t)y * sw + x] == px[(size_t)y * sw + x + 1];
                    vsame += px[(size_t)y * sw + x] == px[(size_t)(y + 1) * sw + x];
                    cnt++;
                }
            horiz = double(hs) / cnt;
            vert = double(vsame) / cnt;
        };

        auto px = drawPass(true);
        double ch, cv, kh, kv, mh, mv;
        // A target that isn't a swapchain image, first in the frame: treated as the
        // left eye, whose straight-ahead direction comes from the FOV rt_LocateViews
        // reports, with the ring centre the default 13 degrees below it.
        const double l = std::tan(0.95), r = std::tan(0.80), u = std::tan(0.85), dn = std::tan(0.90);
        const double ty = std::tan(13.0 * 3.14159265 / 180);  // ring centre: 13 degrees down
        const int ecx = (int)(sw * (l / (l + r))), ecy = (int)(sh * (u + ty) / (u + dn));
        sameness(px, (ecx - 32) & ~1, (ecy - 32) & ~1, 64, ch, cv);  // centre: 1x1
        sameness(px, 0, 0, 64, kh, kv);                              // top-left corner: far ring (2x2)
        // Mid ring (default 20..29 degrees), straight left of the centre at 25 degrees,
        // on the temple side (no nose stretch): 2x1 (horizontal pairs shared only).
        const int midPx = (int)(std::tan(25.0 * 3.14159265 / 180) * std::sqrt(1 + ty * ty) / (l + r) * sw);
        sameness(px, (ecx - midPx - 32) & ~1, (ecy - 32) & ~1, 64, mh, mv);
        printf("vrs centre  same h/v = %.2f/%.2f (expect 0/0)\n", ch, cv);
        printf("vrs mid-left same h/v = %.2f/%.2f (expect 1/0, 2x1)\n", mh, mv);
        printf("vrs corner  same h/v = %.2f/%.2f (expect 1/1, 2x2)\n", kh, kv);
        CHECK(ch < 0.05 && cv < 0.05, "centre is not full rate");
        CHECK(mh > 0.95 && mv < 0.05, "mid ring is not 2x1");
        CHECK(kh > 0.95 && kv > 0.95, "corner is not 2x2");

        px = drawPass(false);
        sameness(px, 0, 0, 64, kh, kv);
        printf("vrs no-depth corner same h/v = %.2f/%.2f (expect 0/0: pass skipped)\n", kh, kv);
        CHECK(kh < 0.05 && kv < 0.05, "VRS applied to a pass without depth");

        writeBmp(outDir + "\\vrs_corner.bmp", drawPass(true), sw, 0, 0, 256, 256);

        // DCS-style geometry pass: both eyes render into slice 0 of one eye-size
        // texture array, each eye with its own depth buffer. The depth buffer
        // tells the eyes apart: the second one gets the right eye's rings.
        {
            XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
            xrBeginFrame(session, &fbi);  // new frame: bind order starts over
            D3D11_TEXTURE2D_DESC ad = {};
            ad.Width = sw;
            ad.Height = sh;
            ad.MipLevels = 1;
            ad.ArraySize = 5;
            ad.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            ad.SampleDesc.Count = 1;
            ad.BindFlags = D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> arr, depthR;
            g_device->CreateTexture2D(&ad, nullptr, &arr);
            td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
            td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
            g_device->CreateTexture2D(&td, nullptr, &depthR);
            ComPtr<ID3D11DepthStencilView> dsvR;
            g_device->CreateDepthStencilView(depthR.Get(), nullptr, &dsvR);
            D3D11_RENDER_TARGET_VIEW_DESC sd = {};
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            sd.Texture2DArray.FirstArraySlice = 0;
            sd.Texture2DArray.ArraySize = 1;
            ComPtr<ID3D11RenderTargetView> sliceRtv;
            g_device->CreateRenderTargetView(arr.Get(), &sd, &sliceRtv);
            auto drawSlice = [&](ID3D11DepthStencilView* d) {
                ID3D11RenderTargetView* r = sliceRtv.Get();
                g_ctx->OMSetRenderTargets(1, &r, d);
                const float black[4] = {0, 0, 0, 0};
                g_ctx->ClearRenderTargetView(r, black);
                g_ctx->ClearDepthStencilView(d, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
                D3D11_VIEWPORT vp = {0, 0, (float)sw, (float)sh, 0, 1};
                g_ctx->RSSetViewports(1, &vp);
                g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                g_ctx->IASetInputLayout(nullptr);
                g_ctx->VSSetShader(tvs.Get(), nullptr, 0);
                g_ctx->PSSetShader(tps.Get(), nullptr, 0);
                g_ctx->Draw(3, 0);
                ID3D11RenderTargetView* none = nullptr;
                g_ctx->OMSetRenderTargets(1, &none, nullptr);
                int rw, rh;
                return readback(arr.Get(), 0, rw, rh);
            };
            const int mid = midPx;
            px = drawSlice(dsv.Get());  // left eye
            sameness(px, (ecx - 32) & ~1, (ecy - 32) & ~1, 64, ch, cv);
            sameness(px, (ecx - mid - 32) & ~1, (ecy - 32) & ~1, 64, mh, mv);
            printf("vrs array slice, left depth: centre %.2f/%.2f (expect 0/0), mid-left %.2f/%.2f (expect 1/0)\n", ch,
                   cv, mh, mv);
            CHECK(ch < 0.05 && cv < 0.05 && mh > 0.95 && mv < 0.05, "array slice: left eye rings wrong");
            px = drawSlice(dsvR.Get());  // right eye: other depth buffer
            const int rcx = (int)sw - ecx;
            sameness(px, (rcx - 32) & ~1, (ecy - 32) & ~1, 64, ch, cv);
            sameness(px, (rcx + mid - 32) & ~1, (ecy - 32) & ~1, 64, mh, mv);
            printf("vrs array slice, right depth: centre %.2f/%.2f (expect 0/0), mid-right %.2f/%.2f (expect 1/0)\n",
                   ch, cv, mh, mv);
            CHECK(ch < 0.05 && cv < 0.05 && mh > 0.95 && mv < 0.05, "array slice: right eye rings wrong");
        }

        // Rendering straight into the right eye's swapchain image: the hook knows
        // that image is the right eye, so the rings are centred on the right eye's
        // (mirrored) centre.
        if (!doubleWide) {
            D3D11_RENDER_TARGET_VIEW_DESC rd = {};
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            ComPtr<ID3D11RenderTargetView> rightRtv;
            g_device->CreateRenderTargetView(scImages[1][0], &rd, &rightRtv);
            px = drawPassTo(rightRtv.Get(), scImages[1][0], true);
            const int rcx = (int)sw - ecx;
            sameness(px, (rcx - 32) & ~1, (ecy - 32) & ~1, 64, ch, cv);
            sameness(px, (rcx + midPx - 32) & ~1, (ecy - 32) & ~1, 64, mh, mv);
            printf("vrs right-eye image: centre same h/v = %.2f/%.2f (expect 0/0), mid-right %.2f/%.2f (expect 0/1)\n",
                   ch, cv, mh, mv);
            CHECK(ch < 0.05 && cv < 0.05, "right eye: centre is not full rate");
            CHECK(mh > 0.95 && mv < 0.05, "right eye: mid ring is not 2x1");
        }

        // Eye by drawing order (DCS with MSAA): left eye passes, the left
        // swapchain image written, then right eye passes, all with the same
        // colour and depth buffers, so only the order tells the eyes apart.
        // The first frame shows the order; in the second, a pass after the left
        // image must get the right eye's rings. Probe: 530 px (at PD 1) left of the right
        // eye's centre is on its nose side, inside its 1x1 region (18 degrees
        // after the nose stretch), but on the left eye's temple side in its far
        // ring (37 degrees).
        if (!doubleWide) {
            D3D11_RENDER_TARGET_VIEW_DESC rd = {};
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            ComPtr<ID3D11RenderTargetView> leftImg, rightImg;
            g_device->CreateRenderTargetView(scImages[0][0], &rd, &leftImg);
            g_device->CreateRenderTargetView(scImages[1][0], &rd, &rightImg);
            auto bindOnly = [&](ID3D11RenderTargetView* v) {
                g_ctx->OMSetRenderTargets(1, &v, nullptr);
                ID3D11RenderTargetView* none = nullptr;
                g_ctx->OMSetRenderTargets(1, &none, nullptr);
            };
            const int rcx = (int)sw - ecx;
            const int probe = (int)(530.0 * sw / kRecW);  // 530 px at PD 1, scaled
            double ph, pv2, lh, lv;
            for (int f = 0; f < 2; f++) {
                XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                xrBeginFrame(session, &fbi);
                px = drawPass(true);  // left eye pass
                sameness(px, (rcx - probe - 16) & ~1, (ecy - 16) & ~1, 32, lh, lv);
                bindOnly(leftImg.Get());
                px = drawPass(true);  // right eye pass: same buffers
                sameness(px, (rcx - probe - 16) & ~1, (ecy - 16) & ~1, 32, ph, pv2);
                bindOnly(rightImg.Get());
                XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
                xrEndFrame(session, &fei);
            }
            printf("vrs drawing order: probe in left pass %.2f/%.2f (expect 1/1), in right pass %.2f/%.2f (expect 0/0)\n",
                   lh, lv, ph, pv2);
            CHECK(lh > 0.95 && lv > 0.95, "drawing order: left pass did not get the left eye's rings");
            CHECK(ph < 0.05 && pv2 < 0.05, "drawing order: pass after the left image did not get the right eye's rings");
        }

        // SSAO as DCS draws it: [R8 + R16F] at half the eye size, no depth buffer,
        // viewport set after the bind. ssao_foveate: full rate in the eye mask's
        // full-rate area, 1x2 in the mid ring, then coarser. ssao_off: the
        // draw shades nothing, the R8 target ends up white (no occlusion) and the
        // app's viewport is back once the next pass is bound.
        if (ssaoMode && !doubleWide) {
            const bool dlss = getenv("BITXR_HARNESS_DLSS") != nullptr;
            const int cw = dlss ? (int)sw * 2 / 3 : (int)sw, chh = dlss ? (int)sh * 2 / 3 + 8 : (int)sh;  // the scene
            const double k = (double)cw / sw;
            const int scx = (int)(ecx * k), scy = (int)(ecy * k), smid = (int)(midPx * k);  // centre, mid ring
            const int hw = cw / 2, hh = chh / 2;
            // DCS's geometry pass: five RG8 targets and a depth buffer.
            ComPtr<ID3D11RenderTargetView> gRtv[5];
            ComPtr<ID3D11DepthStencilView> gDsv;
            if (dlss) {
                D3D11_TEXTURE2D_DESC gd = {};
                gd.Width = cw;
                gd.Height = chh;
                gd.MipLevels = 1;
                gd.ArraySize = 5;
                gd.Format = DXGI_FORMAT_R8G8_UNORM;
                gd.SampleDesc.Count = 1;
                gd.BindFlags = D3D11_BIND_RENDER_TARGET;
                ComPtr<ID3D11Texture2D> gTex, gDepth;
                g_device->CreateTexture2D(&gd, nullptr, &gTex);
                for (UINT i = 0; i < 5; i++) {
                    D3D11_RENDER_TARGET_VIEW_DESC gv = {};
                    gv.Format = gd.Format;
                    gv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
                    gv.Texture2DArray.FirstArraySlice = i;
                    gv.Texture2DArray.ArraySize = 1;
                    g_device->CreateRenderTargetView(gTex.Get(), &gv, &gRtv[i]);
                }
                gd.ArraySize = 1;
                gd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
                gd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
                g_device->CreateTexture2D(&gd, nullptr, &gDepth);
                g_device->CreateDepthStencilView(gDepth.Get(), nullptr, &gDsv);
            }
            auto eyePass = [&]() {
                if (!dlss) {
                    drawPass(true);
                    return;
                }
                ID3D11RenderTargetView* r[5];
                for (int i = 0; i < 5; i++) r[i] = gRtv[i].Get();
                g_ctx->OMSetRenderTargets(5, r, gDsv.Get());
                ID3D11RenderTargetView* none = nullptr;
                g_ctx->OMSetRenderTargets(1, &none, nullptr);
                g_ctx->Flush();  // send the last frame's timing queries off, as an app's own frame would (drawPass reads back)
            };
            const char* ssrc = R"(
                float4 vs(uint id : SV_VertexID) : SV_Position {
                    float2 uv = float2((id << 1) & 2, id & 2);
                    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
                }
                struct O { float ao : SV_Target0; float d : SV_Target1; };
                O ps(float4 pos : SV_Position) {
                    O o;
                    o.ao = frac(sin(dot(pos.xy, float2(12.9898, 78.233))) * 43758.5453);
                    o.d = o.ao;
                    return o;
                })";
            ComPtr<ID3DBlob> sv, sp, se;
            D3DCompile(ssrc, strlen(ssrc), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &sv, &se);
            D3DCompile(ssrc, strlen(ssrc), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &sp, &se);
            ComPtr<ID3D11VertexShader> svs;
            ComPtr<ID3D11PixelShader> sps;
            g_device->CreateVertexShader(sv->GetBufferPointer(), sv->GetBufferSize(), nullptr, &svs);
            g_device->CreatePixelShader(sp->GetBufferPointer(), sp->GetBufferSize(), nullptr, &sps);
            D3D11_TEXTURE2D_DESC hd = {};
            hd.Width = hw;
            hd.Height = hh;
            hd.MipLevels = 1;
            hd.ArraySize = 1;
            hd.Format = DXGI_FORMAT_R8_UNORM;
            hd.SampleDesc.Count = 1;
            hd.BindFlags = D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> aoTex, dTex, stage;
            g_device->CreateTexture2D(&hd, nullptr, &aoTex);
            hd.Format = DXGI_FORMAT_R16_FLOAT;
            g_device->CreateTexture2D(&hd, nullptr, &dTex);
            hd.Format = DXGI_FORMAT_R8_UNORM;
            hd.BindFlags = 0;
            hd.Usage = D3D11_USAGE_STAGING;
            hd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            g_device->CreateTexture2D(&hd, nullptr, &stage);
            ComPtr<ID3D11RenderTargetView> aoRtv, dRtv;
            g_device->CreateRenderTargetView(aoTex.Get(), nullptr, &aoRtv);
            g_device->CreateRenderTargetView(dTex.Get(), nullptr, &dRtv);
            const D3D11_VIEWPORT hvp = {0, 0, (float)hw, (float)hh, 0, 1};
            auto ssaoDraw = [&]() {
                ID3D11RenderTargetView* r[2] = {aoRtv.Get(), dRtv.Get()};
                g_ctx->OMSetRenderTargets(2, r, nullptr);
                g_ctx->RSSetViewports(1, &hvp);
                g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                g_ctx->IASetInputLayout(nullptr);
                g_ctx->VSSetShader(svs.Get(), nullptr, 0);
                g_ctx->PSSetShader(sps.Get(), nullptr, 0);
                for (int i = 0; i < 8; i++) g_ctx->Draw(3, 0);  // some GPU time for adaptive's pass timing
                ID3D11RenderTargetView* none = nullptr;
                g_ctx->OMSetRenderTargets(1, &none, nullptr);
            };
            auto ssaoPass = [&]() {
                ssaoDraw();
                std::vector<uint8_t> out((size_t)hw * hh);
                g_ctx->CopyResource(stage.Get(), aoTex.Get());
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(g_ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    for (int y = 0; y < hh; y++) memcpy(&out[(size_t)y * hw], (uint8_t*)m.pData + (size_t)y * m.RowPitch, hw);
                    g_ctx->Unmap(stage.Get(), 0);
                }
                return out;
            };
            auto same8 = [&](const std::vector<uint8_t>& p, int x0, int y0, int n, double& horiz, double& vert) {
                x0 = std::clamp(x0, 0, hw - n - 1) & ~1;
                y0 = std::clamp(y0, 0, hh - n - 1) & ~1;
                int hs = 0, vsm = 0, cnt = 0;
                for (int y = y0; y < y0 + n; y += 2)
                    for (int x = x0; x < x0 + n; x += 2) {
                        hs += p[(size_t)y * hw + x] == p[(size_t)y * hw + x + 1];
                        vsm += p[(size_t)y * hw + x] == p[(size_t)(y + 1) * hw + x];
                        cnt++;
                    }
                horiz = double(hs) / cnt;
                vert = double(vsm) / cnt;
            };
            auto settle = [&](const char* extra, int trace = 0) {
                writeIni(trace, 0, false, extra);
                for (int i = 0; i < 12; i++) {
                    Sleep(100);
                    XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                    xrBeginFrame(session, &fbi);
                    XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
                    xrEndFrame(session, &fei);
                }
                XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                xrBeginFrame(session, &fbi);
            };
            auto endFrame = [&]() {
                XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
                xrEndFrame(session, &fei);
            };
            double sch, scv, smh, smv, skh, skv;
            // Stock: full rate everywhere.
            settle("[effects]\nssao_foveate=0\nwater_foveate=0\nadaptive=0\n");
            auto sp0 = ssaoPass();
            same8(sp0, 0, 0, 32, skh, skv);
            printf("ssao stock: corner %.2f/%.2f (expect 0/0)\n", skh, skv);
            CHECK(skh < 0.05 && skv < 0.05, "ssao: stock pass got VRS");
            endFrame();
            // Foveated.
            settle("[effects]\nssao_foveate=1\nadaptive=0\n");
            eyePass();  // as in DCS, an eye pass first: it tells which eye the SSAO pass is for
            auto sp1 = ssaoPass();
            same8(sp1, scx / 2 - 16, scy / 2 - 16, 32, sch, scv);
            same8(sp1, (scx - smid) / 2 - 16, scy / 2 - 16, 32, smh, smv);
            same8(sp1, 0, 0, 32, skh, skv);
            // Share of 4x4 blocks whose 16 pixels are all the same (4x4 rate).
            auto uniform4 = [&](const std::vector<uint8_t>& p, int x0, int y0, int n) {
                x0 = std::clamp(x0, 0, hw - n - 1) & ~3;
                y0 = std::clamp(y0, 0, hh - n - 1) & ~3;
                int same = 0, cnt = 0;
                for (int y = y0; y < y0 + n; y += 4)
                    for (int x = x0; x < x0 + n; x += 4) {
                        bool all = true;
                        for (int j = 0; j < 16; j++)
                            all = all && p[(size_t)(y + j / 4) * hw + x + j % 4] == p[(size_t)y * hw + x];
                        same += all;
                        cnt++;
                    }
                return double(same) / cnt;
            };
            const double mid4 = uniform4(sp1, (scx - smid) / 2 - 16, scy / 2 - 16, 32), corner4 = uniform4(sp1, 0, 0, 32);
            printf("ssao foveated: centre %.2f/%.2f (expect 0/0), mid-left %.2f/%.2f (expect 0/1) 4x4 %.2f (expect 0), "
                   "corner 4x4 %.2f (expect 1)\n", sch, scv, smh, smv, mid4, corner4);
            CHECK(sch < 0.05 && scv < 0.05, "ssao foveated: centre is not full rate");
            CHECK(smh < 0.05 && smv > 0.95 && mid4 < 0.05, "ssao foveated: mid ring is not 1x2");
            CHECK(skh > 0.95 && skv > 0.95 && corner4 > 0.95, "ssao foveated: corner is not 4x4");
            endFrame();
            // Adaptive, with a fake GPU load: 99% steps foveated SSAO down (centre
            // 2x2, mid 4x4); still 99% a second later skips SSAO (stage 2, the AO
            // target cleared to white); at 60% both come back.
            auto adaptiveFrames = [&](int ms) {  // frames for ms of wall time
                for (const ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < (ULONGLONG)ms;) {
                    XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                    xrBeginFrame(session, &fbi);
                    eyePass();
                    ssaoDraw();
                    endFrame();
                    Sleep(50);
                }
                XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                xrBeginFrame(session, &fbi);
                eyePass();
            };
            auto centreRate = [&](double& h, double& v) {
                auto p = ssaoPass();
                same8(p, scx / 2 - 16, scy / 2 - 16, 32, h, v);
                return p;
            };
            SetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", "99");
            settle("[effects]\nssao_foveate=1\nadaptive=1\nadaptive_load_high=95\nadaptive_load_low=90\nadaptive_quiet_sec=0.5\n");
            endFrame();
            adaptiveFrames(1500);
            double ach, acv;
            auto sp3 = centreRate(ach, acv);
            const double ac4 = uniform4(sp3, scx / 2 - 16, scy / 2 - 16, 32);
            const double am4 = uniform4(sp3, (scx - smid) / 2 - 16, scy / 2 - 16, 32);
            double amh, amv;
            same8(sp3, (scx - smid) / 2 - 16, scy / 2 - 16, 32, amh, amv);
            printf("ssao adaptive, load 99%%: centre %.2f/%.2f 4x4 %.2f (expect 0/1, 0), mid 2x2 %.2f 4x4 %.2f (expect 1, 0)\n",
                   ach, acv, ac4, std::min(amh, amv), am4);
            CHECK(ach < 0.05 && acv > 0.95 && ac4 < 0.05, "ssao adaptive: centre did not step down to 1x2");
            CHECK(amh > 0.95 && amv > 0.95 && am4 < 0.05, "ssao adaptive: mid ring did not step down to 2x2");
            endFrame();
            adaptiveFrames(2000);  // still 99%: stage 2
            {
                auto sp4 = ssaoPass();
                size_t w4 = 0;
                for (uint8_t v : sp4) w4 += v == 255;
                printf("ssao adaptive, load 99%% for 3 s: %.4f of the AO target white (expect 1, SSAO skipped)\n",
                       double(w4) / sp4.size());
                CHECK(w4 == sp4.size(), "ssao adaptive: stage 2 did not skip SSAO");
            }
            endFrame();
            SetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", "60");
            adaptiveFrames(5000);  // SSAO back after ~2 s, full rate ~2 s later
            for (int i = 0; i < 2; i++) {  // and just as fast when the load jumps up and down
                endFrame();
                SetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", "99");
                adaptiveFrames(3500);
                endFrame();
                SetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", "60");
                adaptiveFrames(5000);
            }
            centreRate(ach, acv);
            printf("ssao adaptive, load 60%%: centre %.2f/%.2f (expect 0/0)\n", ach, acv);
            CHECK(ach < 0.05 && acv < 0.05, "ssao adaptive: centre did not go back to full rate");
            endFrame();
            // With VRS off for the geometry passes (vrs=0), adaptive still works.
            iniVrs = false;
            SetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", "99");
            settle("[effects]\nssao_foveate=1\nadaptive=1\nadaptive_load_high=95\nadaptive_load_low=90\nadaptive_ssao_off=0\n");
            endFrame();
            adaptiveFrames(1500);
            centreRate(ach, acv);
            printf("ssao adaptive, vrs=0, load 99%%: centre %.2f/%.2f (expect 0/1)\n", ach, acv);
            CHECK(ach < 0.05 && acv > 0.95, "ssao adaptive: did nothing with vrs=0");
            endFrame();
            // The perf_ rates, changed while stepped down: full rate in the centre, 2x4
            // in the mid ring (2 wide, 4 high: 1x4 columns alike in pairs, 4x4 not).
            settle("[effects]\nssao_foveate=1\nadaptive=1\nadaptive_load_high=95\nadaptive_load_low=90\nadaptive_ssao_off=0\n"
                   "perf_inner_rate=1x1\nperf_mid_rate=2x4\n");
            endFrame();
            adaptiveFrames(1500);
            {
                auto sp5 = centreRate(ach, acv);
                const int x0 = std::clamp((scx - smid) / 2 - 16, 0, hw - 33) & ~3;
                const int y0 = std::clamp(scy / 2 - 16, 0, hh - 33) & ~3;
                int same = 0, cnt = 0;
                for (int y = y0; y < y0 + 32; y += 4)
                    for (int x = x0; x < x0 + 32; x += 2, cnt++) {
                        bool all = true;
                        for (int j = 0; j < 8; j++)
                            all = all && sp5[(size_t)(y + j / 2) * hw + x + j % 2] == sp5[(size_t)y * hw + x];
                        same += all;
                    }
                const double m24 = double(same) / cnt, m44 = uniform4(sp5, x0, y0, 32);
                printf("ssao adaptive, perf 1x1/2x4: centre %.2f/%.2f (expect 0/0), mid 2x4 %.2f (expect 1) 4x4 %.2f (expect 0)\n",
                       ach, acv, m24, m44);
                CHECK(ach < 0.05 && acv < 0.05, "ssao adaptive: perf_inner_rate=1x1 not used");
                CHECK(m24 > 0.95 && m44 < 0.05, "ssao adaptive: perf_mid_rate=2x4 not used");
            }
            endFrame();
            // perf_force: stepped down with Adaptive off or with a low load, and back.
            SetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", "60");
            for (const char* ini : {"adaptive=0\nperf_force=1\n", "adaptive=1\nperf_force=1\n", "adaptive=1\nperf_force=0\n"}) {
                settle((std::string("[effects]\nssao_foveate=1\n") + ini).c_str());
                endFrame();
                adaptiveFrames(700);
                centreRate(ach, acv);
                const double want = strstr(ini, "force=1") ? 1 : 0;
                printf("ssao perf_force=%.0f, %.10s, load 60%%: centre %.2f/%.2f (expect 0/%.0f)\n", want, ini, ach, acv, want);
                CHECK(ach < 0.05 && std::abs(acv - want) < 0.05, "ssao perf_force: wrong rate in the centre");
                endFrame();
            }
            iniVrs = true;
            SetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", nullptr);
            // Off (wins over foveated).
            settle("[effects]\nssao_foveate=1\nssao_off=1\n");
            auto sp2 = ssaoPass();
            size_t white = 0;
            for (uint8_t v : sp2) white += v == 255;
            D3D11_VIEWPORT back[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
            UINT nb = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            g_ctx->RSGetViewports(&nb, back);
            const bool vpBack = nb == 1 && back[0].Width == hvp.Width && back[0].Height == hvp.Height;
            printf("ssao off: %.4f of the AO target white (expect 1), app viewport back %d (expect 1)\n",
                   double(white) / sp2.size(), vpBack);
            CHECK(white == sp2.size(), "ssao off: AO target not all white");
            CHECK(vpBack, "ssao off: the app's viewport was not restored");
            endFrame();

            // "X" as DCS draws it: one [RGBA16F] target at 2/3 of the eye size,
            // no depth, after an eye pass (which tells the eye).
            const int xw = (int)sw * 2 / 3, xh = (int)sh * 2 / 3;  // with DLSS too
            D3D11_TEXTURE2D_DESC xd = {};
            xd.Width = xw;
            xd.Height = xh;
            xd.MipLevels = 1;
            xd.ArraySize = 1;
            xd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            xd.SampleDesc.Count = 1;
            xd.BindFlags = D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> xTex, xStage;
            g_device->CreateTexture2D(&xd, nullptr, &xTex);
            xd.BindFlags = 0;
            xd.Usage = D3D11_USAGE_STAGING;
            xd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            g_device->CreateTexture2D(&xd, nullptr, &xStage);
            ComPtr<ID3D11RenderTargetView> xRtv;
            g_device->CreateRenderTargetView(xTex.Get(), nullptr, &xRtv);
            // Red channel of each pixel (raw half-float bits).
            auto xFrame = [&]() {
                eyePass();  // eye pass first
                ID3D11RenderTargetView* r = xRtv.Get();
                g_ctx->OMSetRenderTargets(1, &r, nullptr);
                const float grey[4] = {0.5f, 0.5f, 0.5f, 1};
                g_ctx->ClearRenderTargetView(r, grey);
                D3D11_VIEWPORT vp = {0, 0, (float)xw, (float)xh, 0, 1};
                g_ctx->RSSetViewports(1, &vp);
                g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                g_ctx->IASetInputLayout(nullptr);
                g_ctx->VSSetShader(svs.Get(), nullptr, 0);
                g_ctx->PSSetShader(sps.Get(), nullptr, 0);
                g_ctx->Draw(3, 0);
                ID3D11RenderTargetView* none = nullptr;
                g_ctx->OMSetRenderTargets(1, &none, nullptr);
                std::vector<uint16_t> out((size_t)xw * xh);
                g_ctx->CopyResource(xStage.Get(), xTex.Get());
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(g_ctx->Map(xStage.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    for (int y = 0; y < xh; y++)
                        for (int x = 0; x < xw; x++)
                            out[(size_t)y * xw + x] = ((uint16_t*)((uint8_t*)m.pData + (size_t)y * m.RowPitch))[x * 4];
                    g_ctx->Unmap(xStage.Get(), 0);
                }
                return out;
            };
            auto sameX = [&](const std::vector<uint16_t>& p, int x0, int y0, int n, double& horiz, double& vert) {
                x0 = std::clamp(x0, 0, xw - n - 1) & ~1;
                y0 = std::clamp(y0, 0, xh - n - 1) & ~1;
                int hs = 0, vsm = 0, cnt = 0;
                for (int y = y0; y < y0 + n; y += 2)
                    for (int x = x0; x < x0 + n; x += 2) {
                        hs += p[(size_t)y * xw + x] == p[(size_t)y * xw + x + 1];
                        vsm += p[(size_t)y * xw + x] == p[(size_t)(y + 1) * xw + x];
                        cnt++;
                    }
                horiz = double(hs) / cnt;
                vert = double(vsm) / cnt;
            };
            settle("[effects]\nwater_foveate=1\nadaptive=0\n");
            auto x1 = xFrame();
            sameX(x1, ecx * 2 / 3 - 16, ecy * 2 / 3 - 16, 32, sch, scv);
            sameX(x1, 0, 0, 32, skh, skv);
            printf("x foveated: centre %.2f/%.2f (expect 0/0), corner %.2f/%.2f (expect 1/1)\n", sch, scv, skh, skv);
            CHECK(sch < 0.05 && scv < 0.05, "x foveated: centre is not full rate");
            CHECK(skh > 0.95 && skv > 0.95, "x foveated: corner is not coarse");
            endFrame();
            if (dlss) {  // a pass of the scene's size is 2/3 of the eye here, but not water
                settle("[effects]\nwater_foveate=1\nadaptive=0\n");
                eyePass();
                D3D11_TEXTURE2D_DESC fd = {};
                fd.Width = cw;
                fd.Height = chh;
                fd.MipLevels = 1;
                fd.ArraySize = 1;
                fd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                fd.SampleDesc.Count = 1;
                fd.BindFlags = D3D11_BIND_RENDER_TARGET;
                ComPtr<ID3D11Texture2D> fTex, fStage;
                ComPtr<ID3D11RenderTargetView> fRtv;
                g_device->CreateTexture2D(&fd, nullptr, &fTex);
                g_device->CreateRenderTargetView(fTex.Get(), nullptr, &fRtv);
                fd.BindFlags = 0;
                fd.Usage = D3D11_USAGE_STAGING;
                fd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                g_device->CreateTexture2D(&fd, nullptr, &fStage);
                ID3D11RenderTargetView* r = fRtv.Get();
                g_ctx->OMSetRenderTargets(1, &r, nullptr);
                D3D11_VIEWPORT vp = {0, 0, (float)cw, (float)chh, 0, 1};
                g_ctx->RSSetViewports(1, &vp);
                g_ctx->VSSetShader(svs.Get(), nullptr, 0);
                g_ctx->PSSetShader(sps.Get(), nullptr, 0);
                g_ctx->Draw(3, 0);
                ID3D11RenderTargetView* none = nullptr;
                g_ctx->OMSetRenderTargets(1, &none, nullptr);
                g_ctx->CopyResource(fStage.Get(), fTex.Get());
                int same = 0;
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(g_ctx->Map(fStage.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    const uint16_t* p = (const uint16_t*)m.pData;
                    for (int x = 0; x < 64; x += 2) same += p[x * 4] == p[(x + 1) * 4];
                    g_ctx->Unmap(fStage.Get(), 0);
                }
                printf("dlss: scene-size pass corner, %d of 32 pairs the same (expect 0: not taken for water)\n", same);
                CHECK(same < 3, "dlss: a scene-size pass was taken for water");
                // The geometry pass itself: the rings at the scene's size.
                ID3D11RenderTargetView* g[5];
                for (int i = 0; i < 5; i++) g[i] = gRtv[i].Get();
                g_ctx->OMSetRenderTargets(5, g, gDsv.Get());
                g_ctx->ClearDepthStencilView(gDsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
                g_ctx->RSSetViewports(1, &vp);
                g_ctx->VSSetShader(tvs.Get(), nullptr, 0);
                g_ctx->PSSetShader(tps.Get(), nullptr, 0);
                g_ctx->Draw(3, 0);
                g_ctx->OMSetRenderTargets(1, &none, nullptr);
                fd.Format = DXGI_FORMAT_R8G8_UNORM;
                ComPtr<ID3D11Texture2D> gStage;
                g_device->CreateTexture2D(&fd, nullptr, &gStage);
                ComPtr<ID3D11Resource> gRes;
                gRtv[0]->GetResource(&gRes);
                g_ctx->CopySubresourceRegion(gStage.Get(), 0, 0, 0, 0, gRes.Get(), 0, nullptr);
                int gc = 0, gk = 0, g4 = 0;
                if (SUCCEEDED(g_ctx->Map(gStage.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    auto row = [&](int y) { return (const uint16_t*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch); };
                    for (int x = 0; x < 64; x += 2) {
                        const int cx = (scx & ~1) + x - 32;
                        gk += row(0)[x] == row(0)[x + 1] && row(0)[x] == row(1)[x];
                        g4 += x % 4 == 0 && row(0)[x] == row(0)[x + 2];
                        gc += row(scy & ~1)[cx] == row(scy & ~1)[cx + 1];
                    }
                    g_ctx->Unmap(gStage.Get(), 0);
                }
                printf("dlss: geometry pass, pairs the same at the centre %d (expect 0), 2x2 in the corner %d (expect 32), "
                       "4x4 there %d of 16 (expect 0)\n", gc, gk, g4);
                CHECK(gc < 3, "dlss: geometry centre is not full rate");
                CHECK(gk == 32, "dlss: geometry corner is not coarse");
                CHECK(g4 < 3, "dlss: geometry corner is coarser than 2x2");
                endFrame();
            }
            settle("[effects]\nwater_off=1\n");
            auto x3 = xFrame();
            size_t black = 0;
            for (uint16_t v : x3) black += v == 0;
            printf("x off: %.4f of the target black (expect 1); first %04x, centre %04x\n", double(black) / x3.size(),
                   x3[0], x3[x3.size() / 2]);
            CHECK(black == x3.size(), "x off: target not all black");
            endFrame();
            // SSLR: the half-size RGBA8 passes after the geometry's slice 2 are
            // skipped; the one after slice 0, and everything with it on, is not.
            {
                D3D11_TEXTURE2D_DESC td = {};
                td.Width = cw;
                td.Height = chh;
                td.MipLevels = 1;
                td.ArraySize = 5;
                td.Format = DXGI_FORMAT_R8G8_UNORM;
                td.SampleDesc.Count = 1;
                td.BindFlags = D3D11_BIND_RENDER_TARGET;
                ComPtr<ID3D11Texture2D> arr, dep, refl, rst;
                g_device->CreateTexture2D(&td, nullptr, &arr);
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
                td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
                g_device->CreateTexture2D(&td, nullptr, &dep);
                td.Width = hw;
                td.Height = hh;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                td.BindFlags = D3D11_BIND_RENDER_TARGET;
                g_device->CreateTexture2D(&td, nullptr, &refl);
                td.BindFlags = 0;
                td.Usage = D3D11_USAGE_STAGING;
                td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                g_device->CreateTexture2D(&td, nullptr, &rst);
                ComPtr<ID3D11RenderTargetView> sl[5], reflRtv;
                for (UINT i = 0; i < 5; i++) {
                    D3D11_RENDER_TARGET_VIEW_DESC v = {};
                    v.Format = DXGI_FORMAT_R8G8_UNORM;
                    v.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
                    v.Texture2DArray.FirstArraySlice = i;
                    v.Texture2DArray.ArraySize = 1;
                    g_device->CreateRenderTargetView(arr.Get(), &v, &sl[i]);
                }
                ComPtr<ID3D11DepthStencilView> depV;
                g_device->CreateDepthStencilView(dep.Get(), nullptr, &depV);
                g_device->CreateRenderTargetView(refl.Get(), nullptr, &reflRtv);
                // Draws the pass after the geometry from slice `first`; returns the share of it that is 0.
                auto zeros = [&](int first) {
                    ID3D11RenderTargetView* r[5];
                    for (int i = first; i < 5; i++) r[i - first] = sl[i].Get();
                    g_ctx->OMSetRenderTargets(5 - first, r, depV.Get());
                    g_ctx->OMSetRenderTargets(1, reflRtv.GetAddressOf(), nullptr);
                    const float red[4] = {1, 0, 0, 1};
                    g_ctx->ClearRenderTargetView(reflRtv.Get(), red);
                    g_ctx->RSSetViewports(1, &hvp);
                    g_ctx->VSSetShader(svs.Get(), nullptr, 0);
                    g_ctx->PSSetShader(sps.Get(), nullptr, 0);
                    g_ctx->Draw(3, 0);
                    ID3D11RenderTargetView* none = nullptr;
                    g_ctx->OMSetRenderTargets(1, &none, nullptr);
                    g_ctx->CopyResource(rst.Get(), refl.Get());
                    D3D11_MAPPED_SUBRESOURCE m;
                    size_t z = 0;
                    if (SUCCEEDED(g_ctx->Map(rst.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                        for (int y = 0; y < hh; y++)
                            for (int x = 0; x < hw; x++) z += ((uint32_t*)((uint8_t*)m.pData + (size_t)y * m.RowPitch))[x] == 0;
                        g_ctx->Unmap(rst.Get(), 0);
                    }
                    return double(z) / ((double)hw * hh);
                };
                // Compute after it: writes 1 to a half-size (suspected) or a
                // scene-size target (not); returns the target's first pixel.
                const char* csrc = "RWTexture2D<float4> o : register(u0); [numthreads(8,8,1)] void cs(uint3 i : SV_DispatchThreadID) { o[i.xy] = 1; }";
                ComPtr<ID3DBlob> cb;
                D3DCompile(csrc, strlen(csrc), nullptr, nullptr, nullptr, "cs", "cs_5_0", 0, 0, &cb, &se);
                ComPtr<ID3D11ComputeShader> ccs;
                g_device->CreateComputeShader(cb->GetBufferPointer(), cb->GetBufferSize(), nullptr, &ccs);
                auto compute = [&](int first, bool half) {
                    D3D11_TEXTURE2D_DESC ud = {};
                    ud.Width = half ? hw : cw;
                    ud.Height = half ? hh : chh;
                    ud.MipLevels = ud.ArraySize = 1;
                    ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    ud.SampleDesc.Count = 1;
                    ud.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
                    ComPtr<ID3D11Texture2D> ut, us;
                    g_device->CreateTexture2D(&ud, nullptr, &ut);
                    ud.BindFlags = 0;
                    ud.Usage = D3D11_USAGE_STAGING;
                    ud.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    g_device->CreateTexture2D(&ud, nullptr, &us);
                    ComPtr<ID3D11UnorderedAccessView> uv;
                    g_device->CreateUnorderedAccessView(ut.Get(), nullptr, &uv);
                    zeros(first);  // geometry, then the half-size pass
                    g_ctx->CSSetShader(ccs.Get(), nullptr, 0);
                    g_ctx->CSSetUnorderedAccessViews(0, 1, uv.GetAddressOf(), nullptr);
                    g_ctx->Dispatch((ud.Width + 7) / 8, (ud.Height + 7) / 8, 1);
                    ID3D11UnorderedAccessView* noUav = nullptr;
                    g_ctx->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
                    g_ctx->CopyResource(us.Get(), ut.Get());
                    D3D11_MAPPED_SUBRESOURCE m;
                    uint32_t v = 0x55;
                    if (SUCCEEDED(g_ctx->Map(us.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                        v = *(uint32_t*)m.pData;
                        g_ctx->Unmap(us.Get(), 0);
                    }
                    return v;
                };
                settle("[effects]\nsslr_off=1\n");
                const uint32_t c1 = compute(2, true), c2 = compute(2, false), c3 = compute(0, true);
                endFrame();
                // Stepped down: SSLR goes too, and comes back after it.
                settle("[effects]\nssao_foveate=1\nperf_force=1\n");
                endFrame();
                XrFrameBeginInfo fb2{XR_TYPE_FRAME_BEGIN_INFO};
                xrBeginFrame(session, &fb2);
                const uint32_t c5 = compute(2, true);
                const double passPerf = zeros(2);
                endFrame();
                // Near the limit Adaptive times the passes at full rate, SSLR's too.
                SetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", "92");
                settle("[effects]\nssao_foveate=1\nadaptive=1\nadaptive_load_high=95\nadaptive_load_low=90\n");
                endFrame();
                for (int i = 0; i < 60; i++) {
                    XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                    xrBeginFrame(session, &fbi);
                    compute(2, true);
                    endFrame();
                    Sleep(50);
                }
                SetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", nullptr);
                settle("[effects]\nsslr_off=0\n", 3);
                const uint32_t c4 = compute(2, true);
                for (int i = 0; i < 20; i++) {
                    endFrame();
                    XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                    xrBeginFrame(session, &fbi);
                    compute(2, true);
                }
                endFrame();
                printf("sslr compute off: %08x (expect 0), scene-size %08x, before SSLR %08x, on %08x (expect ffffffff); stepped down %08x, pass cleared %.2f (expect 0, 1)\n",
                       c1, c2, c3, c4, c5, passPerf);
                CHECK(c1 == 0 && c2 == ~0u && c3 == ~0u && c4 == ~0u, "sslr compute: skipped the wrong ones");
                CHECK(c5 == 0 && passPerf == 1, "sslr: not skipped while stepped down");
                settle("[effects]\nsslr_off=1\n");
                const double before = zeros(0), off1 = zeros(2), off2 = zeros(2);
                D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
                UINT nv = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
                g_ctx->RSGetViewports(&nv, vp);
                endFrame();
                settle("[effects]\nsslr_off=0\n");
                const double onAgain = zeros(2);
                endFrame();
                printf("ssao run, sslr off: cleared %.4f %.4f (expect 1 1), the other RGBA8 pass %.4f, on again %.4f (expect 0 0)\n",
                       off1, off2, before, onAgain);
                CHECK(off1 == 1 && off2 == 1, "sslr off: target not all cleared");
                CHECK(before < 0.01, "sslr off: the RGBA8 pass before it was skipped too");
                CHECK(onAgain < 0.01, "sslr: still skipped after switching it on again");
                CHECK(nv == 1 && vp[0].Width == hvp.Width && vp[0].Height == hvp.Height, "sslr off: the app's viewport was not restored");
            }
            settle("[effects]\nssao_foveate=0\nwater_foveate=0\nadaptive=0\n");
            endFrame();
        }

        // Binocular mask, switched on live. Rings are in viewing directions from
        // the FOV tangents rt_LocateViews reports; the harness gives no eye
        // positions, so IPD falls back to 63 mm, and vrs_near=0.35 gives a nose
        // margin of 0.0315/0.35 = 0.09 (tan). Rings at 20 and 29 degrees from the
        // centre (13 degrees down). So at 0.42 (tan) left or right of it each eye is
        // full rate on the nose side (0.42 - 0.09 = 0.33, 18 degrees) but 2x1 (the
        // default mid rate) on the temple side (22 degrees), mirrored per eye; at
        // 0.85 on the temple side (40 degrees) it is 2x2.
        if (binoMode && !doubleWide) {
            writeIni(0, 0, true);
            for (int i = 0; i < 12; i++) {  // let the watcher pick it up (debounced)
                Sleep(100);
                XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                xrBeginFrame(session, &fbi);
                XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
                xrEndFrame(session, &fei);
            }
            XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
            xrBeginFrame(session, &fbi);
            const double dirY = -std::tan(13.0 * 3.14159265 / 180);  // default ring centre, 13 degrees down
            const int y = (int)((std::tan(0.85) - dirY) / (std::tan(0.85) + std::tan(0.90)) * sh);
            auto col = [&](int eye, double t) {  // image column of direction tan t
                double l = eye == 0 ? -std::tan(0.95) : -std::tan(0.80), r = eye == 0 ? std::tan(0.80) : std::tan(0.95);
                return (int)((t - l) / (r - l) * sw);
            };
            double nh, nv, th2, tv;
            px = drawPass(true);  // first bind of the frame, not a swapchain image: left eye
            sameness(px, (col(0, 0.42) - 16) & ~1, (y - 16) & ~1, 32, nh, nv);
            sameness(px, (col(0, -0.42) - 16) & ~1, (y - 16) & ~1, 32, th2, tv);
            sameness(px, (col(0, -0.85) - 16) & ~1, (y - 16) & ~1, 32, kh, kv);
            printf("vrs binocular left: nasal %.2f/%.2f (expect 0/0), temporal %.2f/%.2f (expect 1/0), far temporal "
                   "%.2f/%.2f (expect 1/1)\n", nh, nv, th2, tv, kh, kv);
            CHECK(nh < 0.05 && nv < 0.05, "binocular: left nasal side not full rate");
            CHECK(th2 > 0.95 && tv < 0.05, "binocular: left temporal side not 2x1");
            CHECK(kh > 0.95 && kv > 0.95, "binocular: left far temporal not 2x2");
            D3D11_RENDER_TARGET_VIEW_DESC rd = {};
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            ComPtr<ID3D11RenderTargetView> rightRtv;
            g_device->CreateRenderTargetView(scImages[1][0], &rd, &rightRtv);
            px = drawPassTo(rightRtv.Get(), scImages[1][0], true);
            sameness(px, (col(1, -0.42) - 16) & ~1, (y - 16) & ~1, 32, nh, nv);
            sameness(px, (col(1, 0.42) - 16) & ~1, (y - 16) & ~1, 32, th2, tv);
            printf("vrs binocular right: nasal %.2f/%.2f (expect 0/0), temporal %.2f/%.2f (expect 1/0)\n", nh, nv, th2,
                   tv);
            CHECK(nh < 0.05 && nv < 0.05, "binocular: right nasal side not full rate");
            CHECK(th2 > 0.95 && tv < 0.05, "binocular: right temporal side not 2x1");
            std::string log;
            if (FILE* f = fopen((outDir + "\\bitxr.log").c_str(), "rb")) {
                char buf[4096];
                size_t n;
                while ((n = fread(buf, 1, sizeof(buf), f)) > 0) log.append(buf, n);
                fclose(f);
            }
            CHECK(log.find("mask binocular L") != std::string::npos, "binocular: no mask share line in the log");
            WIN32_FIND_DATAA fd;
            HANDLE fh = FindFirstFileA((outDir + "\\mask_binocular_*.png").c_str(), &fd);
            CHECK(fh != INVALID_HANDLE_VALUE, "binocular: no mask PNG");
            if (fh != INVALID_HANDLE_VALUE) FindClose(fh);
        }

        // vrs_cycle: two pass types that qualify for VRS (RGBA8 + D24S8 and
        // RGBA8 + D32F). Over several steps each must get VRS on its own, and
        // step 0 neither; never both at once. The step number is drawn into the
        // swapchain image in yellow.
        if (cycleMode && !doubleWide) {
            writeIni(0, 0, false, "vrs_cycle=1\nvrs_cycle_sec=0.5\n");
            for (int i = 0; i < 12; i++) {
                Sleep(100);
                XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                xrBeginFrame(session, &fbi);
                drawPass(true);
                XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
                xrEndFrame(session, &fei);
            }
            D3D11_TEXTURE2D_DESC d2 = {};
            d2.Width = sw;
            d2.Height = sh;
            d2.MipLevels = 1;
            d2.ArraySize = 1;
            d2.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d2.SampleDesc.Count = 1;
            d2.BindFlags = D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> rt2, ds2;
            g_device->CreateTexture2D(&d2, nullptr, &rt2);
            d2.Format = DXGI_FORMAT_D32_FLOAT;
            d2.BindFlags = D3D11_BIND_DEPTH_STENCIL;
            g_device->CreateTexture2D(&d2, nullptr, &ds2);
            ComPtr<ID3D11RenderTargetView> rtv2;
            ComPtr<ID3D11DepthStencilView> dsv2;
            g_device->CreateRenderTargetView(rt2.Get(), nullptr, &rtv2);
            g_device->CreateDepthStencilView(ds2.Get(), nullptr, &dsv2);
            auto drawB = [&]() {
                ID3D11RenderTargetView* r = rtv2.Get();
                g_ctx->OMSetRenderTargets(1, &r, dsv2.Get());
                const float black[4] = {0, 0, 0, 0};
                g_ctx->ClearRenderTargetView(r, black);
                g_ctx->ClearDepthStencilView(dsv2.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
                D3D11_VIEWPORT vp = {0, 0, (float)sw, (float)sh, 0, 1};
                g_ctx->RSSetViewports(1, &vp);
                g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                g_ctx->IASetInputLayout(nullptr);
                g_ctx->VSSetShader(tvs.Get(), nullptr, 0);
                g_ctx->PSSetShader(tps.Get(), nullptr, 0);
                g_ctx->Draw(3, 0);
                ID3D11RenderTargetView* none = nullptr;
                g_ctx->OMSetRenderTargets(1, &none, nullptr);
                int rw, rh;
                return readback(rt2.Get(), 0, rw, rh);
            };
            int seen[4] = {};  // none, A only, B only, both
            bool digitSeen = false;
            for (int i = 0; i < 40; i++) {
                XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                xrBeginFrame(session, &fbi);
                double ah, av, bh, bv;
                px = drawPass(true);
                sameness(px, 0, 0, 64, ah, av);
                auto pb = drawB();
                sameness(pb, 0, 0, 64, bh, bv);
                bool a = ah > 0.95, b = bh > 0.95;
                seen[(a ? 1 : 0) + (b ? 2 : 0)]++;
                uint32_t idx;
                XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                xrAcquireSwapchainImage(sc[0], &ai, &idx);
                XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
                xrWaitSwapchainImage(sc[0], &wi);
                XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                xrReleaseSwapchainImage(sc[0], &ri);
                if (!digitSeen) {
                    int rw, rh;
                    auto img = readback(scImages[0][idx], 0, rw, rh);
                    int yellow = 0;
                    // Left eye looks straight ahead at x = l/(l+r), y = u/(u+d) of the
                    // image; the number sits 0.2 of the height above that.
                    const double tl = std::tan(0.95), tr = std::tan(0.80), tu = std::tan(0.85), td = std::tan(0.90);
                    const int dx = (int)(sw * tl / (tl + tr)), dy = (int)(sh * (tu / (tu + td) - 0.2));
                    for (int y = dy - (int)sh / 20; y < dy + (int)sh / 20; y += 2)
                        for (int x = dx - (int)sw / 20; x < dx + (int)sw / 20; x += 2) {
                            uint32_t p = img[(size_t)y * sw + x];
                            yellow += (p & 0xff) > 200 && ((p >> 8) & 0xff) > 180 && ((p >> 16) & 0xff) < 60;
                        }
                    digitSeen = yellow > 20;
                }
                XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
                xrEndFrame(session, &fei);
                Sleep(40);
            }
            printf("vrs cycle: frames with none %d, only A %d, only B %d, both %d; step digit drawn %d\n", seen[0],
                   seen[1], seen[2], seen[3], digitSeen);
            CHECK(seen[0] > 0 && seen[1] > 0 && seen[2] > 0, "vrs_cycle: did not see every step");
            CHECK(seen[3] == 0, "vrs_cycle: two pass types had VRS at once");
            CHECK(digitSeen, "vrs_cycle: no yellow step number in the image");

            // vrs_skip: pass B's formats are skipped, pass A still gets VRS.
            writeIni(0, 0, false, "vrs_skip=depth=[d32f]\n");
            for (int i = 0; i < 12; i++) {
                Sleep(100);
                XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                xrBeginFrame(session, &fbi);
                XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
                xrEndFrame(session, &fei);
            }
            {
                XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                xrBeginFrame(session, &fbi);
                double ah, av, bh, bv;
                px = drawPass(true);
                sameness(px, 0, 0, 64, ah, av);
                auto pb = drawB();
                sameness(pb, 0, 0, 64, bh, bv);
                printf("vrs_skip=depth=[d32f]: pass A corner %.2f/%.2f (expect 1/1), pass B %.2f/%.2f (expect 0/0)\n", ah,
                       av, bh, bv);
                CHECK(ah > 0.95 && av > 0.95, "vrs_skip: pass A lost VRS");
                CHECK(bh < 0.05 && bv < 0.05, "vrs_skip: skipped pass still has VRS");
                XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
                xrEndFrame(session, &fei);
            }
            writeIni(0);
        }

    // 7. Per-pass GPU timing (vrs_trace=3), switched on and off live. Each frame
    //    draws an eye pass with depth (VRS), one without, and a small pass.
    if (getenv("BITXR_HARNESS_TIMING")) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = sw;
        td.Height = sh;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> eyeRt, smallRt, ds;
        g_device->CreateTexture2D(&td, nullptr, &eyeRt);
        td.Format = DXGI_FORMAT_D32_FLOAT;
        td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        g_device->CreateTexture2D(&td, nullptr, &ds);
        td.Width = 1024;
        td.Height = 1024;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        g_device->CreateTexture2D(&td, nullptr, &smallRt);
        const char kName[] = "harness eye colour";
        eyeRt->SetPrivateData(WKPDID_D3DDebugObjectName, sizeof(kName) - 1, kName);
        ComPtr<ID3D11RenderTargetView> eyeRtv, smallRtv;
        ComPtr<ID3D11DepthStencilView> dsv;
        g_device->CreateRenderTargetView(eyeRt.Get(), nullptr, &eyeRtv);
        g_device->CreateRenderTargetView(smallRt.Get(), nullptr, &smallRtv);
        g_device->CreateDepthStencilView(ds.Get(), nullptr, &dsv);
        auto clearPass = [&](ID3D11RenderTargetView* r, ID3D11DepthStencilView* d, int n) {
            g_ctx->OMSetRenderTargets(1, &r, d);
            D3D11_VIEWPORT vp = {0, 0, (float)sw, (float)sh, 0, 1};
            g_ctx->RSSetViewports(1, &vp);
            g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g_ctx->IASetInputLayout(nullptr);
            g_ctx->VSSetShader(tvs.Get(), nullptr, 0);
            g_ctx->PSSetShader(tps.Get(), nullptr, 0);
            for (int i = 0; i < n; i++) g_ctx->Draw(3, 0);  // n full-screen noise passes
        };
        const int timingFrames = 400;
        LARGE_INTEGER qpf;
        QueryPerformanceFrequency(&qpf);
        double maxEndMs = 0;
        for (int frame = 0; frame < timingFrames; frame++) {
            if (frame == 20) writeIni(3);
            if (frame == 280) writeIni(0);
            XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
            xrBeginFrame(session, &fbi);
            clearPass(eyeRtv.Get(), dsv.Get(), 8);
            clearPass(eyeRtv.Get(), nullptr, 4);
            clearPass(smallRtv.Get(), nullptr, 1);
            XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
            proj.viewCount = 2;
            proj.views = pv;
            const XrCompositionLayerBaseHeader* layers[] = {(const XrCompositionLayerBaseHeader*)&proj};
            XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
            fei.layerCount = 1;
            fei.layers = layers;
            LARGE_INTEGER t0, t1;
            QueryPerformanceCounter(&t0);
            CHECK(XR_SUCCEEDED(xrEndFrame(session, &fei)), "xrEndFrame failed");
            QueryPerformanceCounter(&t1);
            double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(qpf.QuadPart);
            if (frame > 0) maxEndMs = std::max(maxEndMs, ms);
            g_ctx->Flush();
            Sleep(11);
        }
        // The layer's xrEndFrame must never stall the render thread, also not
        // in frames that log a summary.
        printf("timing: slowest xrEndFrame in the layer %.2f ms\n", maxEndMs);
        CHECK(maxEndMs < 5.0, "xrEndFrame took %.2f ms (hitch)", maxEndMs);
        Sleep(500);  // let the background log writer catch up
        // The log must have per-pass summaries with the three pass types, and
        // timing must have switched off again.
        std::string log;
        char logPath[MAX_PATH] = "";
        GetEnvironmentVariableA("BITXR_LOG", logPath, MAX_PATH);  // set with SetEnvironmentVariable above
        if (FILE* f = fopen(logPath, "rb")) {
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0) log.append(buf, n);
            fclose(f);
        }
        auto has = [&](const char* s) { return log.find(s) != std::string::npos; };
        printf("timing: on=%d summary=%d eye-vrs=%d eye-full=%d small=%d name=%d off=%d\n", has("timing: on"),
               has("frames (0 dropped)"), has("[RGBA16F] depth=[D32F] \"harness eye colour\"/\"\" VRS"),
               has("[RGBA16F] depth=[none] \"harness eye colour\"/\"\" full rate"), has("1024x1024 x1 [RGBA8]"),
               has("harness eye colour"), has("timing: off"));
        CHECK(has("timing: on"), "timing did not switch on");
        CHECK(has("timing: ") && has(" frames ("), "no timing summary");
        CHECK(has("depth=[D32F] \"harness eye colour\"/\"\" VRS"), "eye VRS pass type missing");
        CHECK(has("depth=[none] \"harness eye colour\"/\"\" full rate"), "eye no-depth pass type missing");
        CHECK(has("1024x1024 x1 [RGBA8]"), "small pass type missing");
        CHECK(has("timing: off"), "timing did not switch off");
    }
    }

    if (getenv("BITXR_HARNESS_PTT")) {
#define GET(f)                 \
    PFN_xr##f xr##f = nullptr; \
    gipa(instance, "xr" #f, (PFN_xrVoidFunction*)&xr##f);
        GET(StringToPath) GET(CreateAction) GET(DestroyAction) GET(SuggestInteractionProfileBindings) GET(SyncActions)
#undef GET
        auto path = [&](const char* s) {
            XrPath p;
            xrStringToPath(instance, s, &p);
            return p;
        };
        const XrPath hands[2] = {path("/user/hand/left"), path("/user/hand/right")};
        auto action = [&](XrActionType type, bool perHand) {
            XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
            ci.actionType = type;
            ci.countSubactionPaths = perHand ? 2 : 0;
            ci.subactionPaths = perHand ? hands : nullptr;
            XrAction a;
            xrCreateAction((XrActionSet)(uintptr_t)0xAC5, &ci, &a);
            return a;
        };
        XrAction y = action(XR_ACTION_TYPE_BOOLEAN_INPUT, false);      // one button
        XrAction stick = action(XR_ACTION_TYPE_BOOLEAN_INPUT, true);   // shared by both hands
        XrAction trigger = action(XR_ACTION_TYPE_FLOAT_INPUT, true);   // analog
        XrAction pose = action(XR_ACTION_TYPE_POSE_INPUT, true);
        const char *Y = "/user/hand/left/input/y/click", *LS = "/user/hand/left/input/thumbstick/click",
                   *RS = "/user/hand/right/input/thumbstick/click", *RT = "/user/hand/right/input/trigger/value";
        XrActionSuggestedBinding sb[] = {{y, path(Y)}, {stick, path(LS)}, {stick, path(RS)}, {trigger, path(RT)},
                                         {y, path("/user/hand/left/input/y/touch")},
                                         {pose, path("/user/hand/left/input/grip/pose")}};
        XrInteractionProfileSuggestedBinding ps{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        ps.interactionProfile = path("/interaction_profiles/oculus/touch_controller");
        ps.countSuggestedBindings = (uint32_t)std::size(sb);
        ps.suggestedBindings = sb;
        CHECK(XR_SUCCEEDED(xrSuggestInteractionProfileBindings(instance, &ps)), "suggest failed");
        CHECK(g_fakeBindings.size() == std::size(sb), "the app's bindings were changed");

        auto put = [&](const std::string& file, const std::string& text, const char* mode = "wb") {
            for (size_t i = dcsDir.size(); i != std::string::npos; i = file.find('\\', i + 1))
                CreateDirectoryA(file.substr(0, i).c_str(), nullptr);
            FILE* f = fopen(file.c_str(), mode);
            CHECK(f, "can't write %s", file.c_str());
            if (f) fputs(text.c_str(), f), fclose(f);
        };
        // A bindings folder as DCS writes it; push-to-talk on 'key' with 'held' first.
        auto bind = [&](const std::string& aircraft, const std::string& key, const std::string& held,
                        const std::string& second = "") {
            const std::string d = dcsDir + "\\Config\\Input\\" + aircraft;
            put(d + "\\modifiers.lua",
                "local modifiers = {\n\t[\"LAlt\"] = {\n\t\t[\"device\"] = \"Keyboard\",\n\t\t[\"key\"] = \"LAlt\",\n"
                "\t\t[\"switch\"] = false,\n\t},\n\t[\"Left: Button Y\"] = {\n\t\t[\"device\"] = \"Oculus Touch\",\n"
                "\t\t[\"key\"] = \"JOY_BTN5\",\n\t\t[\"switch\"] = false,\n\t},\n}\nreturn modifiers");
            std::string combo = "{\n[\"key\"] = \"" + key + "\",\n";
            if (!held.empty()) combo += "[\"reformers\"] = {\n[1] = \"" + held + "\",\n},\n";
            put(d + "\\joystick\\Oculus Touch.diff.lua",
                "local diff = {\n[\"axisDiffs\"] = {\n[\"a2001cdnil\"] = {\n[\"changed\"] = {\n[1] = {\n[\"filter\"] = {\n"
                "[\"curvature\"] = {\n[1] = -0.15,\n},\n[\"invert\"] = false,\n},\n[\"key\"] = \"JOY_Y\",\n},\n},\n"
                "[\"name\"] = \"Pitch \\\"}\",\n},\n},\n[\"keyDiffs\"] = {\n"
                "[\"d179pnilunilcdnilvdnilvpnilvunil\"] = {\n[\"added\"] = {\n[1] = {\n[\"key\"] = \"JOY_BTN4\",\n},\n},\n"
                "[\"name\"] = \"Other\",\n},\n" +
                    (key.empty() ? "" : "[\"d1731pnilu1731cdnilvd1vpnilvu0\"] = {\n[\"added\"] = {\n[1] = " + combo +
                                            "},\n[2] = " +
                                            (second.empty() ? combo : "{\n[\"key\"] = \"" + second + "\",\n") + "},\n},\n[\"name\"] = \"COMM Push to talk (VOIP)\",\n},\n") +
                    "},\n}\nreturn diff");
        };
        auto dcsLog = [&](const std::string& line, const char* mode = "ab") {
            put(dcsDir + "\\Logs\\dcs.log", "2026-12-13 07:33:09.304 INFO    " + line + "\r\n", mode);
            Sleep(1300);  // the layer looks once a second
        };
        bind("FW-190A8", "JOY_BTN17", "Left: Button Y");
        bind("FW-190D9", "", "");
        bind("P-51D", "JOY_BTN17", "Left: Button Y");
        bind("SpitfireLFMkIX", "JOY_BTN8", "Left: Button Y");
        dcsLog("APP (Main): MissionSpawn:spawnLocalPlayer 1,FW-190A8", "wb");

        auto sync = [&](std::vector<std::string> down) {
            g_pressed = down;
            XrActiveActionSet as{(XrActionSet)(uintptr_t)0xAC5};
            XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO, nullptr, 1, &as};
            xrSyncActions(session, &si);
            CHECK(g_lastSyncSets == 1, "the app's sync was changed");
            Sleep(20);  // the key goes out on its own thread
        };
        HANDLE map = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\BitXR_ptt_harness");
        CHECK(!map, "events are shared although push-to-talk is off");
        sync({Y, RS});  // off: nothing happens
        sync({});
        auto live = [&](bool on, const char* key = "Space", std::vector<std::string> hold = {},
                        const char* aircraft = "") {
            const std::string section = std::string("[ptt]\nenabled=1\nkey=") + key + "\n[ptt.aircraft]\n" + aircraft;
            FILE* f = fopen((timingIni + ".ptt").c_str(), "w");  // push-to-talk's own ini
            fputs(on ? section.c_str() : "", f);
            fclose(f);
            for (int i = 0; i < 40; i++) hold.empty() ? Sleep(20) : sync(hold);  // the layer's ini watcher settles
            XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
            xrEndFrame(session, &fei);
            Sleep(100);
        };
        live(true);
        map = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\BitXR_ptt_harness");
        CHECK(map, "no shared events");
        if (map) {
            auto* sh = (const bitxr::PttShared*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, sizeof(bitxr::PttShared));
            uint32_t seen = 0;
            // What happened since the last call, "|" between events.
            auto news = [&] {
                std::string s;
                for (; seen < sh->eventCount; seen++) s += std::string(s.empty() ? "" : "|") + sh->ring[seen % bitxr::kPttEvents].text;
                return s;
            };
#define EXPECT(what, keyDownNow)                                                        \
    do {                                                                                \
        std::string got = news();                                                       \
        CHECK(got == what, "events: got \"%s\", expected \"%s\"", got.c_str(), what);   \
        CHECK((sh->keyDown != 0) == keyDownNow, "key down is %u", sh->keyDown);         \
    } while (0)
            EXPECT("Push-to-talk on|FW-190A8: Left Y + Right stick click", false);
            CHECK(sh->bindingState == bitxr::DcsBinding::kBound && !strcmp(sh->aircraft, "FW-190A8"), "wrong aircraft shown");
            sync({});
            EXPECT("", false);
            CHECK(sh->controls == 4, "%u controls found", sh->controls);
            sync({Y});
            EXPECT("Left Y pressed", false);
            sync({Y, LS});  // the other hand's stick is not the combo
            EXPECT("Left stick click pressed  (holding Left Y + Left stick click)", false);
            sync({Y});
            EXPECT("Left stick click released  (still holding Left Y)", false);
            sync({Y, RS});
            EXPECT("Right stick click pressed  (holding Left Y + Right stick click)|Space held down", true);
            for (int i = 0; i < 40; i++) sync({Y, RS});  // stays down, without repeats
            EXPECT("", true);
            sync({Y, RS, RT});
            EXPECT("Right trigger pressed  (holding Left Y + Right stick click + Right trigger)", true);
            sync({RS, RT});
            // The stick, the combo's last button, keeps the key down on its own.
            EXPECT("Left Y released  (still holding Right stick click + Right trigger)", true);
            sync({Y, RS});
            EXPECT("Left Y pressed  (holding Right stick click + Right trigger + Left Y)|"
                   "Right trigger released  (still holding Right stick click + Left Y)", true);
            sync({Y});
            EXPECT("Right stick click released  (still holding Left Y)|Space released", false);
            sync({});
            sync({RS});
            sync({Y, RS});  // the wrong order is not the combo
            news();
            CHECK(!sh->keyDown, "key down although the stick was clicked before Y");
            sync({Y});
            sync({Y, RS});
            news();
            CHECK(sh->keyDown, "key not down before the app hangs");
            Sleep(900);  // the app hangs
            EXPECT("DCS stopped reading the controllers|Space released", false);
            sync({});
            news();
            sync({Y, RS});
            news();
            CHECK(sh->keyDown, "key not down before losing focus");
            g_focused = false;
            sync({Y, RS});
            EXPECT("Released: DCS lost the controllers to the headset|Space released", false);
            g_focused = true;
            sync({Y, RS});
            CHECK(sh->keyDown, "key not down again");
            news();
            // Another key while talking: the old one is let go, the next press holds the new one.
            live(true, "right ctrl", {Y, RS});
            EXPECT("Space released", false);
            sync({});
            sync({Y});
            news();
            sync({Y, RS});
            EXPECT("Right stick click pressed  (holding Left Y + Right stick click)|Right Ctrl held down", true);
            CHECK(!strcmp(sh->key, "Right Ctrl"), "shows key %s", sh->key);
            sync({});
            news();

            // Other aircraft, live.
            auto talks = [&] {
                sync({});
                sync({Y});
                sync({Y, RS});
                const bool down = sh->keyDown != 0;
                sync({});
                news();
                return down;
            };
            dcsLog("APP (Main): MissionSpawn:spawnLocalPlayer 2,FW-190D9");
            EXPECT("FW-190D9: not bound on the controllers", false);
            CHECK(!talks(), "talks without a binding");
            bind("FW-190D9", "JOY_BTN12", "");  // bound in flight: the throttle's trigger alone
            Sleep(1300);
            EXPECT("FW-190D9: Left trigger", false);
            CHECK(!talks(), "talks with the old buttons");
            bind("FW-190D9", "JOY_BTN11", "");
            Sleep(1300);
            EXPECT("FW-190D9: Right trigger", false);
            sync({RT});
            EXPECT("Right trigger pressed|Right Ctrl held down", true);
            sync({});
            news();
            bind("FW-190D9", "JOY_BTN5", "", "JOY_BTN2");  // two bindings: either one talks
            Sleep(1300);
            EXPECT("FW-190D9: Left Y, or Right trigger", false);
            sync({Y});
            EXPECT("Left Y pressed|Right Ctrl held down", true);
            sync({});
            EXPECT("Left Y released|Right Ctrl released", false);
            sync({RT});
            EXPECT("Right trigger pressed|Right Ctrl held down", true);
            sync({Y, RT});  // both, then one after the other is let go
            EXPECT("Left Y pressed  (holding Right trigger + Left Y)", true);
            sync({Y});
            EXPECT("Right trigger released  (still holding Left Y)", true);
            sync({});
            EXPECT("Left Y released|Right Ctrl released", false);
            bind("FW-190D9", "JOY_BTN11", "LAlt");  // a keyboard modifier can't be read
            Sleep(1300);
            EXPECT("FW-190D9: not bound on the controllers", false);
            dcsLog("APP (Main): MissionSpawn:spawnLocalPlayer 3,P-51D-30-NA");
            EXPECT("P-51D-30-NA: Left Y + Right stick click  (switched off)", false);
            CHECK(!talks(), "talks in the P-51, which is off from the start");
            live(true, "right ctrl", {}, "P-51D=1\nFW-190A8=0\n");
            EXPECT("P-51D-30-NA switched on", false);
            CHECK(talks(), "doesn't talk in the P-51, switched on");
            sync({Y});
            sync({Y, RS});
            news();
            live(true, "right ctrl", {Y, RS});  // switched off while talking
            EXPECT("P-51D-30-NA switched off|Right Ctrl released", false);
            sync({});
            news();
            dcsLog("APP (Main): MissionSpawn:spawnLocalPlayer 4,SpitfireLFMkIXCW");
            EXPECT("SpitfireLFMkIXCW: Left Y + Right stick click", false);
            CHECK(talks(), "doesn't talk in the Spitfire");
            sync({Y});
            sync({Y, RS});
            news();
            dcsLog("Dispatcher (Main): Stop");  // the mission ends while talking
            {
                const std::string got = news();
                CHECK(got.find("Not in an aircraft") != std::string::npos, "no mission end: %s", got.c_str());
                CHECK(!sh->keyDown, "key still down after the mission");
            }
            CHECK(!talks(), "talks outside an aircraft");
            dcsLog("APP (Main): MissionSpawn:spawnLocalPlayer 5,FW-190A8");
            sync({Y});
            sync({Y, RS});
            news();

            live(false);
            Sleep(50);
            CHECK(!sh->keyDown, "key still down after switching off");
            news();
            sync({});
            sync({Y});
            EXPECT("", false);
            live(true);
            sync({Y, RS});
            CHECK(sh->keyDown, "key not down before the action is destroyed");
            news();
            xrDestroyAction(stick);
            sync({Y, RS});
            CHECK(!sh->keyDown, "key still down without the button's action");
            printf("ptt: %u events\n", sh->eventCount);
#undef EXPECT
        }
    }

    if (getenv("BITXR_HARNESS_TILT")) {
#define GET(f)                 \
    PFN_xr##f xr##f = nullptr; \
    gipa(instance, "xr" #f, (PFN_xrVoidFunction*)&xr##f);
        GET(StringToPath) GET(CreateAction) GET(SuggestInteractionProfileBindings) GET(SyncActions) GET(CreateActionSpace)
        GET(DestroySpace) GET(GetActionStateFloat) GET(GetActionStateVector2f) GET(WaitFrame) GET(AttachSessionActionSets)
#undef GET
        auto path = [&](const char* s) {
            XrPath p;
            xrStringToPath(instance, s, &p);
            return p;
        };
        const XrPath hands[2] = {path("/user/hand/left"), path("/user/hand/right")};
        auto action = [&](XrActionType type) {
            XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
            ci.actionType = type;
            ci.countSubactionPaths = 2;
            ci.subactionPaths = hands;
            XrAction a;
            xrCreateAction((XrActionSet)(uintptr_t)0xAC5, &ci, &a);
            return a;
        };
        const XrAction x = action(XR_ACTION_TYPE_FLOAT_INPUT), y = action(XR_ACTION_TYPE_FLOAT_INPUT), both = action(XR_ACTION_TYPE_VECTOR2F_INPUT),
                       trigger = action(XR_ACTION_TYPE_FLOAT_INPUT), pose = action(XR_ACTION_TYPE_POSE_INPUT), click = action(XR_ACTION_TYPE_BOOLEAN_INPUT);
        std::vector<XrActionSuggestedBinding> sb;
        for (const std::string h : {"/user/hand/left/input/", "/user/hand/right/input/"})
            for (auto& [a, in] : {std::pair{x, "thumbstick/x"}, {y, "thumbstick/y"}, {both, "thumbstick"}, {trigger, "trigger/value"}, {pose, "grip/pose"}, {click, "thumbstick/click"}})
                sb.push_back({a, path((h + in).c_str())});
        XrInteractionProfileSuggestedBinding ps{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        ps.interactionProfile = path("/interaction_profiles/oculus/touch_controller");
        ps.countSuggestedBindings = (uint32_t)sb.size();
        ps.suggestedBindings = sb.data();
        CHECK(XR_SUCCEEDED(xrSuggestInteractionProfileBindings(instance, &ps)), "suggest failed");
        const bool byStick = *getenv("BITXR_HARNESS_TILT") == 's';
        CHECK(g_fakeBindings.size() == sb.size() + (byStick ? 3 : 2), "tilt: %zu bindings, not the app's and the switch button's", g_fakeBindings.size());
        const XrActionSet appSet = (XrActionSet)(uintptr_t)0xAC5;
        XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO, nullptr, 1, &appSet};
        CHECK(XR_SUCCEEDED(xrAttachSessionActionSets(session, &at)) && g_attached.size() == 2 && g_attached[0] == appSet,
              "tilt: the thumb rest's set isn't attached with the app's");
        XrSpace spaces[2];
        for (int h = 0; h < 2; h++) {
            XrActionSpaceCreateInfo ci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
            ci.action = pose;
            ci.subactionPath = hands[h];
            ci.poseInActionSpace.orientation = quatMul(quatAbout('x', 35), quatAbout('y', 20));  // the app's own, to be taken out
            CHECK(XR_SUCCEEDED(xrCreateActionSpace(session, &ci, &spaces[h])), "no action space");
        }
        // Upright: the grip's -Z points up. Then rolled to the right around the way it points,
        // tipped forward, and at last the arm swung to the right.
        auto lean = [&](int h, float right, float forward, float swing = 0) {
            g_grip[h] = quatMul(quatAbout('y', -swing), quatMul(quatAbout('x', -forward), quatMul(quatAbout('z', -right), quatAbout('x', 90))));
        };
        struct Got {
            float x, y, vx, vy, trigger;
            int active;  // how many of the thumbstick's three actions
        };
        auto read = [&](int h) {
            XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
            XrFrameState fs{XR_TYPE_FRAME_STATE};
            xrWaitFrame(session, &wi, &fs);
            XrActiveActionSet as{(XrActionSet)(uintptr_t)0xAC5};
            XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO, nullptr, 1, &as};
            CHECK(xrSyncActions(session, &si) == XR_SUCCESS && g_lastSyncSets == 2, "tilt: sync with %u sets", g_lastSyncSets);
            Got g{};
            auto one = [&](XrAction a) {
                XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO, nullptr, a, hands[h]};
                XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
                CHECK(XR_SUCCEEDED(xrGetActionStateFloat(session, &gi, &st)), "no float state");
                if (a != trigger) g.active += st.isActive;
                return st.currentState;
            };
            g.x = one(x), g.y = one(y), g.trigger = one(trigger);
            XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO, nullptr, both, hands[h]};
            XrActionStateVector2f v{XR_TYPE_ACTION_STATE_VECTOR2F};
            CHECK(XR_SUCCEEDED(xrGetActionStateVector2f(session, &gi, &v)), "no vector state");
            g.vx = v.currentState.x, g.vy = v.currentState.y, g.active += v.isActive;
            return g;
        };
        auto expect = [&](const char* what, int h, float wx, float wy, bool active = true) {
            const Got g = read(h);
            printf("tilt: %-34s %s %.2f %.2f\n", what, h ? "right" : "left ", g.x, g.y);
            CHECK(std::fabs(g.x - wx) < 0.02f && std::fabs(g.y - wy) < 0.02f, "tilt: %s: %.2f %.2f, not %.2f %.2f", what, g.x, g.y, wx, wy);
            CHECK(std::fabs(g.vx - wx) < 0.02f && std::fabs(g.vy - wy) < 0.02f, "tilt: %s: as a vector %.2f %.2f", what, g.vx, g.vy);
            CHECK(g.trigger == 0, "tilt: the trigger moved");
            CHECK(g.active == (active ? 3 : 0), "tilt: %s: %d of 3 thumbstick actions active", what, g.active);
        };
        auto live = [&](std::string tilt) {
            // The checks count from upright and undampened, unless they say otherwise.
            for (const char* key : {"dampening_ms", "left_center_forward_deg", "right_center_forward_deg"})
                if (!tilt.empty() && tilt.find(key) == std::string::npos) tilt += std::string(key) + "=0\n";
            writeIni(0, 0, false, tilt.c_str());
            Sleep(900);  // the layer's ini watcher settles
            XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
            xrEndFrame(session, &fei);
        };
        const std::string aPress = "/user/hand/right/input/a/click";  // the right controller's own button
        const std::string rest = byStick ? "/user/hand/left/input/thumbstick/touch" : "/user/hand/left/input/thumbrest/touch";
        auto tap = [&](int h) {  // and waits until it is there
            g_pressed = {}, read(h);
            g_pressed = {h ? aPress : rest}, read(h), read(h);
            g_pressed = {};
            for (int i = 0; i < 60; i++) read(h);
        };
        {  // The switch button the VR setup picks, as the best ones go missing one by one.
            using namespace bitxr::tilt;
            const char* order[2][8] = {
                {"thumbrest_touch", "thumbstick_touch", "y_touch", "x_touch", "thumbstick_press", "y_press", "x_press", "none"},
                {"thumbrest_touch", "thumbstick_touch", "b_touch", "a_touch", "thumbstick_press", "b_press", "a_press", "none"}};
            for (int h = 0; h < 2; h++) {
                unsigned has = 0;
                for (int i = 0; i < kButtonCount; i++)
                    if (kButtons[i].hands >> h & 1) has |= 1u << i;
                CHECK(pickButton(h, has, "grip_press") == "grip_press", "tilt: the user's switch button was changed");
                for (const char* want : order[h]) {
                    const std::string got = pickButton(h, has, "none");
                    CHECK(got == want, "tilt: hand %d: picked %s, not %s", h, got.c_str(), want);
                    for (int i = 0; i < kButtonCount; i++)
                        if (got == kButtons[i].id) has &= ~(1u << i);
                }
            }
            printf("tilt: switch buttons picked in order\n");
        }
        {  // The VR setup's panels, as a picture (RGBA) to look at.
            bitxr::tiltpanel::State ps2{{{true, 0.35f, -0.6f, false, true}, {true, 0, 0, false, false}}, {30, 100, 20, 8}, bitxr::tiltpanel::kMore};
            std::vector<uint32_t> pix;
            bitxr::tiltpanel::draw(ps2, pix);
            if (FILE* f = fopen((outDir + "\\tiltpanel.rgba").c_str(), "wb")) fwrite(pix.data(), 4, pix.size(), f), fclose(f);
            using namespace bitxr::tiltpanel;
            auto px = [&](int x, int y) { return pix[size_t(y) * kW + x]; };
            const int half = kSquare / 2;
            for (int k = 0; k < kSliders; k++) {
                CHECK(hit(float(kTrackX0), float(kRowY + k * kRowH + 38)) == kTrack + k && hit(520, float(kRowY + k * kRowH + 38)) == kLess + k &&
                      hit(1090, float(kRowY + k * kRowH + 38)) == kMore + k, "tilt panel: slider %d isn't where it is drawn", k);
                CHECK(valueAt(k, 0) == kSlider[k].lo && valueAt(k, 2000) == kSlider[k].hi, "tilt panel: slider %d's ends", k);
            }
            CHECK(hit(300, 1374) == kBar && hit(300, 300) == kNone && hit(600, 1374) == kReset && hit(900, 1374) == kDone && hit(355, 700) == kMode && hit(1145, 700) == kMode + 1, "tilt panel: hits");
            CHECK(px(kPanelW / 2 + int(0.35f * half), kSquareY + half + int(0.6f * half)) == 0xFFFFFFFF, "tilt panel: no cross where it should be");
            for (int h = 0; h < 2; h++) {  // the dead zone's band: only the one that shows its thumbstick
                const int mx = (h ? kW - kPanelW : 0) + kPanelW / 2, at = kSquareY + half;
                CHECK((px(mx - half + 20, at - int(0.18f * half)) != px(mx - half + 20, at - int(0.3f * half))) == !h, "tilt panel: hand %d's dead zone", h);
            }
            CHECK(px(kW / 2, 300) >> 24 == 0 && px(20, 300) >> 24 == 255, "tilt panel: the gap between the panels isn't clear");
        }
        lean(0, 15, 0), lean(1, 15, 0);
        expect("the game starts, on the stick", 0, 0, 0);
        expect("the game starts, on the stick", 1, 0, 0);
        live("");
        expect("off", 1, 0, 0);
        lean(1, 0, 0);
        g_thumb[1] = {0.4f, 0};
        live("[tilt]\nright=1\n");
        expect("switched on, on the thumbstick", 1, 0.4f, 0);
        g_thumb[1] = {};
        tap(1);
        lean(1, 15, 0);
        expect("half way to the right", 1, 0.5f, 0);
        expect("the other hand stays", 0, 0, 0);
        lean(1, -15, 0), expect("left", 1, -0.5f, 0);
        lean(1, 0, 15), expect("forward", 1, 0, 0.5f);
        lean(1, 0, -45), expect("far back", 1, 0, -1);
        lean(1, 6, 0), expect("a little", 1, 0.2f, 0);
        g_thumb[0] = g_thumb[1] = {0.7f, 0};
        CHECK(std::fabs(read(1).vx - 0.2f) < 0.02f && read(0).vx == 0.7f, "tilt: the real thumbsticks: right %.2f, left %.2f", read(1).vx, read(0).vx);
        g_tracked = false;
        CHECK(read(1).vx == 0.7f, "tilt: not tracked, but %.2f instead of the thumbstick", read(1).vx);
        g_tracked = true;
        g_thumb[0] = g_thumb[1] = {};
        live("[tilt]\nleft=1\nright=1\nrange_deg=20\nleft_center_forward_deg=30\nleft_center_right_deg=10\n"
             "right_center_forward_deg=30\nright_center_right_deg=-10\n");
        lean(0, 10, 30), lean(1, -10, 30);  // both lean inwards
        tap(0);
        expect("both centred", 0, 0, 0);
        expect("both centred", 1, 0, 0);
        lean(0, 20, 40);
        expect("left from its centre", 0, 0.5f, 0.5f);
        for (float swing : {-120.0f, -20.0f, 35.0f, 180.0f}) {
            lean(0, 10, 30, swing);
            expect("centred, arm swung", 0, 0, 0);
            lean(0, 20, 30, swing);
            expect("rolled, arm swung", 0, 0.5f, 0);
            lean(0, 10, 20, swing);
            expect("tipped back, arm swung", 0, 0, -0.5f);
        }
        // Dampening: a hand shaking 5 degrees at 10 times a second, and then a move that stays.
        for (int ms : {0, 100}) {
            live(("[tilt]\nleft=1\ndampening_ms=" + std::to_string(ms) + "\n").c_str());
            float lo = 1, hi = -1;
            Got g{};
            const int64_t period = g_periodNs;
            for (int i = 0; i < 144; i++) {
                lean(0, 5 * std::sin(6.2831853f * 10 * i * period / 1e9f), 0);
                g = read(0);
                if (i >= 72) lo = std::min(lo, g.x), hi = std::max(hi, g.x);
            }
            const float shake = (hi - lo) / 2;
            lean(0, 30, 0);
            float before = g.x;
            for (int i = 0; i < 7; i++) g = read(0);  // about 100 ms
            const float part = (g.x - before) / (1 - before);
            for (int i = 0; i < 72; i++) g = read(0);
            printf("tilt: dampening %d ms: shake %.3f, a move after 7 frames %.2f, at last %.2f\n", ms, shake, part, g.x);
            CHECK(ms ? shake < 0.05f : shake > 0.14f, "tilt: dampening %d ms: shake %.3f", ms, shake);
            CHECK(ms ? part > 0.5f && part < 0.75f : part > 0.99f, "tilt: dampening %d ms: %.2f of the way", ms, part);
            CHECK(g.x > 0.99f, "tilt: dampening %d ms: ends at %.2f", ms, g.x);
        }
        auto touch = [&] { g_pressed = {rest}, read(0), read(0), g_pressed = {}, read(0); };
        live("");
        g_pressed = {rest};  // the thumb rests there already when it is switched on
        live("[tilt]\nleft=1\nright=1\ndampening_ms=100\n");
        lean(0, 0, 0), lean(1, 0, 0);
        g_thumb[0] = {0.4f, 0};
        for (int i = 0; i < 100; i++) read(0);
        expect("a thumb already there does nothing", 0, 0.4f, 0);
        g_pressed = {};
        for (int i = 0; i < 10; i++) read(0);
        expect("nor does lifting it", 0, 0.4f, 0);
        g_thumb[0] = {};
        for (int i = 0; i < 60; i++) read(0);
        tap(0), tap(1);
        lean(0, 18, 0), lean(1, 15, 0);
        for (int i = 0; i < 100; i++) read(0);
        expect("on the tilt", 0, 0.6f, 0);
        g_pressed = {rest};
        for (int i = 0; i < 40; i++) read(0);
        g_pressed = {};
        for (int i = 0; i < 40; i++) read(0);
        expect("a thumb resting half a second", 0, 0.6f, 0);
        if (byStick) {  // pressed for a moment during a short touch
            g_pressed = {rest}, read(0);
            g_pressed = {rest, "/user/hand/left/input/thumbstick/click"}, read(0);
            g_pressed = {rest}, read(0);
            g_pressed = {};
            for (int i = 0; i < 40; i++) read(0);
            expect("pressed, not only touched", 0, 0.6f, 0);
        }
        const int frames = int(500e6 / g_periodNs);
        float last = 0.6f, step = 0;
        auto follow = [&](int n) {
            for (int i = 0; i < n; i++) {
                const Got g = read(0);
                const float x = g.x;
                CHECK(g.active == 3, "tilt: not active at %.2f after %.2f", x, last);
                step = std::max(step, std::fabs(x - last));
                last = x;
            }
        };
        g_pressed = {rest}, read(0), read(0);
        expect("nothing until the thumb lifts", 0, 0.6f, 0);
        g_pressed = {};
        follow(1);
        CHECK(std::fabs(last - 0.6f) < 0.02f, "tilt: on the stick, it jumps to %.2f", last);
        lean(0, -30, 20), lean(1, -30, 0);  // the hand goes away; the stick only goes to the centre
        follow(frames / 2);
        CHECK(std::fabs(last - 0.3f) < 0.06f, "tilt: half way to the centre it is at %.2f", last);
        follow(frames / 2 + 2);
        printf("tilt: on the stick, largest step %.3f, then at %.2f\n", step, last);
        CHECK(step < 0.06f, "tilt: on the stick, a step of %.2f", step);  // 0.025 a frame, twice that over a skipped refresh
        expect("on the stick", 0, 0, 0);
        expect("the other hand isn't", 1, -1, 0);
        g_tracked = false;
        expect("on the stick, not tracked", 0, 0, 0);
        g_tracked = true;
        touch();
        expect("on tilt again, centred as it is held", 0, 0, 0);
        lean(0, -15, 5);
        for (int i = 0; i < 100; i++) read(0);
        expect("from the new centre", 0, 0.5f, -0.5f);
        expect("the other hand keeps its own", 1, -1, 0);
        live("[tilt]\nleft=1\nright=1\n");
        expect("a setting changed, same centre", 0, 0.5f, -0.5f);
        step = 0, last = 0.5f;  // back to the tilt while still on its way to the thumbstick
        g_pressed = {rest}, read(0), g_pressed = {};
        follow(frames / 3);
        g_pressed = {rest}, follow(2), g_pressed = {};
        follow(frames);
        CHECK(step < 0.06f, "tilt: on tilt again on the way, a step of %.2f", step);
        expect("on tilt again on the way", 0, 0, 0);
        live("[tilt]\nleft=1\nright=1\nleft_center_right_deg=15\n");
        lean(0, 15, 0);
        expect("a centre from the settings again", 0, 0, 0);
        live("[tilt]\nleft=1\nright=1\n");
        lean(0, 15, 0), lean(1, 15, 0);
        read(1);  // seen released once since the switch went on
        g_pressed = {aPress}, read(1), read(1), g_pressed = {};
        for (int i = 0; i < 60; i++) read(1);
        expect("right on the stick by its own button", 1, 0, 0);
        expect("and only the right", 0, 0.5f, 0);
        g_pressed = {aPress}, read(1), g_pressed = {}, read(1);
        lean(1, 0, 0);
        for (int i = 0; i < 60; i++) read(1);  // on its way
        expect("right on tilt again, centred", 1, -0.5f, 0);
        // A real thumbstick that drifts: the dead zone hides it, the rest of the way is whole.
        tap(0);
        live("[tilt]\nleft=1\nright=1\nleft_dead_zone_percent=20\nright_dead_zone_percent=40\n");
        lean(1, 0, 0);
        g_thumb[0] = {0.12f, -0.15f};
        expect("thumbstick, drifting", 0, 0, 0);
        g_thumb[0] = {0.6f, -1};
        expect("thumbstick, moved", 0, 0.5f, -1);
        lean(1, 18, 0);  // its centre is at 15
        expect("tilt, no dead zone", 1, 0.1f, 0);
        // Both on the thumbstick: each has its own dead zone.
        lean(0, 0, 0), lean(1, 0, 0);
        g_thumb[0] = g_thumb[1] = {};
        read(0), tap(1);
        g_thumb[0] = g_thumb[1] = {0.6f, 0.3f};
        for (int i = 0; i < 60; i++) read(0);
        expect("switched, left dead zone", 0, 0.5f, 0.125f);
        expect("switched, right dead zone", 1, 0.333f, 0);
        if (byStick) {  // a short push of the thumbstick is no tap, although it is touched for it
            touch();
            for (int i = 0; i < 60; i++) read(0);
            expect("pushed, not tapped", 0, 0.5f, 0.125f);
            g_thumb[0] = {0.15f, 0}, touch();  // it only drifts
        } else {
            touch();
        }
        for (int i = 0; i < 60; i++) read(0);
        expect("tapped, back on the tilt", 0, 0, 0);
        g_pressed = {aPress}, read(1), g_pressed = {}, read(1);
        g_thumb[0] = g_thumb[1] = {};
        g_thumb[0] = {0.6f, -1};
        live("[tilt]\nleft=0\nright=1\nleft_dead_zone_percent=20\n");
        expect("off, the plain thumbstick", 0, 0.6f, -1);
        live("[tilt]\nleft=thumbstick\nright=tilt\ndampening_ms=100\n");  // as 0.7.9's first builds wrote it: on
        float lowest = 1;
        for (int i = 0; i < 100; i++) {  // it stutters: every tenth reading is 0
            g_thumb[0] = {i % 10 ? 0.6f : 0.0f, 0};
            const float x = read(0).x;
            if (i > 40) lowest = std::min(lowest, x);
        }
        printf("tilt: a stuttering thumbstick at 0.6 falls to %.2f\n", lowest);
        CHECK(lowest > 0.4f, "tilt: a stuttering thumbstick falls to %.2f", lowest);
        g_thumb[0] = {};
        // DCS: on the stick at each spawn, also in the same aircraft, and when the mission ends.
        auto rows = [&](int ms) {  // hands frames in for that long; the rows of notices in the last one
            XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
            const XrCompositionLayerBaseHeader* layers[] = {(const XrCompositionLayerBaseHeader*)&proj};
            for (const uint64_t end = GetTickCount64() + ms; ms; Sleep(10)) {
                XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
                fei.layerCount = 1, fei.layers = layers;
                CHECK(XR_SUCCEEDED(xrEndFrame(session, &fei)), "tilt: the frame was refused");
                if (GetTickCount64() >= end) break;
            }
            std::string got;
            const float middle = -1.2f * std::sin(10 * 3.14159265f / 180);
            for (auto& q : g_lastMessages)  // the rows next to each other, not over each other
                got += (got.empty() ? "" : " ") + std::string(std::fabs(q.pose.position.y - middle) < q.size.height * 0.45f ? "middle" : q.pose.position.y > middle ? "left" : "right");
            return got;
        };
        rows(2200);  // earlier ones go
        live("[tilt]\nleft=1\nright=0\n");
        tap(0), rows(5200);  // and the notices of it go
        CreateDirectoryA(dcsDir.c_str(), nullptr);
        CreateDirectoryA((dcsDir + "\\Logs").c_str(), nullptr);
        for (const char* line : {"MissionSpawn:spawnLocalPlayer 5,P-51D-30-NA", "MissionSpawn:spawnLocalPlayer 5,P-51D-30-NA", "Dispatcher (Main): Stop"}) {
            lean(0, 15, 0);
            for (int i = 0; i < 60; i++) read(0);
            const float before = read(0).x;
            CHECK(std::fabs(before - 0.5f) < 0.02f, "tilt: %.2f before \"%s\"", before, line);
            if (FILE* f = fopen((dcsDir + "\\Logs\\dcs.log").c_str(), "ab")) fprintf(f, "2026-12-31 15:10:53.226 INFO    APP (Main): %s\r\n", line), fclose(f);
            Sleep(400);  // the layer looks four times a second
            g_thumb[1] = {0.3f, 0};
            read(0);  // the centre, once
            expect(line, 0, 0, 0);
            expect("off, it stays", 1, 0.3f, 0);
            // Only as a flight begins it is said, in the left's row; the switch button's after it.
            const bool flying = !strstr(line, "Stop");
            CHECK(rows(200) == (flying ? "left" : ""), "tilt: notices after \"%s\": %s", line, rows(0).c_str());
            if (flying) CHECK(rows(2300) == "left", "tilt: the notice as a flight begins is gone after 2.5 s");
            lean(0, 0, 0);
            read(0), touch();
            for (int i = 0; i < 60; i++) read(0);
            expect("a touch begins", 0, 0, 0);
            CHECK(rows(200) == "left" && rows(2200).empty(), "tilt: the touch's notice doesn't show for 2 s");
        }
        live("[tilt]\nleft=1\nright=1\n");  // both buttons one right after the other: a notice each
        read(0), read(1), touch();
        g_pressed = {aPress}, read(1), g_pressed = {}, read(1);
        CHECK(rows(300) == "left right", "tilt: notices for both hands: %s", rows(0).c_str());
        rows(2200);
        {  // The right trigger fires while on the tilt, by the key of what "Stick: Trigger" is on.
            const std::string in = dcsDir + "\\Config\\Input\\P-51D";
            auto put = [&](const std::string& file, const std::string& text, const char* mode) {
                for (size_t i = dcsDir.size(); i != std::string::npos; i = file.find('\\', i + 1)) CreateDirectoryA(file.substr(0, i).c_str(), nullptr);
                if (FILE* f = fopen(file.c_str(), mode)) fputs(text.c_str(), f), fclose(f);
            };
            auto diff = [](const std::string& entries) { return "local diff = {\n[\"keyDiffs\"] = {\n" + entries + "},\n}\nreturn diff"; };
            auto entry = [](const char* id, const char* name, const std::string& key, const char* held = "") {
                return std::string("[\"") + id + "\"] = {\n[\"added\"] = {\n[1] = {\n[\"key\"] = \"" + key + "\",\n" + (*held ? std::string("[\"reformers\"] = {\n[1] = \"") + held + "\",\n},\n" : "") +
                       "},\n},\n[\"name\"] = \"" + name + "\",\n},\n";
            };
            const char *kGun = "d84pnilu85cdnilvdnilvpnilvunil", *kBomb = "d350pnilu351cdnilvdnilvpnilvunil";
            put(in + "\\joystick\\Oculus Touch.diff.lua", diff(entry(kBomb, "Weapon release", "JOY_BTN11", "Left: Button X") + entry(kGun, "Gun fire", "JOY_BTN11")), "wb");
            put(in + "\\keyboard\\Keyboard.diff.lua", diff(entry(kBomb, "Weapon release", "J") + entry(kGun, "Gun fire", "Num/")), "wb");
            auto log = [&] {
                Sleep(60);  // the key goes out on a thread of its own, and so does the log
                std::string s;
                char path[MAX_PATH] = "";
                GetEnvironmentVariableA("BITXR_LOG", path, MAX_PATH);
                if (FILE* f = fopen(path, "rb")) {
                    char buf[4096];
                    for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) s.append(buf, n);
                    fclose(f);
                }
                return s;
            };
            auto count = [&](const char* what) {
                const std::string s = log();
                int n = 0;
                for (size_t at = 0; (at = s.find(what, at)) != std::string::npos; at++) n++;
                return n;
            };
            const std::string rt = "/user/hand/right/input/trigger/value", rs = "/user/hand/right/input/thumbstick/click", ls = "/user/hand/left/input/thumbstick/click";
            const char *kDown = "fire: Num/ held down", *kUp = "fire: Num/ released";
            auto hold = [&](std::vector<std::string> b) { g_pressed = b, read(1), read(1); };
            live("[tilt]\nleft=1\nright=1\nright_trigger_fires=1\n");
            put(dcsDir + "\\Logs\\dcs.log", "2026-12-31 15:10:53.226 INFO    APP (Main): MissionSpawn:spawnLocalPlayer 5,P-51D-30-NA\r\n", "ab");
            Sleep(500);
            CHECK(count("is on \"Gun fire\", whose key is Num/") == 1, "fire: the key wasn't found");
            hold({}), hold({rt}), hold({});
            CHECK(count(kDown) == 0, "fire: fired while on the stick");
            hold({rt}), hold({rt, aPress}), hold({rt});  // on tilt again with the trigger held already
            CHECK(count(kDown) == 0, "fire: a trigger held since before fired");
            hold({}), hold({rt});
            CHECK(count(kDown) == 1 && count(kUp) == 0, "fire: didn't fire");
            hold({rt, rs});
            CHECK(count(kUp) == 0, "fire: another button ended the burst");
            hold({});
            CHECK(count(kUp) == 1, "fire: the key wasn't released");
            hold({rs}), hold({rs, rt}), hold({});
            CHECK(count(kDown) == 1, "fire: fired with another button pressed");
            hold({ls}), hold({ls, rt});
            CHECK(count(kDown) == 2, "fire: the other controller's button stopped it");
            hold({rt, aPress}), hold({rt});  // on the stick again
            CHECK(count(kUp) == 2, "fire: goes on while on the stick");
            hold({}), hold({aPress}), hold({}), hold({rt});
            CHECK(count(kDown) == 3, "fire: didn't fire after unfreezing");
            Sleep(800);  // no controller read
            CHECK(count(kUp) == 3, "fire: goes on although the app hangs");
            hold({});
            put(in + "\\keyboard\\Keyboard.diff.lua", diff(entry(kGun, "Gun fire", "Space", "RAlt")), "wb");
            Sleep(500);
            CHECK(count("the trigger won't fire") >= 1, "fire: a key with another held counts");
            hold({rt}), hold({});
            CHECK(count(kDown) == 3, "fire: fired without a key");
            printf("fire: %d bursts\n", count(kDown));

            // The stutter button: the left trigger alone, also with the tilt off.
            const std::string lt = "/user/hand/left/input/trigger/value";
            hold({lt}), hold({});
            CHECK(count(" pressed") == 0, "stutter: marked while off");
            live("[pacing]\nstutter_button=1\n");
            hold({lt});
            CHECK(count("stutter: 1 pressed") == 1 && count("stutter: 1 released") == 0, "stutter: not marked");
            hold({lt, rt});
            CHECK(count("stutter: 1 released") == 0, "stutter: another button ended it");
            hold({});
            CHECK(count("stutter: 1 released after") == 1, "stutter: no end");
            hold({rt}), hold({rt, lt}), hold({lt}), hold({});
            CHECK(count("stutter: 2") == 0, "stutter: marked with another button pressed");
            hold({lt});
            live("");  // switched off while pressed
            CHECK(count("stutter: 2 pressed") == 1 && count("stutter: 2 released") == 1, "stutter: no end when switched off");
            hold({});
        }
        live("[tilt]\nleft=1\nright=0\n");  // lets go of the right one
        for (int i = 0; i < 60; i++) read(1);  // on its way back
        xrDestroySpace(spaces[1]);
        g_thumb[1] = {0.3f, 0};
        CHECK(read(1).vx == 0.3f, "tilt: %.2f with the pose gone", read(1).vx);
        live("");
        CHECK(read(0).vx == 0, "tilt: still on: %.2f", read(0).vx);
        xrDestroySpace(spaces[0]);
    }

    // BITXR_HARNESS_LOOP=<ini>: DCS's frame loop, on two threads like DCS (one
    // waits for frames, the other draws them and hands them in), in real time,
    // while the [pacing] shifts in that ini jump around. Nothing may lock up,
    // the runtime must get its calls in order with its own display times, and
    // the app's display times must move forward. Ends with a runtime that hangs.
    if (const char* loopIni = getenv("BITXR_HARNESS_LOOP")) {
        timeBeginPeriod(1);  // sleeps of 1 ms, not 15.6
        {  // Windows 11 takes that back from a program without a visible window, unless asked not to.
            PROCESS_POWER_THROTTLING_STATE ps{PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                              PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0};
            SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &ps, sizeof(ps));
        }
        const bool quick = getenv("BITXR_HARNESS_QUICK") != nullptr;  // the steady beat and Auto only
        // BITXR_HARNESS_PART=1, 2 or 3: a third of that, to run them side by side.
        const char* partEnv = getenv("BITXR_HARNESS_PART");
        const int part = quick && partEnv ? atoi(partEnv) : 0;
        g_periodNs = 13888889;
        g_rtBegins = g_rtWaits = g_rtEnds = 0;
        g_loop = true;
        std::mutex m;
        std::condition_variable cv;
        std::deque<int64_t> queue;
        bool stop = false;
        std::atomic<int> ended{0}, back{0}, failed{0};
        std::atomic<int64_t> minStep{INT64_MAX};
        // Frames the app may have let go and not handed in yet: 1 as DCS, 2 = further ahead.
        std::atomic<int> ahead{1};
        std::atomic<int> drawMs{4};
        std::atomic<int> workMs{2};             // the waiting thread's own work in each frame
        // Every frame gives the GPU this many ms more to do (t_delta.h makes room for that).
        std::atomic<int> gpuHitMs{0};
        ComPtr<ID3D11ComputeShader> busyCs;
        ComPtr<ID3D11UnorderedAccessView> busyUav;
        double busyPerMs = 0;  // dispatches
        {
            const char* src = "RWBuffer<float> o : register(u0); [numthreads(32,32,1)] void cs(uint3 i : SV_DispatchThreadID) {"
                              " float x = i.x; [loop] for (int k = 0; k < 3000; k++) x = sin(x + i.y); o[i.x % 64] = x; }";
            ComPtr<ID3DBlob> blob;
            ComPtr<ID3DBlob> errors;
            if (FAILED(D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, "cs", "cs_5_0", 0, 0, &blob, &errors))) {
                printf("FAIL: loop: compute shader: %s\n", errors ? (const char*)errors->GetBufferPointer() : "?");
                return 1;
            }
            g_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &busyCs);
            D3D11_BUFFER_DESC bd{64 * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS};
            ComPtr<ID3D11Buffer> buf;
            g_device->CreateBuffer(&bd, nullptr, &buf);
            D3D11_UNORDERED_ACCESS_VIEW_DESC vd{DXGI_FORMAT_R32_FLOAT, D3D11_UAV_DIMENSION_BUFFER};
            vd.Buffer.NumElements = 64;
            g_device->CreateUnorderedAccessView(buf.Get(), &vd, &busyUav);
        }
        auto gpuBusy = [&](int dispatches) {
            g_ctx->CSSetShader(busyCs.Get(), nullptr, 0);
            g_ctx->CSSetUnorderedAccessViews(0, 1, busyUav.GetAddressOf(), nullptr);
            for (int i = 0; i < dispatches; i++) g_ctx->Dispatch(1, 1, 1);
            g_ctx->Flush();
        };
        {   // How much of that is a millisecond on this GPU.
            D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT};
            ComPtr<ID3D11Query> q;
            g_device->CreateQuery(&qd, &q);
            auto time = [&](int dispatches) {
                const auto t = std::chrono::steady_clock::now();
                gpuBusy(dispatches);
                g_ctx->End(q.Get());
                while (g_ctx->GetData(q.Get(), nullptr, 0, 0) == S_FALSE) YieldProcessor();
                return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
            };
            int n = 1;
            time(1);
            while (n < (1 << 20) && time(n) < 10) n *= 2;
            double best = time(n);  // the fastest: other programs use the GPU, too
            for (int i = 0; i < 8; i++) best = std::min(best, time(n));
            busyPerMs = n / best;
            printf("loop: %.2f dispatches take the GPU 1 ms\n", busyPerMs);
        }
        std::atomic<int> hitMs{0}, hitEvery{0};  // now and then it calls xrWaitFrame that much later
        std::atomic<int> waitJumps{0};  // the wait changed by more than 3 ms from one frame to the next
        std::atomic<int> starts{0}, unevenStarts{0}, unevenShown{0};
        std::atomic<int64_t> worstShown{0}, shownOff{0};  // the app's display times: furthest from one refresh apart, and the last one's distance to the runtime's
        std::atomic<int64_t> waitedNs{0};  // in xrWaitFrame
        std::atomic<int> waits{0};
        std::atomic<int64_t> aheadNs{0};  // how long before the runtime let a frame go the app had it
        std::atomic<int> aheadN{0};
        std::vector<std::atomic<int64_t>> startNs(4096);
        std::atomic<int64_t> tookNs{0};  // from the starts to the xrEndFrame calls, with aheadN
        std::atomic<int> slowEvery{0};  // every so many frames one takes 20 ms longer to draw
        std::atomic<int> gpuTwoOpen{0};  // frames drawn while the GPU still had the one two before
        std::thread render([&] {
            ComPtr<ID3D11Query> gpuEnd[4];
            for (auto& q : gpuEnd) {
                D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT};
                g_device->CreateQuery(&qd, &q);
            }
            uint64_t n = 0;
            for (;;) {
                int64_t display;
                {
                    std::unique_lock lock(m);
                    cv.wait(lock, [&] { return stop || !queue.empty(); });
                    if (queue.empty()) return;
                    display = queue.front();
                }
                XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                if (XR_FAILED(xrBeginFrame(session, &fbi))) failed++;
                Sleep(drawMs);
                if (const int every = slowEvery; every && n % every == 0) Sleep(20);
                if (const int ms = gpuHitMs; ms) gpuBusy(std::max(1, int(ms * busyPerMs)));
                if (++n > 2 && g_ctx->GetData(gpuEnd[(n - 2) % 4].Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_FALSE)
                    gpuTwoOpen++;
                g_ctx->End(gpuEnd[n % 4].Get());
                tookNs += std::chrono::steady_clock::now().time_since_epoch().count() - startNs[(ended + 1) % 4096];
                XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
                fei.displayTime = display;
                if (XR_FAILED(xrEndFrame(session, &fei))) failed++;
                ended++;
                aheadNs += g_rtLetGo[ended % 4096] - startNs[ended % 4096];
                aheadN++;
                shownOff = display - g_rtDisplay[ended % 4096];
                std::lock_guard lock(m);
                queue.pop_front();
                cv.notify_all();
            }
        });
        std::atomic<bool> quit{false};
        std::thread mainThread([&] {
            int64_t prev = 0, lastStart = 0, lastTook = 0;
            int frame = 0, started = 0;
            while (!quit) {
                {
                    std::unique_lock lock(m);
                    cv.wait(lock, [&] { return (int)queue.size() <= ahead; });
                }
                if (const int every = hitEvery; every && ++frame % every == 0) Sleep(hitMs);
                XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
                XrFrameState fs{XR_TYPE_FRAME_STATE};
                const auto w0 = std::chrono::steady_clock::now();
                if (XR_FAILED(xrWaitFrame(session, &fwi, &fs))) {
                    failed++;
                    continue;
                }
                const int64_t took = std::chrono::nanoseconds(std::chrono::steady_clock::now() - w0).count();
                waitedNs += took;
                if (std::llabs(took - lastTook) > 3000000) waitJumps++;
                lastTook = took;
                waits++;
                const int64_t start = std::chrono::steady_clock::now().time_since_epoch().count();
                starts++;
                startNs[++started % 4096] = start;
                if (lastStart && std::llabs(start - lastStart - g_periodNs) > 1500000) unevenStarts++;
                lastStart = start;
                if (prev) {
                    if (fs.predictedDisplayTime <= prev) back++;
                    minStep = std::min<int64_t>(minStep, fs.predictedDisplayTime - prev);
                    if (std::llabs(fs.predictedDisplayTime - prev - g_periodNs) > 2000000) unevenShown++;
                    worstShown = std::max<int64_t>(worstShown, std::llabs(fs.predictedDisplayTime - prev - g_periodNs));
                }
                prev = fs.predictedDisplayTime;
                Sleep(workMs);
                std::lock_guard lock(m);
                queue.push_back(prev);
                cv.notify_all();
            }
        });
        auto set = [&](const char* key, double v) {
            char b[16];
            snprintf(b, sizeof(b), v == std::floor(v) ? "%.0f" : "%.1f", v);  // a switch is off at "0", not "0.0"
            WritePrivateProfileStringA("pacing", key, b, loopIni);
        };
        auto runFor = [&](int ms, const char* what, double least = 50) {  // frames must keep coming
            const int from = ended;
            int seen = from, quiet = 0;
            for (int t = 0; t < ms; t += 50) {
                Sleep(50);
                quiet = ended == seen ? quiet + 50 : 0;
                seen = ended;
                if (quiet >= 900) {
                    CHECK(false, "loop: frames stopped (%s)", what);
                    printf("FAIL: locked up; giving up\n");
                    fflush(stdout);
                    TerminateProcess(GetCurrentProcess(), 3);
                }
            }
            const double fps = (ended - from) * 1000.0 / ms;
            printf("loop %-34s %.1f fps\n", what, fps);
            CHECK(fps < 1.08e9 / g_periodNs, "loop: faster than the headset (%s)", what);
            CHECK(fps > least, "loop: too slow (%s)", what);
        };
        set("shifts", 1);
        runFor(quick ? 1000 : 7000, "0 / 0 (clock learns)");
        for (int a = 1; a <= (quick ? 0 : 3); a++)
            for (int d : {1, 4, 12}) {
                ahead = a;
                drawMs = d;
                char what[64];
                set("return_immediately", 1);
                snprintf(what, sizeof(what), "immediately, %d ahead, %d ms", a, d);
                runFor(2000, what);
                set("return_immediately", 0);
                snprintf(what, sizeof(what), "off again, %d ahead, %d ms", a, d);
                runFor(1000, what);
            }
        // A longest wait: set by hand, then picked by BitXR.
        ahead = 1;
        g_rtSteady = true;
        auto avgWait = [&](int ms, const char* what, double least) {
            waitedNs = 0;
            waits = 0;
            runFor(ms, what, least);
            const double avg = waits ? waitedNs / 1e6 / waits : 0;
            printf("loop     waited %.2f ms on average\n", avg);
            return avg;
        };
        set("return_immediately", 1);
        drawMs = 4;
        for (double w : {0.0, 1.0, 3.0, 6.0}) {
            if (quick && w < 6) continue;
            set("max_wait_ms", w);
            runFor(2500, "wait settles", 60);
            char what[64];
            snprintf(what, sizeof(what), "wait %.0f ms", w);
            const double avg = avgWait(2000, what, 68);
            CHECK(std::fabs(avg - w) < 0.6, "loop: waited %.2f ms, not %.0f", avg, w);
        }
        // The wait absorbs late calls: frames still start on the beat.
        double shownPct = 0;
        auto uneven = [&](int ms, const char* what) {
            starts = unevenStarts = unevenShown = 0;
            runFor(ms, what, 60);
            const double pct = 100.0 * unevenStarts / std::max<int>(1, starts);
            shownPct = 100.0 * unevenShown / std::max<int>(1, starts);
            printf("loop     %.1f%% uneven starts, %.1f%% uneven display times\n", pct, shownPct);
            return pct;
        };
        hitMs = 4;
        hitEvery = 10;
        set("max_wait_ms", 0);
        runFor(1000, "late calls, settles", 60);
        const double without = uneven(4000, "every 10th call 4 ms late, no wait");
        set("max_wait_ms", 7);
        runFor(2500, "late calls, settles", 60);
        const double with = uneven(4000, "every 10th call 4 ms late, 7 ms");
        CHECK(without > 5 && with < 2, "loop: late calls aren't absorbed (%.1f%% uneven, %.1f%% without a wait)", with, without);
        CHECK(shownPct < 2, "loop: the app's display times follow its late calls (%.1f%%)", shownPct);
        if (!quick) {
        hitMs = 11;  // later than the wait: the beat must come back
        hitEvery = 150;
        runFor(6000, "now and then 11 ms late, 7 ms", 60);
        hitEvery = 0;
        runFor(2000, "late calls over", 65);
        const double backTo = avgWait(1500, "7 ms again", 68);
        CHECK(std::fabs(backTo - 7) < 0.8, "loop: the wait didn't come back (%.2f ms, not 7)", backTo);
        // More wait than the app's own work leaves room for: the frame rate must hold.
        set("max_wait_ms", 10);
        workMs = 7;
        avgWait(12000, "10 ms asked for, 7 ms of work", 68);
        workMs = 2;
        }
        hitEvery = 0;
        set("max_wait_ms", 0);
        set("max_wait_auto", 1);
        runFor(quick ? 4000 : 12000, "auto wait grows, 4 ms", 65);
        CHECK(avgWait(quick ? 1000 : 2000, "auto wait, 4 ms", 68) > 5, "loop: the auto wait didn't grow");
        if (part == 0 || part == 2) {
            // However it got there, the app is at most a refresh ahead of the runtime.
            // Two frames open when it asks for the next, as DCS often has.
            ahead = 2;
            drawMs = 10;  // so that the t-delta isn't 0
            {
            auto ahead = [&](const char* what) {
                aheadNs = aheadN = 0;
                runFor(2000, what, 65);
                const double ms = aheadN ? aheadNs / 1e6 / aheadN : 0;
                printf("loop     %.1f ms ahead of the runtime on average\n", ms);
                CHECK(ms > 0 && ms < 14.5, "loop: %.1f ms ahead of the runtime (%s)", ms, what);
            };
            runFor(1500, "gap closes", 60);
            ahead("how far ahead");
            // The time to spare, live: the t-delta goes with it, up and down.
            set("auto_down_ms", 14);
            const double spares[] = {16, 12, 5.5, 2.5};  // from about 18 a frame waits so long in xrEndFrame that the next one starts late
            for (int i = 0; i < 4; i++) {
                set("auto_spare_ms", spares[i]);
                runFor(1800, "another time to spare", 60);
                aheadNs = aheadN = 0, tookNs = 0;
                runFor(700, "at that time to spare", 60);
                const int n = std::max<int>(1, aheadN);
                const double at = aheadNs / 1e6 / n, took = tookNs / 1e6 / n, at9 = took - 9,
                             want = std::max({0.0, took + spares[i] - g_periodNs / 1e6, at9});  // at9: xrEndFrame at most 9 ms after the answer, aim()
                printf("loop     %.1f ms ahead, %.1f to spare, frames took %.1f ms: %.1f needed\n", at, spares[i], took, want);
                CHECK(at > want - 0.7 && at < want + 1.5, "loop: %.1f ms ahead, %.1f needed", at, want);
            }
            set("auto_spare_ms", 5.5);
            runFor(700, "back again", 60);
            // The runtime's display times jump by 5 ms, its answers don't. That isn't a
            // late GPU, and with steady_display_time the app's times hardly show it.
            for (const int steady : {0, 1}) {
                set("steady_display_time", steady);
                runFor(500, "display times settle", 60);
                worstShown = 0;
                aheadNs = aheadN = 0;
                g_rtOff = steady ? 0 : -5000000;
                runFor(2800, steady ? "display times jump, steady on" : "display times jump, steady off", 65);
                const double worst = worstShown / 1e6, off = shownOff / 1e6, ms = aheadNs / 1e6 / std::max<int>(1, aheadN);
                printf("loop     the app's worst step %.2f ms off, %.2f ms from the runtime's in the end; %.1f ms ahead\n", worst, off, ms);
                CHECK(steady ? worst < 0.2 : worst > 4, "loop: worst step of the app's display times %.2f ms off, steady %d", worst, steady);
                CHECK(std::fabs(off) < 1, "loop: the app's display time is %.2f ms from the runtime's", off);
                CHECK(ms < 6.5, "loop: %.1f ms ahead after the display times jumped", ms);
            }
            runFor(500, "settings read again", 60);  // that may hold up a frame, which isn't the jump's doing
            // The runtime's answers move by a refresh. Later: the start rhythm stays for
            // a second, then the extra frame goes. Earlier: right again at once.
            for (const int jump : {1, -1}) {
                g_rtJump = jump;
                starts = unevenStarts = 0;
                aheadNs = aheadN = 0;
                runFor(700, jump > 0 ? "answers a refresh later" : "answers a refresh earlier", 55);
                printf("loop     %.1f ms ahead, %d uneven starts\n", aheadNs / 1e6 / std::max<int>(1, aheadN), (int)unevenStarts);
                CHECK(unevenStarts <= 3, "loop: %d uneven starts after a jump", (int)unevenStarts);
                runFor(1800, "gap closes", 60);
                aheadNs = aheadN = 0;
                runFor(700, "after the jump", 60);
                const double ms = aheadNs / 1e6 / std::max<int>(1, aheadN);
                printf("loop     %.1f ms ahead\n", ms);
                CHECK(ms > 2 && ms < 9, "loop: %.1f ms ahead after a jump", ms);
            }
            drawMs = 16;
            runFor(1500, "too late for a while", 30);
            drawMs = 10;
            runFor(1500, "in time again", 50);
            runFor(1200, "gap closes", 60);
            ahead("how far ahead after an overload");
            }
            g_rtLate = true;
            runFor(2000, "uneven runtime, settles", 65);
            CHECK(uneven(3000, "uneven runtime") < 3, "loop: starts as uneven as the runtime's returns");
            g_rtLate = false;
            ahead = 1;
            drawMs = 4;
        }
        if (!quick) {
        drawMs = 12;
        runFor(14000, "auto wait, 12 ms", 65);
        {
            // The settings app's slider: the same wait, in shared memory.
            float shown = -1;
            if (HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, bitxr::kAutoWaitShmName)) {
                if (auto* v = (const bitxr::AutoWaitShared*)MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(bitxr::AutoWaitShared))) {
                    if (GetTickCount64() < v->updatedMs + 1000) shown = v->waitMs;
                    UnmapViewOfFile(v);
                }
                CloseHandle(h);
            }
            CHECK(shown >= 0 && shown <= 10, "loop: the auto wait isn't published (%.1f)", shown);
        }
        // Late frames with no wait at all (as while a flight loads) must not keep Auto at 0 afterwards.
        drawMs = 16;
        runFor(8000, "late with no wait", 30);
        drawMs = 4;
        runFor(8000, "auto wait grows after late frames", 65);
        CHECK(avgWait(1000, "auto wait soon after", 68) > 1, "loop: the auto wait stayed at 0 after late frames");
        runFor(8000, "auto wait grows again, 4 ms", 65);
        CHECK(avgWait(1000, "auto wait again, 4 ms", 68) > 1, "loop: the auto wait didn't grow again");
        }
        if (part == 0 || part == 3) {
        set("auto_down_ms", 14);
        drawMs = 16;  // every frame too late
        runFor(2000, "auto wait, frames too late", 30);
        waitJumps = 0;
        CHECK(avgWait(1000, "auto wait, too late", 30) < 0.5, "loop: the auto wait didn't go when frames came late");
        runFor(2000, "auto wait, still too late", 30);
        CHECK(waitJumps < 3, "loop: the wait jumped %d times in an overload", (int)waitJumps);
        drawMs = 4;  // and back, with no climb from the bottom
        runFor(5500, "auto wait, in time again", 60);
        CHECK(avgWait(1000, "auto wait, in time again", 68) > 5, "loop: the auto wait didn't come back after an overload");
        // A higher refresh rate: a shorter wait.
        for (const int hz : {90, 120}) {
            g_periodNs = 1000000000 / hz;
            drawMs = 3;
            workMs = 1;
            runFor(6000, hz == 90 ? "auto wait, 90 Hz" : "auto wait, 120 Hz", hz * 0.85);
            const double w = avgWait(1500, "auto wait, higher rate", hz * 0.93);
            const double top = 1000.0 / hz;
            CHECK(w > top * 0.5 && w < top, "loop: the auto wait is %.1f ms at %d Hz (%.1f and time in hand)", w, hz, top);
        }
        g_periodNs = 13888889;
        drawMs = 4;
        workMs = 2;
        set("auto_down_ms", 1.4);
        runFor(1500, "72 Hz again", 50);
        }
        if (part == 0 || part == 4) {
            // The GPU gets more to do: further ahead at once, down slowly once that is over.
            set("auto_down_ms", 3);
            set("auto_spare_ms", 12);  // so that it goes above one refresh
            auto ms = [&](int forMs, const char* what) {
                aheadNs = aheadN = 0;
                runFor(forMs, what, 65);
                const double v = aheadNs / 1e6 / std::max<int>(1, aheadN);
                printf("loop     %.1f ms ahead\n", v);
                return v;
            };
            runFor(2500, "GPU done early", 65);
            const double low = ms(700, "GPU done early");
            unevenStarts = 0;
            // How many of the runtime's own display times since that frame aren't a refresh apart.
            auto rtUneven = [&](int since) {
                int n = 0;
                for (int i = since + 1; i <= ended; i++)
                    n += std::llabs(g_rtDisplay[i % 4096] - g_rtDisplay[(i - 1) % 4096] - g_periodNs) > 2000000;
                return n;
            };
            const int stepFrom = ended;
            unevenShown = 0;
            gpuHitMs = 10;
            runFor(200, "GPU busier", 50);
            const double once = ms(200, "right after that");  // in one step
            CHECK(once > low + 6, "loop: only %.1f ms ahead 0.2 s after the GPU got busier, %.1f before", once, low);
            printf("loop     %d uneven display times with that step, %d of the runtime's\n", (int)unevenShown, rtUneven(stepFrom));
            CHECK(unevenShown <= rtUneven(stepFrom), "loop: %d uneven display times with a step of the t-delta", (int)unevenShown);
            runFor(1100, "GPU busier", 65);
            const double busy = ms(700, "GPU busier");
            gpuHitMs = 0;
            runFor(700, "GPU done early again", 65);
            const double soon = ms(300, "soon after");
            runFor(3500, "GPU done early again", 65);
            const double later = ms(700, "later");
            CHECK(low < 5.5 && busy > low + 2 && busy < 20, "loop: %.1f ms ahead with a busier GPU, %.1f before", busy, low);
            CHECK(soon > later + 0.8 && later < low + 0.7, "loop: %.1f ms ahead soon after a busy GPU, %.1f later, %.1f before", soon, later, low);
            CHECK(unevenStarts <= 4, "loop: %d uneven starts while the t-delta moved", (int)unevenStarts);
            // Far ahead, and then the app itself gets slower and still has each frame when it is
            // let go for the next: back down, though the GPU is done with them no earlier. Not to
            // the lowest: aim() keeps frames from coming 9 ms after the runtime's answer.
            gpuHitMs = 10;
            runFor(1500, "GPU busier", 65);
            const double top = ms(300, "GPU busier");
            gpuHitMs = 0;
            drawMs = 12;
            workMs = 4;
            runFor(3500, "slower app", 60);
            const double over = ms(500, "slower app");
            drawMs = 4;
            workMs = 2;
            CHECK(top > low + 2 && over < top - 5, "loop: %.1f ms ahead with a slower app, %.1f before", over, top);
            set("auto_spare_ms", 5.5);
            set("auto_down_ms", 1.4);
            // Now and then one slow frame, with the GPU nearly idle: the next ones start on time,
            // and the app's display times stay even.
            runFor(500, "GPU done early again", 50);
            starts = unevenStarts = unevenShown = 0;
            const int first = ended;
            slowEvery = 40;
            runFor(2500, "now and then one slow frame", 60);
            slowEvery = 0;
            // A frame that is too slow misses its refresh: the runtime's own times jump then, too.
            const int skipped = rtUneven(first);
            printf("loop     %d uneven starts, %d uneven display times in %d frames, %d of the runtime's\n", (int)unevenStarts, (int)unevenShown, (int)starts, skipped);
            CHECK(unevenStarts <= 10 && unevenShown <= skipped + 1, "loop: %d uneven starts, %d uneven display times after slow frames, %d of the runtime's", (int)unevenStarts, (int)unevenShown, skipped);
            // The app calls late now and then, more than half a refresh after its start: the
            // frames are for the same refreshes.
            runFor(300, "GPU done early again", 50);
            const int lateFrom = ended;
            starts = unevenStarts = unevenShown = 0;
            hitMs = 23;
            hitEvery = 30;
            runFor(1500, "now and then a late call", 55);
            hitEvery = 0;
            printf("loop     %d uneven starts, %d uneven display times, %d of the runtime's\n", (int)unevenStarts, (int)unevenShown, rtUneven(lateFrom));
            CHECK(unevenStarts >= 3, "loop: only %d uneven starts: the calls weren't late", (int)unevenStarts);
            CHECK(unevenShown <= rtUneven(lateFrom) + 1, "loop: %d uneven display times after late calls", (int)unevenShown);
            // More than the GPU can do: no more than two frames in the works.
            runFor(500, "GPU done early again", 50);
            gpuHitMs = 17;
            runFor(1000, "GPU overload", 40);
            gpuTwoOpen = 0;
            runFor(2000, "GPU overload", 45);
            const int open = gpuTwoOpen;
            set("max_wait_auto", 0);
            gpuTwoOpen = 0;
            runFor(600, "GPU overload, wait set by hand", 20);
            printf("loop     %d frames started with two still on the GPU; %d in a third of the time without Auto\n", open, (int)gpuTwoOpen);
            CHECK(open <= 3, "loop: %d frames started with two still on the GPU", open);
            gpuHitMs = 0;
            runFor(1000, "GPU done early again", 20);
        }
        set("max_wait_auto", 0);
        set("return_immediately", 0);
        g_rtSteady = false;
        const double steps[][2] = {{-2.5, -2.5}, {-0.5, -2.5}, {0, -2.5}, {-10, 0}, {0, 0},  {-10, 10}, {10, -10}, {-10, -10},
                                   {3, 5},       {-2.5, 2.5},  {0, 0},    {0, 5},   {0, -5}, {-5, -5},  {0, 0}};
        for (int a = 1; a <= 2; a++)
            for (int d : {4, 12}) {
                ahead = a;
                drawMs = d;
                for (auto& s : steps) {
                    if (quick) break;
                    set("wait_shift_ms", s[0]);
                    set("display_shift_ms", s[1]);
                    char what[64];
                    snprintf(what, sizeof(what), "%+.1f / %+.1f, %d ahead, %d ms", s[0], s[1], a, d);
                    runFor(1500, what, s[0] >= 10 ? 40 : 50);  // held 10 ms of every 13.9: some frames miss
                }
            }
        // Fast switching.
        ahead = 1;
        drawMs = 4;
        srand(1);
        for (int i = 0; i < (quick ? 16 : 60); i++) {
            set("wait_shift_ms", rand() % 2 ? -(rand() % 21) / 2.0 : 0);
            set("display_shift_ms", (rand() % 41 - 20) / 2.0);
            set("return_immediately", rand() % 2);
            set("max_wait_ms", rand() % 11);
            set("max_wait_auto", rand() % 2);
            Sleep(250);
        }
        set("return_immediately", 0);
        set("max_wait_ms", 0);
        runFor(1000, "after fast switching");
        printf("loop: %d frames, %d order errors, %d wrong display times, %d times not forward, smallest step %.2f ms, "
               "%d failed calls\n",
               (int)ended, (int)g_rtOrder, (int)g_rtWrongTime, (int)back, minStep / 1e6, (int)failed);
        CHECK(!g_rtOrder, "loop: the runtime got its calls out of order");
        CHECK(!g_rtWrongTime, "loop: the runtime got display times that aren't its own");
        CHECK(!back, "loop: display times went back or repeated");
        CHECK(!failed, "loop: calls failed");
        // The runtime hangs for 3.5 s: frames must come back, and the log must say where it was stuck.
        for (double shift : {0.0, -2.5, 99.0}) {  // 99: return immediately
            if (quick) break;
            set("return_immediately", shift == 99);
            set("wait_shift_ms", shift);
            set("display_shift_ms", 0);
            runFor(1500, "before a runtime hang");
            g_rtHang = 3500;
            Sleep(5000);
            runFor(1500, "after a runtime hang");
        }
        CHECK(!g_rtOrder, "loop: out of order after the hang");
        quit = true;
        mainThread.join();
        {
            std::lock_guard lock(m);
            stop = true;
            cv.notify_all();
        }
        render.join();
        PFN_xrEndSession xrEndSession = nullptr;
        gipa(instance, "xrEndSession", (PFN_xrVoidFunction*)&xrEndSession);
        xrEndSession(session);
        g_loop = false;
    }

    if (getenv("BITXR_HARNESS_PANEL")) {
        SetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", "71");
        XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        proj.viewCount = 2;
        proj.views = pv;
        const XrCompositionLayerBaseHeader* layers[] = {(const XrCompositionLayerBaseHeader*)&proj};
        int noLayerQuads = 0;
        uint32_t lightLoad = 0;
        std::function<void(uint32_t)> prepareLights;
        auto run = [&](int ms, bool empty = false) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            while (std::chrono::steady_clock::now() < until) {
                XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
                XrFrameState fs{XR_TYPE_FRAME_STATE};
                xrWaitFrame(session, &fwi, &fs);
                XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
                xrBeginFrame(session, &fbi);
                const float c[4] = {};
                ComPtr<ID3D11RenderTargetView> rtv;
                D3D11_RENDER_TARGET_VIEW_DESC rd = {DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_RTV_DIMENSION_TEXTURE2D};
                g_device->CreateRenderTargetView(scImages[0][0], &rd, &rtv);
                if (rtv) g_ctx->ClearRenderTargetView(rtv.Get(), c);
                if (lightLoad) prepareLights(lightLoad);
                XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
                fei.layerCount = empty ? 0 : 1;
                fei.layers = layers;
                CHECK(XR_SUCCEEDED(xrEndFrame(session, &fei)), "panel: xrEndFrame failed");
                if (empty) noLayerQuads += (int)(g_lastQuads.size() + g_lastMessages.size());
                g_ctx->Flush();
                Sleep(11);
            }
        };
        // DCS's step that prepares its lights, once per eye: short, or long with the flood lights on.
        ComPtr<ID3D11ComputeShader> lightCs;
        ComPtr<ID3D11UnorderedAccessView> lightUav[4];
        ComPtr<ID3D11Buffer> lightLoops;
        {
            const char* src = "RWBuffer<float> a : register(u0); RWBuffer<float> b : register(u1); RWBuffer<float> c : register(u2);"
                              " RWBuffer<float> d : register(u3); cbuffer C : register(b0) { uint n; };"
                              " [numthreads(64,1,1)] void cs(uint3 i : SV_DispatchThreadID) { float x = i.x;"
                              " [loop] for (uint k = 0; k < n; k++) x = sin(x + k); a[i.x % 64] = b[i.x % 64] = c[i.x % 64] = d[i.x % 64] = x; }";
            ComPtr<ID3DBlob> blob;
            CHECK(SUCCEEDED(D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, "cs", "cs_5_0", 0, 0, &blob, nullptr)), "panel: lights shader");
            if (blob) g_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &lightCs);
            for (auto& u : lightUav) {
                D3D11_BUFFER_DESC bd{64 * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS};
                ComPtr<ID3D11Buffer> buf;
                g_device->CreateBuffer(&bd, nullptr, &buf);
                D3D11_UNORDERED_ACCESS_VIEW_DESC vd{DXGI_FORMAT_R32_FLOAT, D3D11_UAV_DIMENSION_BUFFER};
                vd.Buffer.NumElements = 64;
                g_device->CreateUnorderedAccessView(buf.Get(), &vd, &u);
            }
            D3D11_BUFFER_DESC cb{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
            g_device->CreateBuffer(&cb, nullptr, &lightLoops);
        }
        prepareLights = [&](uint32_t loops) {
            const uint32_t c[4] = {loops};
            g_ctx->UpdateSubresource(lightLoops.Get(), 0, nullptr, c, 0, 0);
            ID3D11UnorderedAccessView *on[4], *none[4] = {};
            for (int i = 0; i < 4; i++) on[i] = lightUav[i].Get();
            g_ctx->CSSetShader(lightCs.Get(), nullptr, 0);
            g_ctx->CSSetConstantBuffers(0, 1, lightLoops.GetAddressOf());
            g_ctx->CSSetUnorderedAccessViews(0, 4, on, nullptr);
            for (int eye = 0; eye < 2; eye++) g_ctx->Dispatch(1563 + eye, 1, 1);  // the size differs per aircraft
            if (loops == 1) {  // a long step of another size isn't the lights
                const uint32_t other[4] = {20000};
                g_ctx->UpdateSubresource(lightLoops.Get(), 0, nullptr, other, 0, 0);
                g_ctx->Dispatch(1600, 1, 1);
            }
            g_ctx->CSSetUnorderedAccessViews(0, 4, none, nullptr);
        };
        // The brightest and the reddest-over-blue pixel of the row's value.
        auto lightsRow = [&](const char* bmp, int& bright, int& warm) {
            bright = warm = 0;
            if (g_lastQuads.size() != 1) return;
            auto* chain = (FakeSwapchain*)g_lastQuads[0].subImage.swapchain;
            const uint32_t last = (chain->next + (uint32_t)chain->images.size() - 1) % (uint32_t)chain->images.size();
            int pw, ph;
            auto px = readback(chain->images[last].Get(), 0, pw, ph);
            for (int y = 220; y < 242; y++)
                for (int x = 380; x < pw - 20; x++) {
                    const uint32_t v = px[(size_t)y * pw + x];
                    bright = std::max({bright, int(v & 255), int(v >> 8 & 255), int(v >> 16 & 255)});
                    warm = std::max(warm, int(v & 255) - int(v >> 16 & 255));
                }
            writeBmp(outDir + "\\" + bmp, px, pw, 0, 0, pw, ph);
        };
        const size_t before = g_fakeSwapchains.size();
        run(1200);
        CHECK(g_lastQuads.empty() && g_fakeSwapchains.size() == before, "panel: shown while off");
        writeIni(0, 0, false, "[panel]\nshow=1\n");
        run(5000);
        CHECK(g_lastEnd.layerCount == 2 && g_lastQuads.size() == 1 && g_lastProj.size() == 1,
              "panel: expected the app's layer and one quad, got %u layers", g_lastEnd.layerCount);
        if (g_lastQuads.size() == 1) {
            const XrCompositionLayerQuad& q = g_lastQuads[0];
            auto& o = q.pose.orientation;
            auto& at = q.pose.position;
            // Its front (+z of the quad) points at the head.
            const float fz[3] = {2 * (o.x * o.z + o.w * o.y), 2 * (o.y * o.z - o.w * o.x), 1 - 2 * (o.x * o.x + o.y * o.y)};
            const float len = std::sqrt(at.x * at.x + at.y * at.y + at.z * at.z);
            const float facing = -(fz[0] * at.x + fz[1] * at.y + fz[2] * at.z) / len;
            printf("panel: at (%.2f %.2f %.2f) m, %.2f x %.2f m, facing the head %.4f\n", at.x, at.y, at.z, q.size.width,
                   q.size.height, facing);
            CHECK(at.x < 0 && at.y > 0 && at.z < 0, "panel: not up and to the left");
            CHECK(facing > 0.999f, "panel: not facing the head");
            auto* chain = (FakeSwapchain*)q.subImage.swapchain;
            const uint32_t last = (chain->next + (uint32_t)chain->images.size() - 1) % (uint32_t)chain->images.size();
            int pw, ph;
            auto px = readback(chain->images[last].Get(), 0, pw, ph);
            int bright = 0, board = 0;
            for (uint32_t v : px) bright += (v >> 24) == 255, board += (v >> 24) == 204;
            printf("panel: %dx%d, %d opaque text pixels, %d board pixels\n", pw, ph, bright, board);
            CHECK(bright > 2000 && board > pw * 448 / 2, "panel: its picture is empty");
            int latency = 0;  // "37.0 ms", not "-"
            for (int y = 88; y < 114; y++)
                for (int x = 380; x < pw - 20; x++) latency += (px[(size_t)y * pw + x] & 255) > 200;
            printf("panel: latency %d bright pixels\n", latency);
            CHECK(latency > 250, "panel: no latency shown");
            CHECK((px[0] >> 24) == 0, "panel: its corner isn't clear");
            writeBmp(outDir + "\\panel.bmp", px, pw, 0, 0, pw, ph);
        }
        {
            int bright, warm;
            lightsRow("panel_lights_none.bmp", bright, warm);
            CHECK(bright < 150 && warm < 20, "panel: flood lights not gray without the step (%d, %d)", bright, warm);
            lightLoad = 1;
            run(3000);
            lightsRow("panel_lights_off.bmp", bright, warm);
            printf("panel: flood lights off: %d bright, %d warm\n", bright, warm);
            CHECK(bright > 60 && bright < 130 && warm < 20, "panel: flood lights not dark gray at 0%%");
            lightLoad = 20000;
            run(3000);
            lightsRow("panel_lights_on.bmp", bright, warm);
            printf("panel: flood lights on: %d bright, %d warm\n", bright, warm);
            CHECK(bright > 200, "panel: flood lights not coloured when on");
            lightLoad = 0;
        }
        // The memory lines: the same swapchain, more of it shown, and the top edge stays.
        if (g_lastQuads.size() == 1) {
            const XrCompositionLayerQuad was = g_lastQuads[0];
            CHECK(was.subImage.imageRect.extent.height == 448, "panel: %d rows shown, not 448", was.subImage.imageRect.extent.height);
            iniVrs = false;
            SetEnvironmentVariableA("BITXR_FAKE_SWAP", "888");
            SetEnvironmentVariableA("BITXR_FAKE_EVICT", "234");
            writeIni(0, 0, false, "[panel]\nshow=1\nmemory=1\n");
            for (int i = 0; i < 70; i++) {
                run(100);
                if (g_lastQuads.size() != 1) break;
            }
            CHECK(g_lastQuads.size() == 1, "panel: gone with the memory lines");
            if (g_lastQuads.size() == 1) {
                const XrCompositionLayerQuad& q = g_lastQuads[0];
                CHECK(q.subImage.swapchain == was.subImage.swapchain && q.subImage.imageRect.extent.height == 642,
                      "panel: %d rows shown with the memory lines, not 642", q.subImage.imageRect.extent.height);
                auto top = [](const XrCompositionLayerQuad& p) {
                    return std::asin(p.pose.position.y / 1.2f) + p.size.height / 2 / 1.2f;
                };
                CHECK(std::fabs(top(q) - top(was)) < 0.005f, "panel: its top moved by %.3f rad", top(q) - top(was));
                // The brightest pixel where a warning is: full, half gone while it fades, then nothing.
                auto warning = [&](const char* bmp, int baseline) {
                    auto* chain = (FakeSwapchain*)g_lastQuads.at(0).subImage.swapchain;
                    const uint32_t last = (chain->next + (uint32_t)chain->images.size() - 1) % (uint32_t)chain->images.size();
                    int pw, ph, red = 0;
                    auto px = readback(chain->images[last].Get(), 0, pw, ph);
                    for (int y = baseline - 18; y < baseline + 6; y++)
                        for (int x = 250; x < pw - 10; x++) red = std::max(red, int(px[(size_t)y * pw + x] & 255));
                    writeBmp(outDir + "\\" + bmp, px, pw, 0, 0, pw, ph);
                    return red;
                };
                const int full = warning("panel_memory.bmp", 460), evicting = warning("panel_memory.bmp", 492);
                SetEnvironmentVariableA("BITXR_FAKE_SWAP", "0");
                SetEnvironmentVariableA("BITXR_FAKE_EVICT", "0");
                run(8000);
                const int fading = warning("panel_fading.bmp", 460);
                run(4500);
                const int gone = warning("panel_swap_over.bmp", 460), evictGone = warning("panel_swap_over.bmp", 492);
                printf("panel: swapping %d, fading %d, gone %d; evicting %d, gone %d\n", full, fading, gone, evicting, evictGone);
                CHECK(evicting > 240 && evictGone < 40, "panel: evicting doesn't show and go");
                CHECK(full > 240 && fading < full - 40 && fading > gone + 20 && gone < 40, "panel: swapping doesn't show and fade");
            }
            SetEnvironmentVariableA("BITXR_FAKE_SWAP", nullptr);
            SetEnvironmentVariableA("BITXR_FAKE_EVICT", nullptr);
            iniVrs = true;
            writeIni(0, 0, false, "[panel]\nshow=1\n");
            run(2500);
            CHECK(g_lastQuads.size() == 1 && g_lastQuads[0].subImage.imageRect.extent.height == 448,
                  "panel: still tall without the memory lines");
        }
        // Switching settings or moving the panel must not make it blink: the
        // same swapchain, with numbers in it, on every frame.
        if (g_lastQuads.size() == 1) {
            const XrSwapchain was = g_lastQuads[0].subImage.swapchain;
            const float x = g_lastQuads[0].pose.position.x;
            iniVrs = false;
            writeIni(0, 0, false, "[panel]\nshow=1\nx_deg=20\nsize=1.5\n");
            int gone = 0;
            for (int i = 0; i < 100; i++) {
                run(10);
                gone += g_lastQuads.size() != 1 || g_lastQuads[0].subImage.swapchain != was;
            }
            iniVrs = true;
            CHECK(gone == 0, "panel: blinked on %d of 100 frames when a setting changed", gone);
            CHECK(x < 0 && g_lastQuads.size() == 1 && g_lastQuads[0].pose.position.x > 0, "panel: didn't move");
        }
        // A shortcut flips the overlay at once and writes the ini; not with
        // another modifier held, and only once while it is held.
        {
            auto keys = [&](const char* held, int ms) {
                SetEnvironmentVariableA("BITXR_FAKE_KEYS", held);
                run(ms);
            };
            auto shown = [&] { return GetPrivateProfileIntA("panel", "show", -1, timingIni.c_str()); };
            FILE* kf = fopen((timingIni + ".keys").c_str(), "w");
            fputs("[keys]\noverlay=Ctrl+Alt+F9\ngeometry=f10\n", kf);
            fclose(kf);
            keys("0", 1000);
            keys("17,16,18,120", 100);
            CHECK(g_lastQuads.size() == 1, "keys: Ctrl+Alt+Shift+F9 worked as Ctrl+Alt+F9");
            keys("0", 50);
            keys("17,18,120", 60);
            CHECK(g_lastQuads.empty(), "keys: Ctrl+Alt+F9 didn't hide the overlay");
            run(1000);
            CHECK(g_lastMessages.size() == 1, "keys: no message after a press");
            if (g_lastMessages.size() == 1) {
                const XrCompositionLayerQuad& q = g_lastMessages[0];
                auto& at = q.pose.position;
                printf("message: at (%.2f %.2f %.2f) m, %.2f x %.2f m\n", at.x, at.y, at.z, q.size.width, q.size.height);
                CHECK(at.y < -0.15f && at.y > -0.25f && at.z < -1.1f, "message: not a bit below straight ahead");
                auto* chain = (FakeSwapchain*)q.subImage.swapchain;
                const uint32_t last = (chain->next + (uint32_t)chain->images.size() - 1) % (uint32_t)chain->images.size();
                int mw, mh;
                auto px = readback(chain->images[last].Get(), 0, mw, mh);
                int bright = 0;
                for (uint32_t v : px) bright += (v >> 24) == 255;
                CHECK(bright > 300 && (px[(size_t)mw * (mh / 2)] >> 24) == 0, "message: its picture is wrong");
                writeBmp(outDir + "\\message.bmp", px, mw, 0, 0, mw, mh);
            }
            run(1300);
            CHECK(g_lastMessages.empty(), "keys: the message stayed longer than 2 s");
            CHECK(g_lastQuads.empty() && shown() == 0, "keys: the overlay came back, or the ini says %d", shown());
            keys("0", 50);
            keys("17,18,120", 50);
            keys("0", 1200);
            CHECK(g_lastQuads.size() == 1 && shown() == 1, "keys: Ctrl+Alt+F9 didn't bring the overlay back");
            const int vrs = GetPrivateProfileIntA("bitxr", "vrs", -1, timingIni.c_str());
            keys("121", 50);
            keys("0", 600);
            CHECK(GetPrivateProfileIntA("bitxr", "vrs", -1, timingIni.c_str()) == !vrs, "keys: F10 didn't switch Geometry");
            // Without the file the defaults count; an empty value means none.
            auto ssaoOff = [&] { return GetPrivateProfileIntA("effects", "ssao_off", 0, timingIni.c_str()); };
            DeleteFileA((timingIni + ".keys").c_str());
            keys("0", 1000);
            keys("17,119", 50);
            keys("0", 600);
            CHECK(ssaoOff() == 1, "keys: the default Ctrl+F8 didn't disable SSAO");
            auto sslrOff = [&] { return GetPrivateProfileIntA("effects", "sslr_off", 0, timingIni.c_str()); };
            keys("17,118", 50);
            keys("0", 600);
            CHECK(sslrOff() == 0, "keys: Ctrl+F7 works without being in keyboard.ini");
            kf = fopen((timingIni + ".keys").c_str(), "w");
            fputs("[keys]\nsslr_off=Ctrl+F7\n", kf);
            fclose(kf);
            keys("0", 1000);
            keys("17,118", 50);
            CHECK(g_lastMessages.size() == 1, "keys: no message after Ctrl+F7");
            keys("0", 600);
            CHECK(sslrOff() == 1, "keys: Ctrl+F7 in keyboard.ini didn't disable SSLR");
            kf = fopen((timingIni + ".keys").c_str(), "w");
            fputs("[keys]\nssao_off=\n", kf);
            fclose(kf);
            keys("0", 1000);
            keys("17,119", 50);
            keys("0", 600);
            CHECK(ssaoOff() == 1, "keys: Ctrl+F8 still worked when set to none");
            DeleteFileA((timingIni + ".keys").c_str());
        }
        run(300, true);
        CHECK(noLayerQuads == 0, "panel: submitted with a frame that has no layers");
        writeIni(0);
        run(1200);
        // The message keeps its swapchain and space for the next press.
        CHECK(g_lastQuads.empty() && g_fakeSwapchains.size() == before + 1 && g_spaces == 1, "panel: still there after switching it off");
        // A runtime that won't take the panel: the app's frames must go on.
        g_refuseQuads = true;
        writeIni(0, 0, false, "[panel]\nshow=1\n");
        run(2500);
        CHECK(g_lastEnd.layerCount == 1 && g_lastQuads.empty() && g_fakeSwapchains.size() == before + 1,
              "panel: refused by the runtime, but not dropped");
        g_refuseQuads = false;
        // Off and on again tries again; left on, the session's end cleans it up.
        writeIni(0);
        run(1000);
        writeIni(0, 0, false, "[panel]\nshow=1\n");
        run(2500);
        CHECK(g_lastQuads.size() == 1, "panel: not back after off and on");
        SetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", nullptr);
    }

    for (int i = 0; i < numSc; i++) xrDestroySwapchain(sc[i]);
    xrDestroySession(session);
    CHECK(g_spaces == 0, "%d reference spaces leaked", g_spaces);
    xrDestroyInstance(instance);
    CHECK(g_fakeSwapchains.empty(), "%zu runtime swapchains leaked", g_fakeSwapchains.size());

    if (g_rtStuck) {
        printf("FAIL: the fake runtime's xrWaitFrame waited 3 s for an xrBeginFrame (deadlock)\n");
        g_failures++;
    }
    printf(g_failures ? "%d FAILURE(S)\n" : "ALL CHECKS PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
