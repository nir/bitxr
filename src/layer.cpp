// bitxr: OpenXR API layer that adds foveated variable rate shading (NVIDIA,
// via NVAPI) to a D3D11 app's main eye passes. By default it never changes
// resolution or images: what the app renders goes to the runtime untouched.
// Optionally (downsample=1) it resamples eyes the app renders larger than a
// target size down to that size and submits those instead.
//
// Flow:
//   xrEnumerateViewConfigurationViews  remember the runtime's recommended size (unchanged)
//   xrCreateSession                    grab the app's D3D11 device, install the VRS hooks
//   xrCreateSwapchain                  track colour swapchain images
//   xrAcquire/ReleaseSwapchainImage    with vrs_debug, tint the image by rate before release
//   xrLocateViews                      eye centres from the FOV, for the VRS rings
//   xrSyncActions                      with [ptt] on, watch the controller buttons (ptt.h)
//   xrGetActionStateFloat/Vector2f     with [tilt] on, the controller's tilt as its thumbstick (tilt.h)
//   xrEndFrame                         per-eye image size from the projection views;
//                                      refresh the shading-rate images; downsample; stats

#include <windows.h>
#include <d3d11_1.h>
#include <d3d12.h>

#include "vulkan_copy.h"

#define XR_NO_PROTOTYPES
#define XR_USE_GRAPHICS_API_D3D12  // and D3D11, in CMakeLists.txt
#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "call_trace.h"
#include "config.h"
#include "ini_merge.h"
#include "fov.h"
#include "dump.h"
#include "eye_layer.h"
#include "gpu.h"
#include "log.h"
#include "pacing.h"
#include "display_shift.h"
#include "wait_shift.h"
#include "ptt.h"
#include "tilt.h"
#include "stats_panel.h"
#include "key_message.h"
#include "vrs.h"

namespace bitxr {
namespace {

constexpr const char* kLayerName = "XR_APILAYER_NIR_bitxr";

// ---------------------------------------------------------------- dispatch

struct Next {
    PFN_xrGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    PFN_xrDestroyInstance DestroyInstance = nullptr;
    PFN_xrCreateSession CreateSession = nullptr;
    PFN_xrDestroySession DestroySession = nullptr;
    PFN_xrCreateSwapchain CreateSwapchain = nullptr;
    PFN_xrDestroySwapchain DestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages = nullptr;
    PFN_xrEnumerateViewConfigurationViews EnumerateViewConfigurationViews = nullptr;
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage = nullptr;
    PFN_xrWaitSwapchainImage WaitSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage = nullptr;
    PFN_xrEndFrame EndFrame = nullptr;
    PFN_xrBeginFrame BeginFrame = nullptr;
    PFN_xrLocateViews LocateViews = nullptr;
    PFN_xrWaitFrame WaitFrame = nullptr;
    // Only when the runtime has XR_KHR_win32_convert_performance_counter_time
    // (bitxr enables it at instance creation if it can), for [pacing].
    PFN_xrConvertTimeToWin32PerformanceCounterKHR ConvertTimeToQpc = nullptr;
    // Push-to-talk.
    PFN_xrCreateAction CreateAction = nullptr;
    PFN_xrDestroyAction DestroyAction = nullptr;
    PFN_xrDestroyActionSet DestroyActionSet = nullptr;
    PFN_xrSuggestInteractionProfileBindings SuggestInteractionProfileBindings = nullptr;
    PFN_xrSyncActions SyncActions = nullptr;
    PFN_xrAttachSessionActionSets AttachSessionActionSets = nullptr;
    // Controller tilt.
    PFN_xrCreateActionSpace CreateActionSpace = nullptr;
    PFN_xrDestroySpace DestroySpace = nullptr;
    PFN_xrGetActionStateFloat GetActionStateFloat = nullptr;
    PFN_xrGetActionStateVector2f GetActionStateVector2f = nullptr;
    PFN_xrEndSession EndSession = nullptr;
};

// ---------------------------------------------------------------- state

struct Swapchain {
    XrSession session = XR_NULL_HANDLE;
    XrSwapchainCreateInfo info{};
    std::vector<ID3D11Texture2D*> images;  // owned by the runtime
    std::deque<uint32_t> acquired;
    int eye = -1;  // 0 left, 1 right, 2 both (side by side or array); -1 not seen in a frame yet
    int lastReleased = -1;

    // downsample=1: smaller runtime swapchain the eye images are resampled into.
    XrSwapchain output = XR_NULL_HANDLE;
    std::vector<ID3D11Texture2D*> outputImages;
    uint32_t outW = 0, outH = 0;
    bool outputFailed = false;

    // [fov] smear: a runtime swapchain covering the headset's whole view, DCS's picture in its middle.
    XrSwapchain smear = XR_NULL_HANDLE;
    std::vector<ID3D11Texture2D*> smearImages;
    uint32_t smearW = 0, smearH = 0;
    bool smearFailed = false;

    // Soft edges without the larger frame: drawn onto DCS's own picture as it releases it, where
    // the last frame showed it.
    bool fadeInPlace = false;
    XrRect2Di fadeRect{};
    int fadeBand[4] = {};
};

struct Session {
    ComPtr<ID3D11Device> device;
    Gpu gpu;
    bool ok = false;  // Direct3D 11: everything works
    // Direct3D 12 or Vulkan: only the overlay is drawn (and the view cut, which draws nothing).
    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D12CommandQueue> queue12;
    VulkanGpu vulkan;
    bool overlayOnly() const { return queue12 || vulkan.device; }
    QuadGpu overlayGpu() const { return {nullptr, device12.Get(), queue12.Get(), vulkan.device ? &vulkan : nullptr}; }
    uint64_t frames = 0;

    // Stats window (only used when stats_interval_sec > 0).
    LARGE_INTEGER windowStart{};
    uint64_t windowFrames = 0;
    // Per-eye rect of the most recent projection view (what DCS renders).
    int lastW = 0, lastH = 0;
    // Downsampling in the current stats window: views resampled, last sizes.
    uint64_t windowDown = 0;
    int downSrcW = 0, downSrcH = 0, downDstW = 0, downDstH = 0;
    bool loggedDepthChain = false;
    // [fov] smear: its GPU time, logged every 10 seconds.
    double smearMs = 0, smearMax = 0;  // summed over eyes; the most for one eye
    double smearCopyMs = 0;            // of that, copying DCS's picture into the frame
    // For the stats panel: each frame's time (both eyes), the last 200 frames.
    std::deque<float> smearHist;
    double smearPair = 0;
    int smearPairN = 0;
    uint64_t smearFrames = 0;
    LARGE_INTEGER smearStart{};
};

double secondsSince(const LARGE_INTEGER& t0) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return double(now.QuadPart - t0.QuadPart) / double(freq.QuadPart);
}

struct State {
    std::mutex mutex;
    Next next;
    XrInstance instance = XR_NULL_HANDLE;
    Config cfg;
    bool dcs = false;       // this game is DCS
    unsigned features = 0;  // of this game ([games])
    ConfigWatcher watcher;
    uint64_t seenConfigGen = 0;
    bool active = false;  // app matched
    // Runtime's recommended per-view size (primary stereo), as the app sees it.
    int recW[2] = {}, recH[2] = {};
    // [fov]: on for this run (fixed when DCS starts), and the headset's own view as last seen.
    // Atomic: xrLocateViews reads it without the mutex, which xrEndFrame holds for its GPU work.
    std::atomic<bool> fovOn{false};
    float headset[2][4] = {};
    bool headsetKnown = false, headsetSaved = false;
    double displayPeriodMs = 0;  // the headset's refresh, from xrWaitFrame
    // The tangents DCS gets (left, right, up, down), once the picture size is set: the smaller
    // eye's edges widened evenly on both sides so both eyes' pictures are the same size.
    bool fovTanSet = false;
    float fovTan[2][4] = {};
    // The offsets fovTan was set with, and fovTan moved by what the two offset sliders have
    // changed since: they stay live in flight. Same width and height, so same picture size.
    float fovOffH = 0, fovOffV = 0;
    float fovLive[2][4] = {};
    // The headset's own view in the latest xrLocateViews, before DCS's edges replace it.
    bool runFovSet = false;
    XrFovf runFov[2] = {};
    bool dumpPending = false;  // dump_frame changed: save the next frame

    std::unordered_map<XrSession, std::unique_ptr<Session>> sessions;
    std::unordered_map<XrSwapchain, std::unique_ptr<Swapchain>> swapchains;
};

State g;

// The folder this DLL is in, which has the example ini too.
std::wstring layerDir() {
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH] = {};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&layerDir), &self);
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring p = path;
    return p.substr(0, p.find_last_of(L"\\/"));
}

std::string exeName() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    int len = WideCharToMultiByte(CP_UTF8, 0, base, -1, nullptr, 0, nullptr, nullptr);
    std::string out(len > 0 ? len - 1 : 0, '\0');
    WideCharToMultiByte(CP_UTF8, 0, base, -1, out.data(), len, nullptr, nullptr);
    return out;
}

template <typename T>
const T* findInChain(const void* next, XrStructureType type) {
    auto* p = reinterpret_cast<const XrBaseInStructure*>(next);
    while (p) {
        if (p->type == type) return reinterpret_cast<const T*>(p);
        p = p->next;
    }
    return nullptr;
}

// ---------------------------------------------------------------- hooks

// [fov]: an edge as a tangent (left and down negative).
float edgeTan(int e, float deg) {
    const float t = std::tan(deg * 3.14159265f / 180.0f);
    return e == 0 || e == 3 ? -t : t;
}

