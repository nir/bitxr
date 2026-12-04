// oxring: OpenXR API layer that adds foveated variable rate shading (NVIDIA,
// via NVAPI) to a D3D11 app's main eye passes. It never changes resolution or
// images: what the app renders goes to the runtime untouched.
//
// Flow:
//   xrCreateSession                    grab the app's D3D11 device, install the VRS hooks
//   xrCreateSwapchain                  track colour swapchain images (debug overlay only)
//   xrAcquire/ReleaseSwapchainImage    with vrs_debug, tint the image by rate before release
//   xrBeginFrame / xrEndFrame          whole-frame GPU timing for the stats line
//   xrLocateViews                      eye centres from the FOV, for the VRS rings
//   xrEndFrame                         per-eye image size from the projection views;
//                                      refresh the shading-rate images; stats

#include <windows.h>
#include <d3d11_1.h>

#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "gpu.h"
#include "log.h"
#include "vrs.h"

namespace oxring {
namespace {

constexpr const char* kLayerName = "XR_APILAYER_NIR_oxring";

// ---------------------------------------------------------------- dispatch

struct Next {
    PFN_xrGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    PFN_xrDestroyInstance DestroyInstance = nullptr;
    PFN_xrCreateSession CreateSession = nullptr;
    PFN_xrDestroySession DestroySession = nullptr;
    PFN_xrCreateSwapchain CreateSwapchain = nullptr;
    PFN_xrDestroySwapchain DestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage = nullptr;
    PFN_xrEndFrame EndFrame = nullptr;
    PFN_xrBeginFrame BeginFrame = nullptr;
    PFN_xrLocateViews LocateViews = nullptr;
};

// ---------------------------------------------------------------- state

struct Swapchain {
    XrSession session = XR_NULL_HANDLE;
    XrSwapchainCreateInfo info{};
    std::vector<ID3D11Texture2D*> images;  // owned by the runtime
    std::deque<uint32_t> acquired;
    int eye = -1;  // 0 left, 1 right, 2 both (side by side or array); -1 not seen in a frame yet
};

struct Session {
    ComPtr<ID3D11Device> device;
    Gpu gpu;
    bool ok = false;
    uint64_t frames = 0;

    // Stats window (only used when stats_interval_sec > 0).
    LARGE_INTEGER windowStart{};
    uint64_t windowFrames = 0;
    // Per-eye rect of the most recent projection view (what DCS renders).
    int lastW = 0, lastH = 0;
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
    ConfigWatcher watcher;
    uint64_t seenConfigGen = 0;
    bool active = false;  // app matched

    std::unordered_map<XrSession, std::unique_ptr<Session>> sessions;
    std::unordered_map<XrSwapchain, std::unique_ptr<Swapchain>> swapchains;
};

State g;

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

XrResult XRAPI_CALL hook_xrCreateSession(XrInstance instance, const XrSessionCreateInfo* createInfo,
                                         XrSession* session) {
    XrResult res = g.next.CreateSession(instance, createInfo, session);
    if (XR_FAILED(res)) return res;

    auto* binding = findInChain<XrGraphicsBindingD3D11KHR>(createInfo->next, XR_TYPE_GRAPHICS_BINDING_D3D11_KHR);
    if (!binding) {
        logf("session created without a D3D11 binding; oxring stays passive");
        return res;
    }

    auto s = std::make_unique<Session>();
    s->device = binding->device;
    s->ok = s->gpu.init(binding->device);
    bool vrs = false;
    {
        Vrs::Bypass bypass;
        vrs = Vrs::get().init(binding->device);
        if (vrs) Vrs::get().configure(g.cfg);
    }
    s->gpu.setTiming(g.cfg.statsIntervalSec > 0.0f);
    QueryPerformanceCounter(&s->windowStart);
    logf("session %p created, vrs %s", (void*)*session, vrs ? "ready" : "unavailable");

    std::lock_guard lock(g.mutex);
    g.sessions[*session] = std::move(s);
    return res;
}

XrResult XRAPI_CALL hook_xrDestroySession(XrSession session) {
    {
        std::lock_guard lock(g.mutex);
        auto it = g.sessions.find(session);
        for (auto sit = g.swapchains.begin(); sit != g.swapchains.end();)
            sit = sit->second->session == session ? g.swapchains.erase(sit) : std::next(sit);
        if (it != g.sessions.end()) {
            it->second->gpu.shutdown();
            g.sessions.erase(it);
        }
        Vrs::get().shutdown();
    }
    logf("session %p destroyed", (void*)session);
    return g.next.DestroySession(session);
}

bool isTrackable(const XrSwapchainCreateInfo* ci) {
    return (ci->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) &&
           !(ci->usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && ci->sampleCount == 1 &&
           ci->faceCount == 1;
}

// Swapchains are created exactly as the app asks; oxring only remembers their images.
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
    ID3D11ShaderResourceView* mask = Vrs::get().maskSrvForImage(sc.images[index], w, h);
    if (!mask) return;
    Vrs::Bypass bypass;
    Vrs::get().disableOn(s.gpu.context());
    s.gpu.begin();
    for (uint32_t slice = 0; slice < sc.info.arraySize; slice++)
        s.gpu.overlay(mask, sc.images[index], (DXGI_FORMAT)sc.info.format, slice, {0, 0, w, h},
                      g.cfg.vrsDebugAlpha);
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
            auto sit = g.sessions.find(sc.session);
            if (g.cfg.vrs && g.cfg.vrsDebug && sit != g.sessions.end() && sit->second->ok)
                drawOverlay(*sit->second, sc, index);
        }
    }
    return g.next.ReleaseSwapchainImage(swapchain, info);
}

