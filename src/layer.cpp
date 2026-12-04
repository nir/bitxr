// oxring: OpenXR API layer that lowers the app's render resolution and
// upscales each eye into a full-size runtime swapchain before xrEndFrame.
//
// Flow:
//   xrEnumerateViewConfigurationViews  shrink recommendedImageRect* for stereo
//   xrCreateSession                    grab the app's D3D11 device
//   xrCreateSwapchain                  add SAMPLED usage to colour swapchains, track them
//   xrAcquire/ReleaseSwapchainImage    remember which image the app last released
//   xrEndFrame                         for every projection view on a tracked swapchain:
//                                        upscale into our own runtime swapchain and
//                                        rewrite the view to point at it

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
#include "log.h"
#include "upscaler.h"

namespace oxring {
namespace {

constexpr const char* kLayerName = "XR_APILAYER_NIR_oxring";

// ---------------------------------------------------------------- dispatch

struct Next {
    PFN_xrGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    PFN_xrDestroyInstance DestroyInstance = nullptr;
    PFN_xrEnumerateViewConfigurationViews EnumerateViewConfigurationViews = nullptr;
    PFN_xrCreateSession CreateSession = nullptr;
    PFN_xrDestroySession DestroySession = nullptr;
    PFN_xrCreateSwapchain CreateSwapchain = nullptr;
    PFN_xrDestroySwapchain DestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages EnumerateSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage AcquireSwapchainImage = nullptr;
    PFN_xrWaitSwapchainImage WaitSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage ReleaseSwapchainImage = nullptr;
    PFN_xrEndFrame EndFrame = nullptr;
};

// ---------------------------------------------------------------- state

struct Swapchain {
    XrSession session = XR_NULL_HANDLE;
    XrSwapchainCreateInfo info{};
    std::vector<ID3D11Texture2D*> images;  // owned by the runtime
    std::deque<uint32_t> acquired;
    int lastReleased = -1;

    // Full-size runtime swapchain we upscale into; created on first use.
    XrSwapchain output = XR_NULL_HANDLE;
    XrSwapchainCreateInfo outputInfo{};
    std::vector<ID3D11Texture2D*> outputImages;
    bool outputFailed = false;
    // Scale from app pixels to output pixels, fixed when the output swapchain is created.
    double outSx = 1.0, outSy = 1.0;
    bool warnedRectChange = false;
    int firstRectW = 0, firstRectH = 0;
};

struct Session {
    ComPtr<ID3D11Device> device;
    Upscaler upscaler;
    bool ok = false;
    uint64_t frames = 0;

    // Stats window (only used when stats_interval_sec > 0).
    LARGE_INTEGER windowStart{};
    uint64_t windowFrames = 0;
    uint64_t windowViews = 0;
    uint64_t windowUp = 0, windowDown = 0, windowPass = 0;  // views per path
    // Per-eye sizes of the most recent upscaled view (what DCS submitted -> what VD gets).
    int lastSrcW = 0, lastSrcH = 0, lastDstW = 0, lastDstH = 0;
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
    bool active = false;  // app matched and enabled