// [fov]: fovTan slid sideways and up or down to where the offset sliders are now, within the
// headset's own view. g.mutex held.
void slideFov() {
    const fov::Shape s = fov::shape(g.cfg, g.headset);
    const float k = 3.14159265f / 180.0f;
    const float off[2] = {(s.offH - g.fovOffH) * k, (s.offV - g.fovOffV) * k};
    for (int i = 0; i < 2; i++)
        for (int a = 0; a < 2; a++) {
            const int lo = a ? 3 : 0, hi = a ? 2 : 1;  // left and right, then down and up
            const float low = g.fovTan[i][lo], high = g.fovTan[i][hi], mid = (low + high) / 2;
            float d = std::tan(std::atan(mid) + off[a]) - mid;
            d = std::min(d, std::max(0.0f, edgeTan(hi, g.headset[i][hi]) - high));
            d = std::max(d, std::min(0.0f, edgeTan(lo, g.headset[i][lo]) - low));
            g.fovLive[i][lo] = low + d, g.fovLive[i][hi] = high + d;
        }
}

// Remembers the recommended size (the downsampling target is a fraction of it). With
// [fov], the size shrinks with the view, at the same sharpness.
XrResult XRAPI_CALL hook_xrEnumerateViewConfigurationViews(XrInstance instance, XrSystemId systemId,
                                                           XrViewConfigurationType type, uint32_t capacity,
                                                           uint32_t* count, XrViewConfigurationView* views) {
    XrResult res = g.next.EnumerateViewConfigurationViews(instance, systemId, type, capacity, count, views);
    if (XR_SUCCEEDED(res) && views && capacity > 0 && type == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        std::lock_guard lock(g.mutex);
        // [fov]: each eye's picture at the headset's sharpness, then the smaller one widened to match.
        if (g.fovOn && g.headsetKnown && *count >= 2 && capacity >= 2) {
            float t[2][4], h[2][4], dens[2][2], px[2][2];  // dens: pixels per tangent unit; px: picture size
            for (int i = 0; i < 2; i++) {
                for (int e = 0; e < 4; e++) {
                    h[i][e] = edgeTan(e, g.headset[i][e]);
                    t[i][e] = edgeTan(e, fov::edge(g.cfg, g.headset, i, e));
                }
                dens[i][0] = views[i].recommendedImageRectWidth / (h[i][1] - h[i][0]);
                dens[i][1] = views[i].recommendedImageRectHeight / (h[i][2] - h[i][3]);
                px[i][0] = (t[i][1] - t[i][0]) * dens[i][0];
                px[i][1] = (t[i][2] - t[i][3]) * dens[i][1];
            }
            const uint32_t W = std::max(16u, uint32_t(std::max(px[0][0], px[1][0]) + 1) & ~1u);
            const uint32_t H = std::max(16u, uint32_t(std::max(px[0][1], px[1][1]) + 1) & ~1u);
            for (int i = 0; i < 2; i++) {
                // Half the missing pixels on each side; past the headset's own edge, the rest goes to the other side.
                auto widen = [&](float& lo, float& hi, float hLo, float hHi, float add) {
                    float a = add / 2;
                    float nlo = lo - a, nhi = hi + a;
                    if (nlo < hLo) nhi += hLo - nlo, nlo = hLo;
                    if (nhi > hHi) nlo -= nhi - hHi, nhi = hHi;
                    lo = std::max(nlo, hLo), hi = nhi;
                };
                widen(t[i][0], t[i][1], h[i][0], h[i][1], (W - px[i][0]) / dens[i][0]);
                widen(t[i][3], t[i][2], h[i][3], h[i][2], (H - px[i][1]) / dens[i][1]);
                memcpy(g.fovTan[i], t[i], sizeof(t[i]));
                // Some games ask on every frame: only what's new goes to the log.
                static std::string logged[2];
                char line[192];
                snprintf(line, sizeof(line), "fov: %s eye's picture %ux%u instead of %ux%u; tangents %.3f/%.3f/%.3f/%.3f",
                         i ? "right" : "left", W, H, views[i].recommendedImageRectWidth, views[i].recommendedImageRectHeight,
                         t[i][0], t[i][1], t[i][2], t[i][3]);
                if (logged[i] != line) logf("%s", (logged[i] = line).c_str());
                views[i].recommendedImageRectWidth = W;
                views[i].recommendedImageRectHeight = H;
            }
            const fov::Shape at = fov::shape(g.cfg, g.headset);
            g.fovOffH = at.offH, g.fovOffV = at.offV;
            memcpy(g.fovLive, g.fovTan, sizeof(g.fovTan));
            g.fovTanSet = true;
        }
        for (uint32_t i = 0; i < *count && i < capacity && i < 2; i++) {
            static bool told = false;
            if (g.fovOn && !g.headsetKnown && !told) {
                told = true;
                logf("fov: the headset's own view isn't known yet (open the headset setup in the app once): "
                     "full-size pictures this time");
            }
            g.recW[i] = (int)views[i].recommendedImageRectWidth;
            g.recH[i] = (int)views[i].recommendedImageRectHeight;
        }
    }
    return res;
}

XrResult XRAPI_CALL hook_xrCreateSession(XrInstance instance, const XrSessionCreateInfo* createInfo,
                                         XrSession* session) {
    XrResult res = g.next.CreateSession(instance, createInfo, session);
    if (XR_FAILED(res)) return res;

    auto* binding = findInChain<XrGraphicsBindingD3D11KHR>(createInfo->next, XR_TYPE_GRAPHICS_BINDING_D3D11_KHR);
    if (!binding) {
        auto* b12 = findInChain<XrGraphicsBindingD3D12KHR>(createInfo->next, XR_TYPE_GRAPHICS_BINDING_D3D12_KHR);
        // XR_KHR_vulkan_enable and _enable2 have the same structure and number.
        auto* bVk = findInChain<XrGraphicsBindingVulkanKHR>(createInfo->next, XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR);
        auto s = std::make_unique<Session>();
        if (b12) {
            s->device12 = b12->device;
            s->queue12 = b12->queue;
        } else if (!bVk || !s->vulkan.open(bVk->instance, bVk->physicalDevice, bVk->device, bVk->queueFamilyIndex, bVk->queueIndex)) {
            logf(bVk ? "session created, but its Vulkan lacks a function; BitXR draws nothing in it"
                     : "session created with neither Direct3D 11, 12 nor Vulkan; BitXR draws nothing in it");
            return res;
        }
        logf("session %p created, %s: only the overlay is drawn", (void*)*session, s->overlayGpu().name());
        Vrs::get().init(nullptr, false);  // for the GPU load
        std::lock_guard lock(g.mutex);
        g.sessions[*session] = std::move(s);
        return res;
    }

    auto s = std::make_unique<Session>();
    s->device = binding->device;
    s->ok = s->gpu.init(binding->device);
    Config cfg;  // a copy: the settings change under the mutex, on xrEndFrame's thread
    {
        std::lock_guard lock(g.mutex);
        cfg = g.cfg;
    }
    bool vrs = false;
    {
        Vrs::Bypass bypass;
        vrs = Vrs::get().init(binding->device, (g.features & kDcsOnly) != 0);
        if (vrs) Vrs::get().configure(cfg);
    }
    QueryPerformanceCounter(&s->windowStart);
    logf("session %p created, vrs %s", (void*)*session, vrs ? "ready" : "unavailable");

    std::lock_guard lock(g.mutex);
    Pacing::get().setDevice(binding->device);
    g.sessions[*session] = std::move(s);
    eyelayer::onSession(*session, createInfo->systemId);
    return res;
}

void destroySmear(Session* s, Swapchain& sc) {
    if (sc.smear == XR_NULL_HANDLE) return;
    if (s)
        for (auto* tex : sc.smearImages) s->gpu.forget(tex);
    g.next.DestroySwapchain(sc.smear);
    sc.smear = XR_NULL_HANDLE;
    sc.smearImages.clear();
    sc.smearW = sc.smearH = 0;
}

void destroyOutput(Session* s, Swapchain& sc) {
    destroySmear(s, sc);
    if (sc.output == XR_NULL_HANDLE) return;
    if (s)
        for (auto* tex : sc.outputImages) s->gpu.forget(tex);
    g.next.DestroySwapchain(sc.output);
    sc.output = XR_NULL_HANDLE;
    sc.outputImages.clear();
    sc.outW = sc.outH = 0;
}

XrResult XRAPI_CALL hook_xrDestroySession(XrSession session) {
    ptt::onDestroySession();
    tilt::onDestroySession();
    {
        std::lock_guard lock(g.mutex);
        auto it = g.sessions.find(session);
        Session* s = it != g.sessions.end() ? it->second.get() : nullptr;
        for (auto sit = g.swapchains.begin(); sit != g.swapchains.end();) {
            if (sit->second->session != session) {
                ++sit;
                continue;
            }
            destroyOutput(s, *sit->second);
            sit = g.swapchains.erase(sit);
        }
        if (it != g.sessions.end()) {
            it->second->gpu.shutdown();
            g.sessions.erase(it);
        }
        StatsPanel::get().sessionOver();
        for (int r = 0; r < KeyMessage::kRows; r++) KeyMessage::get(r).sessionOver();
        eyelayer::onDestroySession(session);
        Vrs::get().shutdown();
        Pacing::get().setDevice(nullptr);
    }
    calls::sessionOver();
    WaitShift::get().drain();
    DisplayShift::get().reset();
    logf("session %p destroyed", (void*)session);
    return g.next.DestroySession(session);
}

// The app's frame loop is over: no frame of it may reach into the next one.
XrResult XRAPI_CALL hook_xrEndSession(XrSession session) {
    calls::sessionOver();
    XrResult res = g.next.EndSession(session);
    WaitShift::get().drain();
    DisplayShift::get().reset();
    return res;
}