// Called with g.mutex held, only when the watcher published a new config.
void applyLiveConfig(const Config& n) {
    Config& c = g.cfg;
    if (n.apps != c.apps) logf("config: apps changed; takes effect next session");
    bool statsWasOn = c.statsIntervalSec > 0.0f;
    std::vector<std::string> apps = c.apps;
    c = n;
    c.apps = apps;
    Vrs::get().configure(c);
    bool statsOn = c.statsIntervalSec > 0.0f;
    for (auto& [h, s] : g.sessions) {
        if (!s->ok) continue;
        s->gpu.setTiming(statsOn);
        if (statsOn && !statsWasOn) {
            s->gpu.takeStats();  // start a clean window
            Vrs::get().takePassCount();
            QueryPerformanceCounter(&s->windowStart);
            s->windowFrames = 0;
        }
    }
    logf("config: live now stats_interval_sec=%.1f", c.statsIntervalSec);
    logf("config: live now vrs=%d inner=%.2f outer=%.2f mid_rate=%s far_rate=%s require_depth=%d debug=%d debug_alpha=%.2f "
         "center_x=%.3f center_y=%.3f",
         c.vrs, c.vrsInner, c.vrsOuter, toString(c.vrsMid), toString(c.vrsFar), c.vrsRequireDepth, c.vrsDebug,
         c.vrsDebugAlpha, c.vrsCenterX, c.vrsCenterY);
}

XrResult XRAPI_CALL hook_xrBeginFrame(XrSession session, const XrFrameBeginInfo* info) {
    XrResult res = g.next.BeginFrame(session, info);
    if (XR_SUCCEEDED(res)) {
        std::lock_guard lock(g.mutex);
        auto it = g.sessions.find(session);
        if (it != g.sessions.end() && it->second->ok) it->second->gpu.markFrameStart();
        Vrs::get().beginFrame();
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
    if (XR_SUCCEEDED(res) && views && capacity >= 2 && *count >= 2 &&
        info->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        float cxL, cyL, cxR, cyR;
        fovCenter(views[0].fov, cxL, cyL);
        fovCenter(views[1].fov, cxR, cyR);
        Vrs::get().setEyeCenters(cxL, cyL, cxR, cyR);
    }
    return res;
}

void logStats(Session& s, double elapsed) {
    GpuStats st = s.gpu.takeStats();
    char gpu[128];
    if (st.frame.n)
        snprintf(gpu, sizeof(gpu), "gpu frame ms avg/min/max %.2f/%.2f/%.2f", st.frame.avg(), st.frame.lo(),
                 st.frame.max);
    else
        snprintf(gpu, sizeof(gpu), "gpu frame ms: none yet");

    double vrsPasses = s.windowFrames ? double(Vrs::get().takePassCount()) / s.windowFrames : 0.0;
    char vrs[96];
    if (!Vrs::get().supported())
        snprintf(vrs, sizeof(vrs), "vrs unavailable");
    else if (!g.cfg.vrs)
        snprintf(vrs, sizeof(vrs), "vrs off");
    else
        snprintf(vrs, sizeof(vrs), "vrs on, %.1f passes/frame%s", vrsPasses, g.cfg.vrsDebug ? ", overlay" : "");

    logf("stats %.1fs: per-eye %dx%d | %s | %llu frames (%.1f fps) | %s | %llu timed, %llu skipped", elapsed,
         s.lastW, s.lastH, vrs, (unsigned long long)s.windowFrames, s.windowFrames / elapsed, gpu,
         (unsigned long long)st.frame.n, (unsigned long long)st.skipped);
    QueryPerformanceCounter(&s.windowStart);
    s.windowFrames = 0;
}

// Frames go to the runtime unchanged; this only reads the projection views.
XrResult XRAPI_CALL hook_xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
    {
        std::lock_guard lock(g.mutex);
        if (uint64_t gen = g.watcher.generation(); gen != g.seenConfigGen) {  // one atomic load per frame
            g.seenConfigGen = gen;
            applyLiveConfig(g.watcher.take());
        }
        auto sit = g.sessions.find(session);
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
            {
                Vrs::Bypass bypass;
                Vrs::get().prepare();  // shading-rate images for the next frame's eye passes
            }
            s.gpu.markFrameEnd();
            if (s.frames++ == 0) logf("first frame: per-eye %dx%d", s.lastW, s.lastH);
            s.windowFrames++;
            if (g.cfg.statsIntervalSec > 0.0f) {
                double elapsed = secondsSince(s.windowStart);
                if (elapsed >= g.cfg.statsIntervalSec) logStats(s, elapsed);
            }
        }
    }
    return g.next.EndFrame(session, frameEndInfo);
}