    // Per-eye sizes from the stereo view configuration (view 0).
    uint32_t runtimeRecW = 0, runtimeRecH = 0;
    uint32_t appRecW = 0, appRecH = 0;
    uint32_t maxW = 0, maxH = 0;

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

// Per-eye output size handed to the runtime.
double targetW() { return double(g.runtimeRecW) * g.cfg.outputScale; }
double targetH() { return double(g.runtimeRecH) * g.cfg.outputScale; }

// App-pixel -> output-pixel scale for a view of the given size.
//   runtime  (default): output is always the runtime's size, whatever DCS's pixel density.
//   relative: fixed ratio runtime/told-size, so DCS pixel density carries into the output.
double scaleFor(int rectW, bool x) {
    if (g.cfg.outputRelative || rectW <= 0) {
        return x ? (g.appRecW ? targetW() / g.appRecW : 1.0) : (g.appRecH ? targetH() / g.appRecH : 1.0);
    }
    return (x ? targetW() : targetH()) / rectW;
}

// Maps a source rect to the destination grid so adjacent rects stay adjacent.
Rect scaleRect(const XrRect2Di& r, double sx, double sy) {
    int x0 = (int)std::lround(r.offset.x * sx);
    int y0 = (int)std::lround(r.offset.y * sy);
    int x1 = (int)std::lround((r.offset.x + r.extent.width) * sx);
    int y1 = (int)std::lround((r.offset.y + r.extent.height) * sy);
    return {x0, y0, x1 - x0, y1 - y0};
}

// ---------------------------------------------------------------- hooks

XrResult XRAPI_CALL hook_xrEnumerateViewConfigurationViews(XrInstance instance, XrSystemId systemId,
                                                          XrViewConfigurationType type, uint32_t capacity,
                                                          uint32_t* count, XrViewConfigurationView* views) {
    XrResult res = g.next.EnumerateViewConfigurationViews(instance, systemId, type, capacity, count, views);
    if (XR_FAILED(res) || !views || capacity == 0) return res;
    if (type != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        logf("view config %d left unchanged (only primary stereo is handled)", type);
        return res;
    }

    std::lock_guard lock(g.mutex);
    g.runtimeRecW = views[0].recommendedImageRectWidth;
    g.runtimeRecH = views[0].recommendedImageRectHeight;
    g.maxW = views[0].maxImageRectWidth;
    g.maxH = views[0].maxImageRectHeight;

    // Explicit sizes keep the runtime's aspect ratio (VD's FOV tangent crop
    // changes it) unless both are given.
    uint32_t w = g.cfg.renderWidth, h = g.cfg.renderHeight;
    if (w && !h) h = (uint32_t)std::lround(double(w) * g.runtimeRecH / g.runtimeRecW);
    if (h && !w) w = (uint32_t)std::lround(double(h) * g.runtimeRecW / g.runtimeRecH);
    if (!w || !h) {
        w = (uint32_t)std::lround(g.runtimeRecW * g.cfg.renderScale);
        h = (uint32_t)std::lround(g.runtimeRecH * g.cfg.renderScale);
    }
    w = (w + 1) & ~1u;  // keep even
    h = (h + 1) & ~1u;
    g.appRecW = w;
    g.appRecH = h;

    for (uint32_t i = 0; i < *count && i < capacity; i++) {
        views[i].recommendedImageRectWidth = w;
        views[i].recommendedImageRectHeight = h;
    }
    logf("stereo views: runtime recommends %ux%u (max %ux%u), app told %ux%u, output %.0fx%.0f%s",
         g.runtimeRecW, g.runtimeRecH, g.maxW, g.maxH, w, h, targetW(), targetH(),
         g.cfg.outputRelative ? " (x DCS pixel density, output_mode=relative)" : "");
    return res;
}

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
    s->ok = s->upscaler.init(binding->device);
    s->upscaler.setTiming(g.cfg.statsIntervalSec > 0.0f);
    QueryPerformanceCounter(&s->windowStart);
    logf("session %p created, upscaler %s", (void*)*session, s->ok ? "ready" : "FAILED (passthrough)");