bool isTrackable(const XrSwapchainCreateInfo* ci) {
    return (ci->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) &&
           !(ci->usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && ci->sampleCount == 1 &&
           ci->faceCount == 1;
}

// Swapchains are created exactly as the app asks; bitxr only remembers their images.
XrResult XRAPI_CALL hook_xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* createInfo,
                                           XrSwapchain* swapchain) {
    XrResult res = g.next.CreateSwapchain(session, createInfo, swapchain);
    if (XR_FAILED(res) || !isTrackable(createInfo)) return res;
    {
        std::lock_guard lock(g.mutex);
        auto it = g.sessions.find(session);
        if (it == g.sessions.end() || !it->second->ok) return res;
    }

    auto sc = std::make_unique<Swapchain>();
    sc->session = session;
    sc->info = *createInfo;
    sc->info.next = nullptr;
    uint32_t n = 0;
    g.next.EnumerateSwapchainImages(*swapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (XR_SUCCEEDED(g.next.EnumerateSwapchainImages(*swapchain, n, &n,
                                                     reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()))))
        for (auto& img : imgs) sc->images.push_back(img.texture);

    logf("swapchain %p: %ux%u x%u format %lld usage 0x%llx, %u images", (void*)*swapchain, createInfo->width,
         createInfo->height, createInfo->arraySize, (long long)createInfo->format,
         (unsigned long long)createInfo->usageFlags, n);

    std::lock_guard lock(g.mutex);
    g.swapchains[*swapchain] = std::move(sc);
    return res;
}

XrResult XRAPI_CALL hook_xrDestroySwapchain(XrSwapchain swapchain) {
    {
        std::lock_guard lock(g.mutex);
        auto it = g.swapchains.find(swapchain);
        if (it != g.swapchains.end()) {
            auto sit = g.sessions.find(it->second->session);
            for (auto* tex : it->second->images) {
                if (sit != g.sessions.end()) sit->second->gpu.forget(tex);
                Vrs::get().forgetImage(tex);
            }
            destroyOutput(sit != g.sessions.end() ? sit->second.get() : nullptr, *it->second);
            g.swapchains.erase(it);
        }
    }
    return g.next.DestroySwapchain(swapchain);
}

XrResult XRAPI_CALL hook_xrAcquireSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* info,
                                                 uint32_t* index) {
    XrResult res = g.next.AcquireSwapchainImage(swapchain, info, index);
    if (XR_SUCCEEDED(res)) {
        std::lock_guard lock(g.mutex);
        auto it = g.swapchains.find(swapchain);
        if (it != g.swapchains.end()) it->second->acquired.push_back(*index);
    }
    return res;
}

// With vrs_debug on, tints the image by shading rate just before the app hands
// it to the runtime. The image is either one eye or a side-by-side pair; the
// matching mask is the same one the VRS hook binds for it.
void drawOverlay(Session& s, Swapchain& sc, uint32_t index) {
    if (index >= sc.images.size()) return;
    const int w = (int)sc.info.width, h = (int)sc.info.height;
    const bool tint = g.cfg.vrsDebug, border = g.cfg.ssaoShowBorder;
    ID3D11ShaderResourceView* mask = tint ? Vrs::get().maskSrvForImage(sc.images[index], w, h) : nullptr;
    ID3D11ShaderResourceView* rings = border ? Vrs::get().maskSrvForImage(sc.images[index], w, h, true) : nullptr;
    // vrs_cycle's number only goes on the eye images (not on other swapchains,
    // such as a quad layer), and only once DCS has shown which eye each one is.
    int step = sc.eye >= 0 ? Vrs::get().cycleStep() : -1;
    if (!mask && !rings && step < 0) return;
    Vrs::Bypass bypass;
    Vrs::get().disableOn(s.gpu.context());
    s.gpu.begin();
    // vrs_cycle: the step's number, in the same viewing direction for both eyes
    // (straight ahead, a bit up), so the two copies fuse into one. Each eye's
    // straight-ahead point is off the image centre (asymmetric lens FOV).
    const bool pair = sc.eye == 2 && sc.info.arraySize == 1;  // side-by-side
    auto drawDigits = [&](uint32_t slice, int eye, int x0, int ew) {
        float cx, cy;
        Vrs::get().eyeCenter(eye, cx, cy);
        s.gpu.digits(sc.images[index], (DXGI_FORMAT)sc.info.format, slice, x0 + (int)(cx * ew),
                     (int)((cy - 0.2f) * h), h / 12, step);
    };
    for (uint32_t slice = 0; slice < sc.info.arraySize; slice++) {
        if (mask)
            s.gpu.overlay(mask, sc.images[index], (DXGI_FORMAT)sc.info.format, slice, {0, 0, w, h},
                          g.cfg.vrsDebugAlpha, 0);
        if (rings)
            s.gpu.overlay(rings, sc.images[index], (DXGI_FORMAT)sc.info.format, slice, {0, 0, w, h}, 1.0f,
                          Vrs::get().ssaoSkipped() ? 3 : Vrs::get().stepDown() ? 2 : 1);
        if (step < 0) continue;
        if (pair)
            for (int e = 0; e < 2; e++) drawDigits(slice, e, e * (w / 2), w / 2);
        else if (sc.eye == 2)
            drawDigits(slice, slice < 2 ? (int)slice : 1, 0, w);  // array: slice = eye
        else
            drawDigits(slice, sc.eye, 0, w);
    }
    s.gpu.end();
    Vrs::get().invalidate(s.gpu.context());
}

XrResult XRAPI_CALL hook_xrReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* info) {
    {
        std::lock_guard lock(g.mutex);
        auto it = g.swapchains.find(swapchain);
        if (it != g.swapchains.end() && !it->second->acquired.empty()) {
            Swapchain& sc = *it->second;
            uint32_t index = sc.acquired.front();
            sc.acquired.pop_front();
            sc.lastReleased = (int)index;
            auto sit = g.sessions.find(sc.session);
            if (g.fovOn && sc.fadeInPlace && g.cfg.fovSmear > 0 && !g.cfg.fovNoseFix && !g.cfg.downsample &&
                index < sc.images.size() && sit != g.sessions.end() && sit->second->ok) {
                Session& s = *sit->second;
                const XrRect2Di& r = sc.fadeRect;
                Vrs::Bypass bypass;
                Vrs::get().disableOn(s.gpu.context());
                s.gpu.timerBegin();
                s.gpu.begin();
                s.gpu.fade(sc.images[index], (DXGI_FORMAT)sc.info.format, (int)sc.info.width, (int)sc.info.height,
                           {r.offset.x, r.offset.y, r.extent.width, r.extent.height}, sc.fadeBand);
                s.gpu.end();
                s.gpu.timerEnd();
                Vrs::get().invalidate(s.gpu.context());
            }
            if (((g.cfg.vrs && (g.cfg.vrsDebug || g.cfg.vrsCycle)) || g.cfg.ssaoShowBorder) && sit != g.sessions.end() && sit->second->ok)
                drawOverlay(*sit->second, sc, index);
        }
    }
    return g.next.ReleaseSwapchainImage(swapchain, info);
}

// Eye tracking, with whether there are any foveation rings to move.
void configureEyes(const Config& c) {
    if (g.features & kDcsOnly)
        eyelayer::configure(c.eye, c.vrs || (c.ssaoFoveate && !c.ssaoOff) || (c.xFoveate && !c.xOff));
}

// In DCS it is back on the thumbstick at every flight.
void configureTilt(const TiltSettings& t) {
    tilt::configure(t, g.dcs);
    const bool tilts = t.on[0] || t.on[1];
    ptt::watchFlights(g.dcs && tilts ? tilt::onNewFlight : nullptr);
    ptt::configureFire(g.dcs && t.triggerFires && t.on[1], tilt::rightFlies);
}

// Called with g.mutex held, only when the watcher published a new config.
void applyLiveConfig(const Config& n) {
    Config& c = g.cfg;
    if (n.games != c.games) logf("config: [games] changed; takes effect the next time the game starts");
    bool statsWasOn = c.statsIntervalSec > 0.0f;
    if (n.dumpFrame != 0 && n.dumpFrame != c.dumpFrame) g.dumpPending = true;
    if (n.downsample != c.downsample || n.downsampleScale != c.downsampleScale)
        logf("config: live now downsample=%d downsample_scale=%.3f", n.downsample, n.downsampleScale);
    c = n;
    keepOnly(c, g.features);
    if (g.fovTanSet) slideFov();
    Vrs::get().configure(c);
    StatsPanel::get().configure(c);
    Vrs::get().wantLights(c.panelShow && (g.features & kDcsOnly), c.panelLightsMin, c.panelLightsMax);
    Pacing::get().configure(c.pacingOn, c.pacingLive, c.pacingRecord);
    WaitShift::get().setMs(c.pacingWaitShiftMs);
    WaitShift::get().setImmediate(c.pacingReturnNow);
    WaitShift::get().setAuto(c.pacingAutoFall, c.pacingAutoClimbMs, c.pacingAutoRetrySec, c.pacingAutoMaxMs);
    WaitShift::get().setMaxWait(c.pacingMaxWaitMs, c.pacingMaxWaitAuto);
    DisplayShift::get().setMs(c.pacingDisplayShiftMs);
    calls::setTrace(c.pacingTrace);
    ptt::configure(c.ptt, c.pttKey, c.pttAircraft);
    configureTilt(c.tilt);
    configureEyes(c);
    bool statsOn = c.statsIntervalSec > 0.0f;
    for (auto& [h, s] : g.sessions) {
        if (!s->ok) continue;
        if (statsOn && !statsWasOn) {  // start a clean window
            Vrs::get().takePassCount();
            QueryPerformanceCounter(&s->windowStart);
            s->windowFrames = 0;
        }
    }
    logf("config: live now stats_interval_sec=%.1f", c.statsIntervalSec);
    logf("config: live now vrs=%d inner=%.1fdeg outer=%.1fdeg mid_rate=%s far_rate=%s require_depth=%d array_targets=%d debug=%d debug_alpha=%.2f "
         "center_x=%.1fdeg center_y=%.1fdeg near=%.2f",
         c.vrs, c.vrsInner, c.vrsOuter, toString(c.vrsMid), toString(c.vrsFar), c.vrsRequireDepth, c.vrsArrayTargets, c.vrsDebug,
         c.vrsDebugAlpha, c.vrsCenterX, c.vrsCenterY, c.vrsNear);
    logf("config: live now ssao_foveate=%d ssao_off=%d water_foveate=%d water_off=%d sslr_off=%d show_border=%d adaptive=%d", c.ssaoFoveate,
         c.ssaoOff, c.xFoveate, c.xOff, c.sslrOff, c.ssaoShowBorder, c.adaptive);
}