XrResult XRAPI_CALL hook_xrDestroyInstance(XrInstance instance) {
    g.watcher.stop();
    {
        std::lock_guard lock(g.mutex);
        g.swapchains.clear();
        g.sessions.clear();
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

#define OXRING_HOOK(fn)                                                \
    if (strcmp(name, "xr" #fn) == 0) {                                 \
        *function = reinterpret_cast<PFN_xrVoidFunction>(hook_xr##fn); \
        return res;                                                    \
    }
    OXRING_HOOK(GetInstanceProcAddr)
    OXRING_HOOK(DestroyInstance)
    OXRING_HOOK(CreateSession)
    OXRING_HOOK(DestroySession)
    OXRING_HOOK(CreateSwapchain)
    OXRING_HOOK(DestroySwapchain)
    OXRING_HOOK(AcquireSwapchainImage)
    OXRING_HOOK(ReleaseSwapchainImage)
    OXRING_HOOK(EndFrame)
    OXRING_HOOK(BeginFrame)
    OXRING_HOOK(LocateViews)
#undef OXRING_HOOK
    return res;
}

XrResult XRAPI_CALL createApiLayerInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* layerInfo,
                                          XrInstance* instance) {
    if (!layerInfo || !layerInfo->nextInfo || strcmp(layerInfo->nextInfo->layerName, kLayerName) != 0)
        return XR_ERROR_INITIALIZATION_FAILED;

    XrApiLayerCreateInfo chain = *layerInfo;
    chain.nextInfo = layerInfo->nextInfo->next;
    PFN_xrGetInstanceProcAddr nextGipa = layerInfo->nextInfo->nextGetInstanceProcAddr;
    XrResult res = layerInfo->nextInfo->nextCreateApiLayerInstance(info, &chain, instance);
    if (XR_FAILED(res)) return res;

    std::lock_guard lock(g.mutex);
    g.next = {};
    g.next.GetInstanceProcAddr = nextGipa;
    g.instance = *instance;
    g.cfg = loadConfig();

    std::string exe = exeName();
    std::string app = info->applicationInfo.applicationName;
    g.active = appMatches(g.cfg, exe, app);
    if (!g.active) return res;

    logInit();
    logf("oxring %s attached to %s (app \"%s\", engine \"%s\")", OXRING_VERSION, exe.c_str(), app.c_str(),
         info->applicationInfo.engineName);
    g.cfg = loadConfig();  // again, now that the log file is open

    bool ok = true;
#define OXRING_NEXT(fn) \
    ok &= XR_SUCCEEDED(nextGipa(*instance, "xr" #fn, reinterpret_cast<PFN_xrVoidFunction*>(&g.next.fn)));
    OXRING_NEXT(DestroyInstance)
    OXRING_NEXT(CreateSession)
    OXRING_NEXT(DestroySession)
    OXRING_NEXT(CreateSwapchain)
    OXRING_NEXT(DestroySwapchain)
    OXRING_NEXT(EnumerateSwapchainImages)
    OXRING_NEXT(AcquireSwapchainImage)
    OXRING_NEXT(ReleaseSwapchainImage)
    OXRING_NEXT(EndFrame)
    OXRING_NEXT(BeginFrame)
    OXRING_NEXT(LocateViews)
#undef OXRING_NEXT
    if (!ok) {
        logf("could not resolve next-layer functions; passthrough");
        g.active = false;
        return res;
    }
    g.seenConfigGen = 0;
    g.watcher.start(g.cfg);
    return res;
}

}  // namespace
}  // namespace oxring

extern "C" XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo* loaderInfo,
                                                                   const char* layerName,
                                                                   XrNegotiateApiLayerRequest* request) {
    using namespace oxring;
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