    std::lock_guard lock(g.mutex);
    g.sessions[*session] = std::move(s);
    return res;
}

void destroyOutput(Session* s, Swapchain& sc) {
    if (sc.output == XR_NULL_HANDLE) return;
    if (s)
        for (auto* tex : sc.outputImages) s->upscaler.forget(tex);
    g.next.DestroySwapchain(sc.output);
    sc.output = XR_NULL_HANDLE;
    sc.outputImages.clear();
}

XrResult XRAPI_CALL hook_xrDestroySession(XrSession session) {
    {
        std::lock_guard lock(g.mutex);
        auto it = g.sessions.find(session);
        Session* s = it != g.sessions.end() ? it->second.get() : nullptr;
        for (auto sit = g.swapchains.begin(); sit != g.swapchains.end();) {
            if (sit->second->session == session) {
                destroyOutput(s, *sit->second);
                sit = g.swapchains.erase(sit);
            } else {
                ++sit;
            }
        }
        if (s) s->upscaler.shutdown();
        if (it != g.sessions.end()) g.sessions.erase(it);
    }
    logf("session %p destroyed", (void*)session);
    return g.next.DestroySession(session);
}

bool isTrackable(const XrSwapchainCreateInfo* ci) {
    return (ci->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) &&
           !(ci->usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) && ci->sampleCount == 1 &&
           ci->faceCount == 1;
}

XrResult XRAPI_CALL hook_xrCreateSwapchain(XrSession session, const XrSwapchainCreateInfo* createInfo,
                                           XrSwapchain* swapchain) {
    bool track = false;
    {
        std::lock_guard lock(g.mutex);
        auto it = g.sessions.find(session);
        track = it != g.sessions.end() && it->second->ok && isTrackable(createInfo);
    }
    if (!track) return g.next.CreateSwapchain(session, createInfo, swapchain);

    XrSwapchainCreateInfo ci = *createInfo;
    ci.usageFlags |= XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    XrResult res = g.next.CreateSwapchain(session, &ci, swapchain);
    if (XR_FAILED(res)) {
        logf("xrCreateSwapchain with SAMPLED usage failed (%d); retrying untracked", res);
        return g.next.CreateSwapchain(session, createInfo, swapchain);
    }

    auto sc = std::make_unique<Swapchain>();
    sc->session = session;
    sc->info = ci;

    uint32_t n = 0;
    g.next.EnumerateSwapchainImages(*swapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (XR_SUCCEEDED(g.next.EnumerateSwapchainImages(*swapchain, n, &n,
                                                     reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data())))) {
        for (auto& img : imgs) sc->images.push_back(img.texture);
    }

    logf("tracking swapchain %p: %ux%u x%u format %lld usage 0x%llx, %u images", (void*)*swapchain, ci.width,
         ci.height, ci.arraySize, (long long)ci.format, (unsigned long long)ci.usageFlags, n);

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
            Session* s = sit != g.sessions.end() ? sit->second.get() : nullptr;
            if (s)
                for (auto* tex : it->second->images) s->upscaler.forget(tex);
            destroyOutput(s, *it->second);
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

XrResult XRAPI_CALL hook_xrReleaseSwapchainImage(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* info) {
    XrResult res = g.next.ReleaseSwapchainImage(swapchain, info);
    if (XR_SUCCEEDED(res)) {
        std::lock_guard lock(g.mutex);
        auto it = g.swapchains.find(swapchain);
        if (it != g.swapchains.end() && !it->second->acquired.empty()) {
            it->second->lastReleased = (int)it->second->acquired.front();
            it->second->acquired.pop_front();
        }
    }
    return res;
}

bool ensureOutput(Swapchain& sc, const XrRect2Di& rect) {
    if (sc.output != XR_NULL_HANDLE) return true;
    if (sc.outputFailed) return false;

    XrSwapchainCreateInfo ci = sc.info;
    ci.next = nullptr;
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    ci.createFlags &= ~XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
    sc.outSx = scaleFor(rect.extent.width, true);
    sc.outSy = scaleFor(rect.extent.height, false);
    sc.firstRectW = rect.extent.width;
    sc.firstRectH = rect.extent.height;
    ci.width = (uint32_t)std::lround(sc.info.width * sc.outSx);
    ci.height = (uint32_t)std::lround(sc.info.height * sc.outSy);
    ci.mipCount = 1;

    XrResult res = g.next.CreateSwapchain(sc.session, &ci, &sc.output);
    if (XR_FAILED(res)) {
        logf("creating %ux%u output swapchain failed (%d); this swapchain passes through", ci.width, ci.height, res);
        sc.outputFailed = true;
        sc.output = XR_NULL_HANDLE;
        return false;
    }
    uint32_t n = 0;
    g.next.EnumerateSwapchainImages(sc.output, 0, &n, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    g.next.EnumerateSwapchainImages(sc.output, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
    for (auto& img : imgs) sc.outputImages.push_back(img.texture);
    sc.outputInfo = ci;
    logf("output swapchain %p: %ux%u x%u, %u images", (void*)sc.output, ci.width, ci.height, ci.arraySize, n);
    return true;
}

// Called with g.mutex held, only when the watcher published a new config.
// Live keys are applied; startup-only keys are logged and ignored.
void applyLiveConfig(const Config& n) {
    Config& c = g.cfg;
    if (n.apps != c.apps) logf("config: apps changed; takes effect next session");
    if (n.renderScale != c.renderScale || n.renderWidth != c.renderWidth || n.renderHeight != c.renderHeight)
        logf("config: render size changed; takes effect next session");
    if (n.outputScale != c.outputScale || n.outputRelative != c.outputRelative)
        logf("config: output_scale/output_mode changed; takes effect next session");

    bool statsWasOn = c.statsIntervalSec > 0.0f;
    c.enabled = n.enabled;
    c.sharpness = n.sharpness;
    c.passthroughTolerance = n.passthroughTolerance;
    c.statsIntervalSec = n.statsIntervalSec;
    bool statsOn = c.statsIntervalSec > 0.0f;
    for (auto& [h, s] : g.sessions) {
        if (!s->ok) continue;
        s->upscaler.setTiming(statsOn);
        if (statsOn && !statsWasOn) {
            s->upscaler.takeStats();  // start a clean window
            QueryPerformanceCounter(&s->windowStart);
            s->windowFrames = s->windowViews = 0;
            s->windowUp = s->windowDown = s->windowPass = 0;
        }
    }
    logf("config: live now enabled=%d sharpness=%.2f passthrough_tolerance=%.3f stats_interval_sec=%.1f",
         c.enabled, c.sharpness, c.passthroughTolerance, c.statsIntervalSec);
}

XrResult XRAPI_CALL hook_xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
    std::unique_lock lock(g.mutex);
    if (uint64_t gen = g.watcher.generation(); gen != g.seenConfigGen) {  // one atomic load per frame
        g.seenConfigGen = gen;
        applyLiveConfig(g.watcher.take());
    }
    auto sit = g.sessions.find(session);
    if (sit == g.sessions.end() || !sit->second->ok || !frameEndInfo->layerCount || !g.appRecW ||
        !g.cfg.enabled) {
        lock.unlock();
        return g.next.EndFrame(session, frameEndInfo);
    }
    Session& s = *sit->second;
    const uint32_t layerCount = frameEndInfo->layerCount;

    std::vector<const XrCompositionLayerBaseHeader*> layers(frameEndInfo->layers, frameEndInfo->layers + layerCount);
    std::vector<XrCompositionLayerProjection> projections(layerCount);
    std::vector<std::vector<XrCompositionLayerProjectionView>> views(layerCount);

    // Output swapchains acquired this frame: app swapchain -> output image index.
    std::vector<std::pair<Swapchain*, uint32_t>> acquired;
    auto acquireOutput = [&](Swapchain& sc, const XrRect2Di& rect, uint32_t& idx) -> bool {
        for (auto& [p, i] : acquired)
            if (p == &sc) {
                idx = i;
                return true;
            }
        if (!ensureOutput(sc, rect)) return false;
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (XR_FAILED(g.next.AcquireSwapchainImage(sc.output, &ai, &idx))) return false;
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        if (XR_FAILED(g.next.WaitSwapchainImage(sc.output, &wi))) {
            XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            g.next.ReleaseSwapchainImage(sc.output, &ri);
            return false;
        }
        acquired.emplace_back(&sc, idx);
        return true;
    };

    bool began = false;
    int upscaled = 0;

    for (uint32_t l = 0; l < layerCount; l++) {
        if (layers[l]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(layers[l]);
        projections[l] = *proj;
        views[l].assign(proj->views, proj->views + proj->viewCount);
        bool changed = false;

        for (auto& v : views[l]) {
            auto it = g.swapchains.find(v.subImage.swapchain);
            if (it == g.swapchains.end()) continue;
            Swapchain& sc = *it->second;
            if (sc.lastReleased < 0 || sc.lastReleased >= (int)sc.images.size()) continue;

            Rect src{v.subImage.imageRect.offset.x, v.subImage.imageRect.offset.y,
                     v.subImage.imageRect.extent.width, v.subImage.imageRect.extent.height};

            // Pick the path from the scale this view needs.
            double sx = sc.output ? sc.outSx : scaleFor(src.w, true);
            double sy = sc.output ? sc.outSy : scaleFor(src.h, false);
            const double tol = g.cfg.passthroughTolerance;
            if (std::abs(sx - 1.0) <= tol && std::abs(sy - 1.0) <= tol) {
                // Close enough: hand DCS's own image to the runtime untouched. Zero GPU
                // work; the runtime maps it onto the same FOV and resamples it anyway.
                s.windowPass++;
                s.lastSrcW = s.lastDstW = src.w;
                s.lastSrcH = s.lastDstH = src.h;
                continue;
            }
            const bool down = sx < 1.0 - tol || sy < 1.0 - tol;

            uint32_t outIdx = 0;
            if (!acquireOutput(sc, v.subImage.imageRect, outIdx)) continue;
            if (!sc.warnedRectChange && (v.subImage.imageRect.extent.width != sc.firstRectW ||
                                         v.subImage.imageRect.extent.height != sc.firstRectH)) {
                logf("view rect changed from %dx%d to %dx%d; output keeps the first frame's scale", sc.firstRectW,
                     sc.firstRectH, v.subImage.imageRect.extent.width, v.subImage.imageRect.extent.height);
                sc.warnedRectChange = true;
            }
            if (!began) {
                s.upscaler.begin();
                began = true;
            }

            Rect dst = scaleRect(v.subImage.imageRect, sc.outSx, sc.outSy);
            if (down) {
                s.upscaler.downscale(sc.images[sc.lastReleased], (DXGI_FORMAT)sc.info.format,
                                     v.subImage.imageArrayIndex, src, sc.outputImages[outIdx],
                                     (DXGI_FORMAT)sc.outputInfo.format, v.subImage.imageArrayIndex, dst);
                s.windowDown++;
            } else {
                s.upscaler.upscale(sc.images[sc.lastReleased], (DXGI_FORMAT)sc.info.format,
                                   v.subImage.imageArrayIndex, src, sc.outputImages[outIdx],
                                   (DXGI_FORMAT)sc.outputInfo.format, v.subImage.imageArrayIndex, dst, g.cfg.sharpness);
                s.windowUp++;
            }

            s.lastSrcW = src.w;
            s.lastSrcH = src.h;
            s.lastDstW = dst.w;
            s.lastDstH = dst.h;
            v.subImage.swapchain = sc.output;
            v.subImage.imageRect = {{dst.x, dst.y}, {dst.w, dst.h}};
            changed = true;
            upscaled++;
        }

        if (changed) {
            projections[l].views = views[l].data();
            layers[l] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projections[l]);
        }
    }

    if (began) s.upscaler.end();
    for (auto& [sc, idx] : acquired) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        g.next.ReleaseSwapchainImage(sc->output, &ri);
    }

    if (s.frames++ == 0) logf("first frame: %d views resampled, %llu passed through", upscaled,
                              (unsigned long long)s.windowPass);
    s.windowFrames++;
    s.windowViews += upscaled;
    if (g.cfg.statsIntervalSec > 0.0f) {
        double elapsed = secondsSince(s.windowStart);
        if (elapsed >= g.cfg.statsIntervalSec) {
            GpuStats st = s.upscaler.takeStats();
            int paths = (s.windowUp > 0) + (s.windowDown > 0) + (s.windowPass > 0);
            const char* path = paths > 1        ? "mixed"
                               : s.windowDown   ? "downscale (lanczos2)"
                               : s.windowPass   ? "passthrough"
                               : s.windowUp     ? "upscale (catmull-rom)"
                                                : "none";
            double ratio = s.lastSrcW ? double(s.lastDstW) / s.lastSrcW : 0.0;

            char timings[512];
            int n = 0;
            auto series = [&](const char* name, const GpuStats::Series& x) {
                if (x.n && n < (int)sizeof(timings))
                    n += snprintf(timings + n, sizeof(timings) - n, " %s %.3f/%.3f/%.3f", name, x.avg(), x.lo(), x.max);
            };
            timings[0] = 0;
            series("upscale", st.upscale);
            series("sharpen", st.sharpen);
            series("downscale", st.downscale);
            series("total", st.total);
            if (!n) snprintf(timings, sizeof(timings), " none (no GPU work)");

            logf("stats %.1fs: per-eye %dx%d -> %dx%d (x%.3f) path %s | %llu frames (%.1f fps) | gpu ms "
                 "avg/min/max:%s | %llu timed, %llu skipped",
                 elapsed, s.lastSrcW, s.lastSrcH, s.lastDstW, s.lastDstH, ratio, path,
                 (unsigned long long)s.windowFrames, s.windowFrames / elapsed, timings,
                 (unsigned long long)st.total.n, (unsigned long long)st.skipped);
            QueryPerformanceCounter(&s.windowStart);
            s.windowFrames = s.windowViews = 0;
            s.windowUp = s.windowDown = s.windowPass = 0;
        }
    }
    lock.unlock();

    XrFrameEndInfo info = *frameEndInfo;
    info.layers = layers.data();
    return g.next.EndFrame(session, &info);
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
    OXRING_HOOK(EnumerateViewConfigurationViews)
    OXRING_HOOK(CreateSession)
    OXRING_HOOK(DestroySession)
    OXRING_HOOK(CreateSwapchain)
    OXRING_HOOK(DestroySwapchain)
    OXRING_HOOK(AcquireSwapchainImage)
    OXRING_HOOK(ReleaseSwapchainImage)
    OXRING_HOOK(EndFrame)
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
    g.active = g.cfg.enabled && appMatches(g.cfg, exe, app);
    if (!g.active) return res;

    logInit();
    logf("oxring %s attached to %s (app \"%s\", engine \"%s\")", OXRING_VERSION, exe.c_str(), app.c_str(),
         info->applicationInfo.engineName);
    g.cfg = loadConfig();  // again, now that the log file is open

    bool ok = true;
#define OXRING_NEXT(fn) \
    ok &= XR_SUCCEEDED(nextGipa(*instance, "xr" #fn, reinterpret_cast<PFN_xrVoidFunction*>(&g.next.fn)));
    OXRING_NEXT(DestroyInstance)
    OXRING_NEXT(EnumerateViewConfigurationViews)
    OXRING_NEXT(CreateSession)
    OXRING_NEXT(DestroySession)
    OXRING_NEXT(CreateSwapchain)
    OXRING_NEXT(DestroySwapchain)
    OXRING_NEXT(EnumerateSwapchainImages)
    OXRING_NEXT(AcquireSwapchainImage)
    OXRING_NEXT(WaitSwapchainImage)
    OXRING_NEXT(ReleaseSwapchainImage)
    OXRING_NEXT(EndFrame)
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