XrResult XRAPI_CALL hook_xrBeginFrame(XrSession session, const XrFrameBeginInfo* info) {
    // [pacing] wait_shift_ms < 0: held until xrEndFrame if the runtime hasn't let
    // this frame go yet.
    XrResult res = WaitShift::get().begin(g.next.BeginFrame, session, info);
    if (XR_SUCCEEDED(res)) {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        std::lock_guard lock(g.mutex);
        Vrs::get().beginFrame();
        if (Pacing::get().on()) {
            auto sit = g.sessions.find(session);
            Pacing::get().onBegin(sit != g.sessions.end() && sit->second->ok ? sit->second->gpu.context() : nullptr,
                                  t.QuadPart);
        }
    }
    return res;
}

// [pacing]: XrTime -> QPC through the runtime, when it can.
bool xrTimeToQpc(int64_t xrTime, int64_t* qpc) {
    if (!g.next.ConvertTimeToQpc) return false;
    LARGE_INTEGER li;
    if (XR_FAILED(g.next.ConvertTimeToQpc(g.instance, xrTime, &li))) return false;
    *qpc = li.QuadPart;
    return true;
}

// Unchanged for the app unless [pacing] wait_shift_ms moves when it returns
// (wait_shift.h); with [pacing] on, the time it was held and the predicted
// display time it got are recorded.
XrResult XRAPI_CALL hook_xrWaitFrame(XrSession session, const XrFrameWaitInfo* info, XrFrameState* state) {
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    int64_t release = 0;
    bool guessed = false;
    XrResult res = WaitShift::get().wait(g.next.WaitFrame, session, info, state, &release, &guessed);
    if (XR_SUCCEEDED(res) && state)  // [pacing] display_shift_ms: clockwork + shift instead of VD's time
        state->predictedDisplayTime =
            DisplayShift::get().onWait(state->predictedDisplayTime, state->predictedDisplayPeriod, guessed);
    if (XR_SUCCEEDED(res) && state) {
        std::lock_guard lock(g.mutex);
        if (Pacing::get().on())
            Pacing::get().onWait(t0.QuadPart, release, state->predictedDisplayTime, state->predictedDisplayPeriod);
        g.displayPeriodMs = double(state->predictedDisplayPeriod) / 1e6;
        tilt::onWaitFrame(state->predictedDisplayTime);
    }
    return res;
}

// Projection centre of a view in [0,1] image coordinates (y down).
void fovCenter(const XrFovf& f, float& cx, float& cy) {
    float l = std::tan(f.angleLeft), r = std::tan(f.angleRight);
    float u = std::tan(f.angleUp), d = std::tan(f.angleDown);
    cx = r != l ? -l / (r - l) : 0.5f;
    cy = u != d ? u / (u - d) : 0.5f;
}

XrResult XRAPI_CALL hook_xrLocateViews(XrSession session, const XrViewLocateInfo* info, XrViewState* state,
                                       uint32_t capacity, uint32_t* count, XrView* views) {
    XrResult res = g.next.LocateViews(session, info, state, capacity, count, views);
    // [fov]: DCS gets its own four edges per eye; the headset's own view is saved for the
    // picture size at the next start.
    if (g.fovOn && XR_SUCCEEDED(res) && views && capacity >= 2 && *count >= 2 &&
        info->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        float seen[2][4];
        for (int i = 0; i < 2; i++) {
            const XrFovf& f = views[i].fov;
            const float k = 180.0f / 3.14159265f;
            seen[i][0] = -f.angleLeft * k, seen[i][1] = f.angleRight * k, seen[i][2] = f.angleUp * k,
            seen[i][3] = -f.angleDown * k;
        }
        // What xrEndFrame and the settings share with this call, under the mutex: it
        // may come on another thread. The file is written after it is let go.
        float live[2][4], edges[2][4];
        bool tanSet, save;
        {
            std::lock_guard lock(g.mutex);
            g.runFov[0] = views[0].fov, g.runFov[1] = views[1].fov;
            g.runFovSet = true;
            save = !g.headsetSaved;
            g.headsetSaved = true;
            tanSet = g.fovTanSet;
            memcpy(live, g.fovLive, sizeof(live));
            for (int i = 0; i < 2; i++)
                for (int e = 0; e < 4; e++) edges[i][e] = fov::edge(g.cfg, seen, i, e);
        }
        if (save) {
            fov::writeHeadsetView(seen);
            logf("fov: the headset's view: left eye %.1f/%.1f/%.1f/%.1f, right eye %.1f/%.1f/%.1f/%.1f degrees", seen[0][0],
                 seen[0][1], seen[0][2], seen[0][3], seen[1][0], seen[1][1], seen[1][2], seen[1][3]);
        }
        for (int i = 0; i < 2; i++) {
            XrFovf& f = views[i].fov;
            if (tanSet) {  // as the picture size was set, within the headset's own view
                f.angleLeft = std::max(f.angleLeft, std::atan(live[i][0]));
                f.angleRight = std::min(f.angleRight, std::atan(live[i][1]));
                f.angleUp = std::min(f.angleUp, std::atan(live[i][2]));
                f.angleDown = std::max(f.angleDown, std::atan(live[i][3]));
                continue;
            }
            const float k = 3.14159265f / 180.0f;
            f.angleLeft = -edges[i][0] * k, f.angleRight = edges[i][1] * k;
            f.angleUp = edges[i][2] * k, f.angleDown = -edges[i][3] * k;
        }
    }
    if (XR_SUCCEEDED(res) && views && capacity >= 2 && Pacing::get().on()) {
        std::lock_guard lock(g.mutex);
        Pacing::get().onLocate(info->displayTime);
    }
    if (XR_SUCCEEDED(res) && views && capacity >= 2 && *count >= 2 &&
        info->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        float cxL, cyL, cxR, cyR;
        fovCenter(views[0].fov, cxL, cyL);
        fovCenter(views[1].fov, cxR, cyR);
        Vrs::get().setEyeCenters(cxL, cyL, cxR, cyR);
        float tan[2][4];
        for (int e = 0; e < 2; e++) {
            const XrFovf& f = views[e].fov;
            tan[e][0] = std::tan(f.angleLeft);
            tan[e][1] = std::tan(f.angleRight);
            tan[e][2] = std::tan(f.angleUp);
            tan[e][3] = std::tan(f.angleDown);
        }
        const XrVector3f& p0 = views[0].pose.position;
        const XrVector3f& p1 = views[1].pose.position;
        float ipd = std::sqrt((p1.x - p0.x) * (p1.x - p0.x) + (p1.y - p0.y) * (p1.y - p0.y) +
                              (p1.z - p0.z) * (p1.z - p0.z));
        Vrs::get().setEyeGeometry(tan, ipd);
    }
    return res;
}

void logStats(Session& s, double elapsed) {
    double vrsPasses = s.windowFrames ? double(Vrs::get().takePassCount()) / s.windowFrames : 0.0;
    char vrs[96];
    if (!Vrs::get().supported())
        snprintf(vrs, sizeof(vrs), "vrs unavailable");
    else if (!g.cfg.vrs)
        snprintf(vrs, sizeof(vrs), "vrs off");
    else
        snprintf(vrs, sizeof(vrs), "vrs on, %.1f passes/frame%s", vrsPasses, g.cfg.vrsDebug ? ", overlay" : "");

    char down[128] = "";
    if (g.cfg.downsample) {
        if (s.windowDown)
            snprintf(down, sizeof(down), " | downsample %dx%d -> %dx%d (lanczos)", s.downSrcW, s.downSrcH, s.downDstW,
                     s.downDstH);
        else
            snprintf(down, sizeof(down), " | downsample on, not needed (eye not larger than %.3f x recommended)",
                     g.cfg.downsampleScale);
    }
    logf("stats %.1fs: per-eye %dx%d | %s | %llu frames (%.1f fps)%s", elapsed, s.lastW, s.lastH, vrs,
         (unsigned long long)s.windowFrames, s.windowFrames / elapsed, down);
    s.windowDown = 0;
    QueryPerformanceCounter(&s.windowStart);
    s.windowFrames = 0;
}

// Creates (or re-creates at a new size) the runtime swapchain an app swapchain
// is downsampled into. g.mutex held.
bool ensureOutput(Session& s, Swapchain& sc, uint32_t w, uint32_t h) {
    if (sc.output != XR_NULL_HANDLE && sc.outW == w && sc.outH == h) return true;
    destroyOutput(&s, sc);
    if (sc.outputFailed) return false;
    XrSwapchainCreateInfo ci = sc.info;
    ci.next = nullptr;
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    ci.createFlags &= ~XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
    ci.width = w;
    ci.height = h;
    ci.mipCount = 1;
    XrResult res = g.next.CreateSwapchain(sc.session, &ci, &sc.output);
    if (XR_FAILED(res)) {
        logf("downsample: creating a %ux%u swapchain failed (%d); this eye is sent unchanged", w, h, res);
        sc.output = XR_NULL_HANDLE;
        sc.outputFailed = true;
        return false;
    }
    uint32_t n = 0;
    g.next.EnumerateSwapchainImages(sc.output, 0, &n, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    g.next.EnumerateSwapchainImages(sc.output, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
    for (auto& img : imgs) sc.outputImages.push_back(img.texture);
    sc.outW = w;
    sc.outH = h;
    logf("downsample: output swapchain %ux%u for app swapchain %ux%u", w, h, sc.info.width, sc.info.height);
    return true;
}

std::wstring dumpName(const char* what, int w, int h) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[128];
    swprintf(name, 128, L"dump_%02d%02d%02d_%hs_%dx%d.png", t.wHour, t.wMinute, t.wSecond, what, w, h);
    return logDir() + L"\\" + name;
}

// Storage for a rewritten frame (projection views pointing at the outputs).
struct FrameRewrite {
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    std::vector<XrCompositionLayerProjection> projs;
    std::vector<std::vector<XrCompositionLayerProjectionView>> views;
    XrFrameEndInfo info{};
};

// downsample=1: for every projection view the app rendered larger than the
// target (downsample_scale x recommended), resample it into a smaller runtime
// swapchain and point the view there. FOV and pose stay as they are. Returns
// true if anything was rewritten. g.mutex held.
bool downsampleFrame(Session& s, const XrFrameEndInfo* in, FrameRewrite& out, bool dump) {
    struct Job {
        Swapchain* sc;
        Rect src, dst;
    };
    std::vector<Job> jobs;
    out.projs.reserve(in->layerCount);
    out.views.reserve(in->layerCount);
    out.layers.assign(in->layers, in->layers + in->layerCount);
    for (uint32_t l = 0; l < in->layerCount; l++) {
        if (in->layers[l]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(in->layers[l]);
        std::vector<XrCompositionLayerProjectionView> views(proj->views, proj->views + proj->viewCount);
        bool changed = false;
        for (uint32_t v = 0; v < proj->viewCount && v < 2; v++) {
            auto& view = views[v];
            const XrRect2Di& r = view.subImage.imageRect;
            int tw = (int)std::lround(g.recW[v] * g.cfg.downsampleScale);
            int th = (int)std::lround(g.recH[v] * g.cfg.downsampleScale);
            // Only when the app renders larger than the target (2% slack).
            if (tw <= 0 || th <= 0 || r.extent.width <= tw * 1.02 || r.extent.height <= th * 1.02) continue;
            auto scit = g.swapchains.find(view.subImage.swapchain);
            if (scit == g.swapchains.end() || scit->second->lastReleased < 0) continue;
            Swapchain& sc = *scit->second;
            double sx = double(tw) / r.extent.width, sy = double(th) / r.extent.height;
            uint32_t ow = (uint32_t)std::lround(sc.info.width * sx), oh = (uint32_t)std::lround(sc.info.height * sy);
            if (!ensureOutput(s, sc, ow, oh)) continue;
            Rect dst{(int)std::lround(r.offset.x * sx), (int)std::lround(r.offset.y * sy), tw, th};
            dst.w = std::min(dst.w, (int)ow - dst.x);
            dst.h = std::min(dst.h, (int)oh - dst.y);
            if (view.next && !s.loggedDepthChain) {
                logf("downsample: projection views carry extension structs (e.g. depth); passed on unchanged");
                s.loggedDepthChain = true;
            }
            jobs.push_back({&sc, {r.offset.x, r.offset.y, r.extent.width, r.extent.height}, dst});
            view.subImage.swapchain = sc.output;
            view.subImage.imageRect = {{dst.x, dst.y}, {dst.w, dst.h}};
            // imageArrayIndex: the output has the app swapchain's array size.
            changed = true;
        }
        if (!changed) continue;
        out.views.push_back(std::move(views));
        XrCompositionLayerProjection p = *proj;
        p.views = out.views.back().data();
        out.projs.push_back(p);
        out.layers[l] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&out.projs.back());
    }
    if (jobs.empty()) return false;

    // Acquire each output once (a side-by-side swapchain has two views in one).
    std::vector<std::pair<Swapchain*, uint32_t>> acquired;
    auto outIndex = [&](Swapchain* sc) -> int {
        for (auto& [a, i] : acquired)
            if (a == sc) return (int)i;
        uint32_t i = 0;
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (XR_FAILED(g.next.AcquireSwapchainImage(sc->output, &ai, &i))) return -1;
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
        g.next.WaitSwapchainImage(sc->output, &wi);
        acquired.push_back({sc, i});
        return (int)i;
    };
    {
        Vrs::Bypass bypass;
        Vrs::get().disableOn(s.gpu.context());
        s.gpu.begin();
        for (auto& j : jobs) {
            int oi = outIndex(j.sc);
            if (oi < 0 || oi >= (int)j.sc->outputImages.size()) continue;
            const DXGI_FORMAT fmt = (DXGI_FORMAT)j.sc->info.format;
            for (uint32_t slice = 0; slice < j.sc->info.arraySize; slice++)
                s.gpu.downsample(j.sc->images[j.sc->lastReleased], fmt, slice, j.src, j.sc->outputImages[oi], fmt,
                                 slice, j.dst);
        }
        s.gpu.end();
        Vrs::get().invalidate(s.gpu.context());
    }
    if (dump) {
        const Job& j = jobs[0];
        int oi = outIndex(j.sc);
        dumpPng(s.gpu.device(), s.gpu.context(), j.sc->images[j.sc->lastReleased], 0, j.src,
                dumpName("eye0_dcs", j.src.w, j.src.h));
        if (oi >= 0)
            dumpPng(s.gpu.device(), s.gpu.context(), j.sc->outputImages[oi], 0, j.dst,
                    dumpName("eye0_downsampled", j.dst.w, j.dst.h));
    }
    for (auto& [sc, i] : acquired) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        g.next.ReleaseSwapchainImage(sc->output, &ri);
    }
    s.windowDown += jobs.size();
    s.downSrcW = jobs[0].src.w;
    s.downSrcH = jobs[0].src.h;
    s.downDstW = jobs[0].dst.w;
    s.downDstH = jobs[0].dst.h;
    out.info = *in;
    out.info.layers = out.layers.data();
    return true;
}

// Creates (or re-creates at a new size) the swapchain for one eye's smear. g.mutex held.
bool ensureSmear(Session& s, Swapchain& sc, uint32_t w, uint32_t h) {
    // As the offsets slide the view, the frame changes by some pixels: a swapchain a little
    // larger than the frame does, and a new one gets room to spare.
    if (sc.smear != XR_NULL_HANDLE && sc.smearW >= w && sc.smearH >= h && sc.smearW - w <= 192 && sc.smearH - h <= 192)
        return true;
    const bool again = sc.smear != XR_NULL_HANDLE;
    destroySmear(&s, sc);
    if (sc.smearFailed) return false;
    XrSwapchainCreateInfo ci = sc.info;
    ci.next = nullptr;
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.createFlags &= ~XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
    ci.width = w;
    ci.height = h;
    ci.mipCount = 1;
    ci.arraySize = 1;
    if (again) w += 64, h += 64, ci.width = w, ci.height = h;
    XrResult res = g.next.CreateSwapchain(sc.session, &ci, &sc.smear);
    if (XR_FAILED(res)) {
        logf("smear: creating a %ux%u swapchain failed (%d); DCS's picture is sent as it is", w, h, res);
        sc.smear = XR_NULL_HANDLE;
        sc.smearFailed = true;
        return false;
    }
    uint32_t n = 0;
    g.next.EnumerateSwapchainImages(sc.smear, 0, &n, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    g.next.EnumerateSwapchainImages(sc.smear, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
    for (auto& img : imgs) sc.smearImages.push_back(img.texture);
    sc.smearW = w;
    sc.smearH = h;
    logf("smear: swapchain %ux%u, %u images", w, h, n);
    return true;
}

// [fov] smear_deg > 0: each eye's picture goes into the middle of a frame just smear_deg
// wider on each side (within the headset's own view), at the same pixels per tangent, with
// the blurred, fading mirror around it; the view then reports that wider field of view. Only for DCS's usual
// one swapchain per eye. Returns true if anything was rewritten. g.mutex held.
bool smearFrame(Session& s, const XrFrameEndInfo* in, FrameRewrite& out) {
    if (!g.runFovSet) return false;
    // Its cost: the GPU time of each eye's work, read back a few frames later.
    for (double ms, copy; (ms = s.gpu.timerRead(&copy)) >= 0;) {
        s.smearPair += ms;
        if (++s.smearPairN == 2) {  // both eyes of one frame
            s.smearHist.push_back((float)s.smearPair);
            if (s.smearHist.size() > 200) s.smearHist.pop_front();
            s.smearPair = 0;
            s.smearPairN = 0;
        }
        s.smearMs += ms;
        s.smearMax = std::max(s.smearMax, ms);
        if (copy >= 0) s.smearCopyMs += copy;
    }
    if (!s.smearStart.QuadPart) QueryPerformanceCounter(&s.smearStart);
    if (double el = secondsSince(s.smearStart); el >= 10) {
        if (s.smearFrames)
            logf("smear: GPU time %.3f ms a frame on average for both eyes, of which the copy into the frame %.3f ms; "
                 "%.3f ms at most for one eye (%llu frames in %.0f s)",
                 s.smearMs / s.smearFrames, s.smearCopyMs / s.smearFrames, s.smearMax, (unsigned long long)s.smearFrames, el);
        s.smearMs = s.smearMax = s.smearCopyMs = 0;
        s.smearFrames = 0;
        QueryPerformanceCounter(&s.smearStart);
    }
    out.projs.reserve(in->layerCount);
    out.views.reserve(in->layerCount);
    out.layers.assign(in->layers, in->layers + in->layerCount);
    bool any = false, inPlace = false;
    for (uint32_t l = 0; l < in->layerCount; l++) {
        if (in->layers[l]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(in->layers[l]);
        if (proj->viewCount != 2 || proj->views[0].subImage.swapchain == proj->views[1].subImage.swapchain) continue;
        std::vector<XrCompositionLayerProjectionView> views(proj->views, proj->views + proj->viewCount);
        bool changed = false;
        for (int v = 0; v < 2; v++) {
            auto& view = views[v];
            auto scit = g.swapchains.find(view.subImage.swapchain);
            if (scit == g.swapchains.end() || scit->second->lastReleased < 0 || scit->second->info.arraySize != 1) continue;
            Swapchain& sc = *scit->second;
            const XrRect2Di& r = view.subImage.imageRect;
            const XrFovf& df = view.fov;     // what DCS drew
            const XrFovf& rf = g.runFov[v];  // the headset's own
            const float dt[4] = {std::tan(df.angleLeft), std::tan(df.angleRight), std::tan(df.angleUp), std::tan(df.angleDown)};
            if (dt[1] - dt[0] <= 0 || dt[2] - dt[3] <= 0) continue;
            const double px = r.extent.width / double(dt[1] - dt[0]), py = r.extent.height / double(dt[2] - dt[3]);
            // TEST (branch stencil2): the frame is DCS's picture with [fov] nose_fix plus 3.5 degrees
            // of black on the inner (nose) edge, within the headset's own view. Soft edges ([fov] fade_deg): the
            // picture itself fades to black over that many degrees inside each of its edges.
            const float inner = g.cfg.fovNoseFix ? 3.5f * 3.14159265f / 180.0f : 0.0f;
            const float want[4] = {v == 1 ? std::tan(std::max(df.angleLeft - inner, rf.angleLeft)) : dt[0],
                                   v == 0 ? std::tan(std::min(df.angleRight + inner, rf.angleRight)) : dt[1], dt[2], dt[3]};
            const int x0 = (int)std::lround(px * (dt[0] - want[0])), y0 = (int)std::lround(py * (want[2] - dt[2]));
            const int x1 = (int)std::lround(px * (want[1] - dt[1])), y1 = (int)std::lround(py * (dt[3] - want[3]));
            const uint32_t fw = (uint32_t)(r.extent.width + x0 + x1), fh = (uint32_t)(r.extent.height + y0 + y1);
            if (x0 < 0 || y0 < 0 || x0 + r.extent.width > (int)fw || y0 + r.extent.height > (int)fh) continue;
            int band[4] = {};  // the fade's width inside each edge, pixels
            if (g.cfg.fovSmear > 0) {
                const double deg = g.cfg.fovSmear * 3.14159265358979 / 180.0;
                for (int e = 0; e < 4; e++) {
                    const double t = std::fabs(dt[e]);
                    band[e] = (int)std::lround((e < 2 ? px : py) * (t - std::tan(std::atan(t) - deg)));
                }
            }
            // No nose strip: the soft edges go straight onto DCS's picture, with no copy (see
            // hook_xrReleaseSwapchainImage).
            sc.fadeInPlace = !g.cfg.fovNoseFix && g.cfg.fovSmear > 0 && sc.info.sampleCount == 1 &&
                             (sc.info.usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT);
            if (sc.fadeInPlace) {
                sc.fadeRect = r;
                std::copy(band, band + 4, sc.fadeBand);
                inPlace = true;
                continue;
            }
            // Nothing to add and nothing to fade: DCS's picture goes on untouched.
            if (g.cfg.fovSmear <= 0 && fw <= (uint32_t)r.extent.width + 2 && fh <= (uint32_t)r.extent.height + 2) continue;
            if (!ensureSmear(s, sc, fw, fh)) continue;
            uint32_t idx = 0;
            XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            if (XR_FAILED(g.next.AcquireSwapchainImage(sc.smear, &ai, &idx)) || idx >= sc.smearImages.size()) continue;
            XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
            g.next.WaitSwapchainImage(sc.smear, &wi);
            {
                Vrs::Bypass bypass;
                Vrs::get().disableOn(s.gpu.context());
                s.gpu.timerBegin();
                s.gpu.begin();
                s.gpu.smear(sc.images[sc.lastReleased], (DXGI_FORMAT)sc.info.format,
                            {r.offset.x, r.offset.y, r.extent.width, r.extent.height}, sc.smearImages[idx], (int)fw,
                            (int)fh, x0, y0, band, v);
                s.gpu.end();
                s.gpu.timerEnd();
                Vrs::get().invalidate(s.gpu.context());
            }
            XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            g.next.ReleaseSwapchainImage(sc.smear, &ri);
            if (view.next && !s.loggedDepthChain) {
                logf("smear: projection views carry extension structs (e.g. depth); left out for the smeared views");
                s.loggedDepthChain = true;
            }
            view.next = nullptr;  // a depth picture would no longer match
            view.subImage.swapchain = sc.smear;
            view.subImage.imageRect = {{0, 0}, {(int32_t)fw, (int32_t)fh}};
            view.subImage.imageArrayIndex = 0;
            // The angles exactly as the whole pixels give them.
            view.fov = {(float)std::atan(dt[0] - x0 / px), (float)std::atan(dt[1] + x1 / px),
                        (float)std::atan(dt[2] + y0 / py), (float)std::atan(dt[3] - y1 / py)};
            changed = true;
        }
        if (!changed) continue;
        out.views.push_back(std::move(views));
        XrCompositionLayerProjection p = *proj;
        p.views = out.views.back().data();
        out.projs.push_back(p);
        out.layers[l] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&out.projs.back());
        any = true;
    }
    if (any || inPlace) s.smearFrames++;
    if (!any) return false;
    out.info = *in;
    out.info.layers = out.layers.data();
    return true;
}

using Messages = std::array<const XrCompositionLayerBaseHeader*, KeyMessage::kRows>;  // null: none in that row

// The overlay and the key messages for this frame, as layers of their own. shown: the frame has
// layers. g.mutex held.
void overlayLayers(XrSession session, Session& s, const QuadGpu& gpu, bool shown, const XrCompositionLayerBaseHeader*& panel,
                   Messages& messages) {
    if (StatsPanel& p = StatsPanel::get(); p.on()) {
        Vrs::Bypass bypass;
        if (p.onEnd()) {
            StatsPanel::Status st;
            st.gpuLoad = Vrs::get().readGpuLoad();
            st.pacingWait = WaitShift::get().maxWaitNow();
            st.geometry = g.cfg.vrs && Vrs::get().supported();
            st.effects = (g.cfg.ssaoFoveate || g.cfg.xFoveate) && Vrs::get().supported();
            st.ssaoOff = g.cfg.ssaoOff;
            st.adaptive = g.cfg.adaptive;
            st.stepDown = Vrs::get().stepDown();
            st.perfForce = g.cfg.fxPerfForce;
            st.ssaoSkipped = Vrs::get().ssaoSkipped();
            // The step that prepares the lights is about 1 / 1.6 of what they cost (0.65 of 1.04 ms, traced), less with many on.
            if (const double ms = Vrs::get().lightsMs(); ms >= 0 && g.displayPeriodMs > 0)
                st.floodLights = ms * 1.6 / g.displayPeriodMs * 100;
            if (g.fovOn && g.cfg.fovSmear > 0 && !s.smearHist.empty()) {
                std::vector<float> h(s.smearHist.begin(), s.smearHist.end());
                std::nth_element(h.begin(), h.begin() + h.size() / 2, h.end());
                st.smearMs = h[h.size() / 2];
            } else if (!(g.fovOn && g.cfg.fovSmear > 0)) {
                s.smearHist.clear();
                s.smearPair = 0;
                s.smearPairN = 0;
            }
            p.onStatus(st);
        }
        // Not on a frame without layers (nothing is shown then).
        if (shown) panel = p.layer(session, gpu);
    }
    for (int r = 0; r < KeyMessage::kRows; r++)
        if (KeyMessage& m = KeyMessage::get(r); m.active() && shown) {
            Vrs::Bypass bypass;
            messages[r] = m.layer(session, gpu);
        }
}

// Without downsampling, frames go to the runtime unchanged; this only reads
// the projection views.
XrResult XRAPI_CALL hook_xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
    // The display time VD gave this frame, if BitXR handed DCS another one
    // ([pacing] display_shift_ms). With wait_shift_ms < 0 it is known only once
    // VD has let the frame go, below.
    int64_t vdDisplay = DisplayShift::get().original(frameEndInfo->displayTime);
    const bool early = WaitShift::get().endingEarlyFrame();
    ID3D11DeviceContext* context = nullptr;
    FrameRewrite rewrite;
    bool rewritten = false;
    const XrCompositionLayerBaseHeader* panel = nullptr;
    Messages messages = {};
    {
        std::lock_guard lock(g.mutex);
        if (uint64_t gen = g.watcher.generation(); gen != g.seenConfigGen) {  // one atomic load per frame
            g.seenConfigGen = gen;
            applyLiveConfig(g.watcher.take());
        }
        std::optional<Config> pressed;  // the settings after a shortcut; no copy of them on other frames
        if (const std::string said = pollHotkeys(g.cfg, pressed); pressed) {
            applyLiveConfig(*pressed);
            KeyMessage::get(KeyMessage::kMiddle).show(said);
        }
        for (int h = 0; h < 2; h++)
            if (const tilt::Message m = tilt::takeMessage(h); !m.text.empty())
                KeyMessage::get(h ? KeyMessage::kRight : KeyMessage::kLeft).show(m.text, m.ms);
        if (const std::string said = eyelayer::takeMessage(); !said.empty()) KeyMessage::get(KeyMessage::kMiddle).show(said);
        auto sit = g.sessions.find(session);
        if (sit != g.sessions.end() && sit->second->ok) context = sit->second->gpu.context();
        if (Pacing::get().on()) {
            LARGE_INTEGER t;
            QueryPerformanceCounter(&t);
            Pacing::get().onEnd(context, t.QuadPart, frameEndInfo->displayTime, early ? 0 : vdDisplay);
        }
        if (sit != g.sessions.end() && sit->second->ok) {
            Session& s = *sit->second;
            for (uint32_t l = 0; l < frameEndInfo->layerCount; l++) {
                if (frameEndInfo->layers[l]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
                auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(frameEndInfo->layers[l]);
                if (!proj->viewCount) continue;
                const XrRect2Di& r = proj->views[0].subImage.imageRect;
                s.lastW = r.extent.width;
                s.lastH = r.extent.height;
                Vrs::get().setEyeSize(s.lastW, s.lastH);
                // Which eye each swapchain shows (once per swapchain), for apps
                // that render straight into per-eye swapchain images.
                for (uint32_t v = 0; v < proj->viewCount && v < 2; v++) {
                    auto scit = g.swapchains.find(proj->views[v].subImage.swapchain);
                    if (scit == g.swapchains.end() || scit->second->eye >= 0) continue;
                    Swapchain& sc = *scit->second;
                    bool shared = proj->viewCount >= 2 && proj->views[0].subImage.swapchain ==
                                                              proj->views[1].subImage.swapchain;
                    sc.eye = shared ? 2 : (int)v;
                    if (!shared)
                        for (auto* tex : sc.images) Vrs::get().setImageEye(tex, (int)v);
                    logf("swapchain %p shows %s", (void*)proj->views[v].subImage.swapchain,
                         shared ? "both eyes" : v == 0 ? "the left eye" : "the right eye");
                }
                break;
            }
            // Eye tracking: the rings to where the eyes look, at the runtime's own display time.
            if (GazeRings rings; eyelayer::onEndFrame(session, early ? frameEndInfo->displayTime : vdDisplay,
                                                      g.next.LocateViews, GetTickCount64(), g.cfg.statsIntervalSec, rings))
                Vrs::get().setGaze(rings);
            {
                Vrs::Bypass bypass;
                Vrs::get().prepare();  // shading-rate images for the next frame's eye passes
            }
            Vrs::get().endFrame();  // per-pass GPU timing (vrs_trace=3 only)
            overlayLayers(session, s, {context}, frameEndInfo->layerCount > 0, panel, messages);
            const bool dump = g.dumpPending;
            g.dumpPending = false;
            if (g.cfg.downsample) rewritten = downsampleFrame(s, frameEndInfo, rewrite, dump);
            else if (g.fovOn) rewritten = smearFrame(s, frameEndInfo, rewrite);
            if (dump && !rewritten) {  // not downsampling: dump what the app rendered
                for (uint32_t l = 0; l < frameEndInfo->layerCount; l++) {
                    if (frameEndInfo->layers[l]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
                    auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(frameEndInfo->layers[l]);
                    if (!proj->viewCount) continue;
                    auto scit = g.swapchains.find(proj->views[0].subImage.swapchain);
                    if (scit == g.swapchains.end() || scit->second->lastReleased < 0) break;
                    const XrRect2Di& r = proj->views[0].subImage.imageRect;
                    dumpPng(s.gpu.device(), s.gpu.context(), scit->second->images[scit->second->lastReleased],
                            proj->views[0].subImage.imageArrayIndex,
                            {r.offset.x, r.offset.y, r.extent.width, r.extent.height},
                            dumpName("eye0_dcs", r.extent.width, r.extent.height));
                    break;
                }
            }
            if (s.frames++ == 0) logf("first frame: per-eye %dx%d", s.lastW, s.lastH);
            s.windowFrames++;
            if (g.cfg.statsIntervalSec > 0.0f) {
                double elapsed = secondsSince(s.windowStart);
                if (elapsed >= g.cfg.statsIntervalSec) logStats(s, elapsed);
            }
        } else if (sit != g.sessions.end() && sit->second->overlayOnly()) {
            Session& s = *sit->second;
            if (s.frames++ == 0) logf("first frame, %s", s.overlayGpu().name());
            overlayLayers(session, s, s.overlayGpu(), frameEndInfo->layerCount > 0, panel, messages);
        }
    }
    // [pacing] wait_shift_ms < 0: waits here for VD to let the frame go (with the
    // GPU already at work on it), and hands it in with VD's own display time.
    XrFrameEndInfo out = rewritten ? rewrite.info : *frameEndInfo;
    const XrFrameEndInfo plain = out;
    std::vector<const XrCompositionLayerBaseHeader*> withPanel;
    const bool said = std::any_of(messages.begin(), messages.end(), [](auto* m) { return m != nullptr; });
    if (panel || said) {
        withPanel.assign(out.layers, out.layers + out.layerCount);
        if (panel) withPanel.push_back(panel);
        for (auto* m : messages)
            if (m) withPanel.push_back(m);  // over the panel
        out.layers = withPanel.data();
        out.layerCount = (uint32_t)withPanel.size();
    }
    WaitShift::get().markGpu(context);
    WaitShift::End end = WaitShift::get().beforeEnd(g.next.BeginFrame, [&] {
        if (context) context->Flush();
    });
    XrResult res = end.res;
    if (end.early && end.display) {
        vdDisplay = end.display;
        std::lock_guard lock(g.mutex);
        Pacing::get().setVdTime(vdDisplay);
    }
    if (!end.drop && XR_SUCCEEDED(res)) {
        out.displayTime = vdDisplay;
        res = g.next.EndFrame(session, &out);
        if ((panel || said) && (res == XR_ERROR_LAYER_INVALID || res == XR_ERROR_LAYER_LIMIT_EXCEEDED ||
                      res == XR_ERROR_VALIDATION_FAILURE || res == XR_ERROR_SWAPCHAIN_RECT_INVALID)) {
            {
                std::lock_guard lock(g.mutex);
                if (panel) StatsPanel::get().refused(res);
                for (int r = 0; r < KeyMessage::kRows; r++)
                    if (messages[r]) KeyMessage::get(r).refused(res);
            }
            out.layers = plain.layers;  // hand the frame in again as the app made it
            out.layerCount = plain.layerCount;
            res = g.next.EndFrame(session, &out);
        }
    }
    WaitShift::get().afterEnd();
    return res;
}

// Push-to-talk (ptt.h) only watches these five: what the app asks for goes to the
// runtime unchanged.
XrResult XRAPI_CALL hook_xrCreateAction(XrActionSet set, const XrActionCreateInfo* info, XrAction* action) {
    XrResult res = g.next.CreateAction(set, info, action);
    if (XR_SUCCEEDED(res)) {
        ptt::onCreateAction(set, info, *action);
        tilt::onCreateAction(info, *action);
    }
    return res;
}

XrResult XRAPI_CALL hook_xrDestroyAction(XrAction action) {
    ptt::onDestroyAction(action);
    tilt::onDestroyAction(action);
    return g.next.DestroyAction(action);
}

XrResult XRAPI_CALL hook_xrDestroyActionSet(XrActionSet set) {
    ptt::onDestroyActionSet(set);
    return g.next.DestroyActionSet(set);
}

XrResult XRAPI_CALL hook_xrSuggestInteractionProfileBindings(XrInstance instance,
                                                             const XrInteractionProfileSuggestedBinding* suggested) {
    XrResult res = tilt::suggestBindings(instance, suggested, g.next.SuggestInteractionProfileBindings);
    if (XR_SUCCEEDED(res)) {
        ptt::onSuggestBindings(suggested);
        tilt::onSuggestBindings(suggested);
        eyelayer::onSuggest(suggested);
    }
    return res;
}

// Controller tilt and eye tracking each add an action set of their own to these two, where they are on.
XrResult XRAPI_CALL attachWithEyes(XrSession session, const XrSessionActionSetsAttachInfo* info) {
    return eyelayer::attach(session, info, g.next.AttachSessionActionSets);
}

XrResult XRAPI_CALL syncWithEyes(XrSession session, const XrActionsSyncInfo* info) {
    return eyelayer::sync(session, info, g.next.SyncActions);
}

XrResult XRAPI_CALL hook_xrAttachSessionActionSets(XrSession session, const XrSessionActionSetsAttachInfo* info) {
    return tilt::attachActionSets(session, info, attachWithEyes);
}

XrResult XRAPI_CALL hook_xrSyncActions(XrSession session, const XrActionsSyncInfo* info) {
    XrResult res = tilt::syncActions(session, info, syncWithEyes);
    if (XR_SUCCEEDED(res)) {
        ptt::onSync(session, info, res);
        tilt::onSync(session);
    }
    return res;
}

// Controller tilt (tilt.h): the app's pose spaces are noted, and its thumbstick
// values replaced where that is on.
XrResult XRAPI_CALL hook_xrCreateActionSpace(XrSession session, const XrActionSpaceCreateInfo* info, XrSpace* space) {
    XrResult res = g.next.CreateActionSpace(session, info, space);
    if (XR_SUCCEEDED(res)) tilt::onCreateActionSpace(session, info, *space);
    return res;
}

XrResult XRAPI_CALL hook_xrDestroySpace(XrSpace space) {
    tilt::onDestroySpace(space);
    return g.next.DestroySpace(space);
}

XrResult XRAPI_CALL hook_xrGetActionStateFloat(XrSession session, const XrActionStateGetInfo* info,
                                               XrActionStateFloat* state) {
    XrResult res = g.next.GetActionStateFloat(session, info, state);
    if (XR_SUCCEEDED(res)) tilt::onState(info, state);
    return res;
}

XrResult XRAPI_CALL hook_xrGetActionStateVector2f(XrSession session, const XrActionStateGetInfo* info,
                                                  XrActionStateVector2f* state) {
    XrResult res = g.next.GetActionStateVector2f(session, info, state);
    if (XR_SUCCEEDED(res)) tilt::onState(info, state);
    return res;
}

XrResult XRAPI_CALL hook_xrDestroyInstance(XrInstance instance) {
    g.watcher.stop();
    ptt::shutdown();
    tilt::shutdown();
    {
        std::lock_guard lock(g.mutex);
        StatsPanel::get().shutdown();
        for (int r = 0; r < KeyMessage::kRows; r++) KeyMessage::get(r).shutdown();
        g.swapchains.clear();
        g.sessions.clear();
        eyelayer::shutdown();
        g.active = false;
        g.instance = XR_NULL_HANDLE;
    }
    logf("instance destroyed");
    return g.next.DestroyInstance(instance);
}

XrResult XRAPI_CALL hook_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    if (!g.next.GetInstanceProcAddr) return XR_ERROR_HANDLE_INVALID;
    XrResult res = g.next.GetInstanceProcAddr(instance, name, function);
    if (XR_FAILED(res) || !g.active) return res;

#define BITXR_HOOK(fn)                                                                        \
    if (strcmp(name, "xr" #fn) == 0) {                                                         \
        *function = calls::wrapApp(name, reinterpret_cast<PFN_xrVoidFunction>(hook_xr##fn));   \
        return res;                                                                            \
    }
    BITXR_HOOK(GetInstanceProcAddr)
    BITXR_HOOK(EnumerateViewConfigurationViews)
    BITXR_HOOK(DestroyInstance)
    BITXR_HOOK(CreateSession)
    BITXR_HOOK(DestroySession)
    BITXR_HOOK(CreateSwapchain)
    BITXR_HOOK(DestroySwapchain)
    BITXR_HOOK(AcquireSwapchainImage)
    BITXR_HOOK(ReleaseSwapchainImage)
    BITXR_HOOK(EndFrame)
    BITXR_HOOK(BeginFrame)
    BITXR_HOOK(LocateViews)
    BITXR_HOOK(WaitFrame)
    BITXR_HOOK(CreateAction)
    BITXR_HOOK(DestroyAction)
    BITXR_HOOK(DestroyActionSet)
    BITXR_HOOK(SuggestInteractionProfileBindings)
    BITXR_HOOK(SyncActions)
    BITXR_HOOK(AttachSessionActionSets)
    BITXR_HOOK(CreateActionSpace)
    BITXR_HOOK(DestroySpace)
    BITXR_HOOK(GetActionStateFloat)
    BITXR_HOOK(GetActionStateVector2f)
    BITXR_HOOK(EndSession)
#undef BITXR_HOOK
    *function = calls::wrapApp(name, *function);  // not BitXR's business, except to note the call
    return res;
}

XrResult XRAPI_CALL createApiLayerInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* layerInfo,
                                          XrInstance* instance) {
    if (!layerInfo || !layerInfo->nextInfo || strcmp(layerInfo->nextInfo->layerName, kLayerName) != 0)
        return XR_ERROR_INITIALIZATION_FAILED;

    XrApiLayerCreateInfo chain = *layerInfo;
    chain.nextInfo = layerInfo->nextInfo->next;
    PFN_xrGetInstanceProcAddr nextGipa = layerInfo->nextInfo->nextGetInstanceProcAddr;
    // For [pacing]: ask for XrTime <-> QPC conversion too (only for the apps
    // bitxr works on); a runtime without it gets the app's request unchanged.
    static const char kQpcExt[] = XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME;
    bool appHasExt = false, addedExt = false;
    for (uint32_t i = 0; i < info->enabledExtensionCount; i++)
        appHasExt |= strcmp(info->enabledExtensionNames[i], kQpcExt) == 0;
    XrResult res = XR_ERROR_INITIALIZATION_FAILED;
    const Config cfg = loadConfig();
    const unsigned features = gameFeatures(cfg, exeName(), info->applicationInfo.applicationName);
    auto nextCreate = [&](const XrInstanceCreateInfo* i) {
        return eyelayer::createInstance(layerInfo->nextInfo->nextCreateApiLayerInstance, i, &chain, instance,
                                        (features & kDcsOnly) && cfg.eye.tracking);
    };
    if (!appHasExt && features) {
        std::vector<const char*> exts(info->enabledExtensionNames, info->enabledExtensionNames + info->enabledExtensionCount);
        exts.push_back(kQpcExt);
        XrInstanceCreateInfo withExt = *info;
        withExt.enabledExtensionCount = (uint32_t)exts.size();
        withExt.enabledExtensionNames = exts.data();
        res = nextCreate(&withExt);
        addedExt = XR_SUCCEEDED(res);
    }
    if (!addedExt) res = nextCreate(info);
    if (XR_FAILED(res)) return res;

    std::lock_guard lock(g.mutex);
    g.next = {};
    g.next.GetInstanceProcAddr = nextGipa;
    g.instance = *instance;
    g.cfg = loadConfig();

    std::string exe = exeName();
    std::string app = info->applicationInfo.applicationName;
    g.dcs = isDcs(exe, app);
    g.features = gameFeatures(g.cfg, exe, app);
    g.active = g.features != 0;
    if (!g.active) return res;

    logInit();
    logf("BitXR %s attached to %s (app \"%s\", engine \"%s\")", BITXR_VERSION, exe.c_str(), app.c_str(),
         info->applicationInfo.engineName);
    for (const std::string& line : updateIni(layerDir())) logf("%s", line.c_str());
    g.cfg = loadConfig();  // again, now that the log file is open
    if (const unsigned now = gameFeatures(g.cfg, exe, app)) g.features = now;  // the ini may just have been updated
    keepOnly(g.cfg, g.features);
    std::string can;
    for (const FeatureName& f : kFeatureNames)
        if (g.features & f.feature) can += (can.empty() ? "" : ", ") + std::string(f.name);
    logf("game: %s can use %s", exe.c_str(), can.c_str());
    g.fovOn = g.cfg.fovOn;
    g.headsetKnown = g.fovOn && fov::readHeadsetView(g.headset);
    if (g.fovOn)
        for (int i = 0; i < 2; i++)
            logf("fov: %s eye's edges for DCS: left %.2f, right %.2f, up %.2f, down %.2f degrees (0 = the headset's)",
                 i ? "right" : "left", g.cfg.fovEdge[i][0], g.cfg.fovEdge[i][1], g.cfg.fovEdge[i][2], g.cfg.fovEdge[i][3]);

    bool ok = true;
#define BITXR_NEXT(fn)                                                                                    \
    ok &= XR_SUCCEEDED(nextGipa(*instance, "xr" #fn, reinterpret_cast<PFN_xrVoidFunction*>(&g.next.fn))); \
    g.next.fn = reinterpret_cast<PFN_xr##fn>(                                                             \
        calls::wrapRuntime("xr" #fn, reinterpret_cast<PFN_xrVoidFunction>(g.next.fn)));
    BITXR_NEXT(DestroyInstance)
    BITXR_NEXT(CreateSession)
    BITXR_NEXT(DestroySession)
    BITXR_NEXT(CreateSwapchain)
    BITXR_NEXT(DestroySwapchain)
    BITXR_NEXT(EnumerateSwapchainImages)
    BITXR_NEXT(EnumerateViewConfigurationViews)
    BITXR_NEXT(WaitSwapchainImage)
    BITXR_NEXT(AcquireSwapchainImage)
    BITXR_NEXT(ReleaseSwapchainImage)
    BITXR_NEXT(EndFrame)
    BITXR_NEXT(BeginFrame)
    BITXR_NEXT(LocateViews)
    BITXR_NEXT(WaitFrame)
    BITXR_NEXT(CreateAction)
    BITXR_NEXT(DestroyAction)
    BITXR_NEXT(DestroyActionSet)
    BITXR_NEXT(SuggestInteractionProfileBindings)
    BITXR_NEXT(SyncActions)
    BITXR_NEXT(AttachSessionActionSets)
    BITXR_NEXT(CreateActionSpace)
    BITXR_NEXT(DestroySpace)
    BITXR_NEXT(GetActionStateFloat)
    BITXR_NEXT(GetActionStateVector2f)
    BITXR_NEXT(EndSession)
#undef BITXR_NEXT
    if (appHasExt || addedExt)
        nextGipa(*instance, "xrConvertTimeToWin32PerformanceCounterKHR",
                 reinterpret_cast<PFN_xrVoidFunction*>(&g.next.ConvertTimeToQpc));
    logf("pacing: runtime %s convert display times to QPC", g.next.ConvertTimeToQpc ? "can" : "can't");
    StatsPanel::get().setInstance(*instance, nextGipa);
    for (int r = 0; r < KeyMessage::kRows; r++) KeyMessage::get(r).setInstance(*instance, nextGipa);
    StatsPanel::get().configure(g.cfg);
    Vrs::get().wantLights(g.cfg.panelShow && (g.features & kDcsOnly), g.cfg.panelLightsMin, g.cfg.panelLightsMax);
    Pacing::get().setToQpc(xrTimeToQpc);
    Pacing::get().configure(g.cfg.pacingOn, g.cfg.pacingLive, g.cfg.pacingRecord);
    WaitShift::get().setMs(g.cfg.pacingWaitShiftMs);
    WaitShift::get().setImmediate(g.cfg.pacingReturnNow);
    WaitShift::get().setAuto(g.cfg.pacingAutoFall, g.cfg.pacingAutoClimbMs, g.cfg.pacingAutoRetrySec, g.cfg.pacingAutoMaxMs);
    WaitShift::get().setMaxWait(g.cfg.pacingMaxWaitMs, g.cfg.pacingMaxWaitAuto);
    DisplayShift::get().setMs(g.cfg.pacingDisplayShiftMs);
    calls::init([] { return WaitShift::get().describe(); });
    calls::setTrace(g.cfg.pacingTrace);
    if (!ok) {
        logf("could not resolve next-layer functions; passthrough");
        g.active = false;
        return res;
    }
    ptt::init(*instance, nextGipa);
    ptt::configure(g.cfg.ptt, g.cfg.pttKey, g.cfg.pttAircraft);
    tilt::init(*instance, nextGipa);
    configureTilt(g.cfg.tilt);
    if (g.features & kDcsOnly) eyelayer::init(*instance, nextGipa);  // the rings are in DCS's own rendering
    configureEyes(g.cfg);
    g.seenConfigGen = 0;
    g.watcher.start(g.cfg);
    return res;
}

}  // namespace
}  // namespace bitxr

extern "C" XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo* loaderInfo,
                                                                   const char* layerName,
                                                                   XrNegotiateApiLayerRequest* request) {
    using namespace bitxr;
    if (!loaderInfo || !request || loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        loaderInfo->structVersion != XR_LOADER_INFO_STRUCT_VERSION ||
        loaderInfo->structSize != sizeof(XrNegotiateLoaderInfo) ||
        request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        request->structVersion != XR_API_LAYER_INFO_STRUCT_VERSION ||
        request->structSize != sizeof(XrNegotiateApiLayerRequest) ||
        loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
        loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION ||
        (layerName && strcmp(layerName, kLayerName) != 0)) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    request->layerApiVersion = XR_CURRENT_API_VERSION;
    request->getInstanceProcAddr = hook_xrGetInstanceProcAddr;
    request->createApiLayerInstance = createApiLayerInstance;
    return XR_SUCCESS;
}
