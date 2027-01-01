#include "vrs.h"
#include "dump.h"
#include "mask.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include <MinHook.h>
#include <nvapi.h>

#include "log.h"

extern "C" size_t bitxr_vtbl_OMSetRenderTargets(void);
extern "C" size_t bitxr_vtbl_OMSetRenderTargetsAndUnorderedAccessViews(void);
extern "C" size_t bitxr_vtbl_RSSetViewports(void);
extern "C" size_t bitxr_vtbl_Dispatch(void);
extern "C" size_t bitxr_vtbl_DispatchIndirect(void);

namespace bitxr {

static_assert(int(Vrs::k1x1) == int(k1x1) && int(Vrs::k2x1) == int(k2x1) && int(Vrs::k1x2) == int(k1x2) &&
                  int(Vrs::k2x2) == int(k2x2) && int(Vrs::k4x4) == int(k4x4),
              "mask rates and Vrs rates must match");
namespace {

using Microsoft::WRL::ComPtr;

thread_local int t_bypass = 0;

// ------------------------------------------------------------- function hooks
//
// The D3D11 runtime keeps a per-object vtable for the immediate context and
// rewrites its entries on the fly (after SwapDeviceContextState it installs
// "state changed" variants, which put the fast-path functions back on their
// first call). Patching the vtable therefore does not stick. Instead the
// functions the vtable points to are hooked in place with MinHook, which
// catches every caller. Each distinct implementation seen in the vtable slot
// gets its own hook (the runtime has a few variants of each method).

using PFN_OMSetRenderTargets = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                        ID3D11DepthStencilView*);
using PFN_OMSetRenderTargetsAndUAVs = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
                                                               ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
                                                               UINT, UINT, ID3D11UnorderedAccessView* const*,
                                                               const UINT*);
using PFN_RSSetViewports = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);

// One variant can call another, so only the outermost hook on a thread reports.
thread_local int t_depth = 0;

constexpr int kMaxVariants = 6;
struct Variant {
    void* target = nullptr;  // function in d3d11.dll
    void* orig = nullptr;    // MinHook trampoline
};
Variant g_rt[kMaxVariants], g_rtuav[kMaxVariants], g_vp[kMaxVariants], g_cs[kMaxVariants], g_csi[kMaxVariants];
thread_local int t_vpDepth = 0;
std::mutex g_hookMutex;
bool g_mhReady = false;

template <int I>
void STDMETHODCALLTYPE hookRT(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtvs,
                              ID3D11DepthStencilView* dsv) {
    t_depth++;
    reinterpret_cast<PFN_OMSetRenderTargets>(g_rt[I].orig)(ctx, n, rtvs, dsv);
    t_depth--;
    if (!t_bypass && t_depth == 0) Vrs::get().onSetRenderTargets(ctx, n, rtvs, dsv);
}

template <int I>
void STDMETHODCALLTYPE hookRTUAV(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtvs,
                                 ID3D11DepthStencilView* dsv, UINT uavStart, UINT nUav,
                                 ID3D11UnorderedAccessView* const* uavs, const UINT* counts) {
    t_depth++;
    reinterpret_cast<PFN_OMSetRenderTargetsAndUAVs>(g_rtuav[I].orig)(ctx, n, rtvs, dsv, uavStart, nUav, uavs, counts);
    t_depth--;
    if (!t_bypass && t_depth == 0 && n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
        Vrs::get().onSetRenderTargets(ctx, n, rtvs, dsv);
}

// While a skipped pass is bound (ssao_off), the app's viewports are
// remembered and a 1x1 viewport set instead: its draws shade one pixel.
template <int I>
void STDMETHODCALLTYPE hookVP(ID3D11DeviceContext* ctx, UINT n, const D3D11_VIEWPORT* vps) {
    auto orig = reinterpret_cast<PFN_RSSetViewports>(g_vp[I].orig);
    t_vpDepth++;
    if (!t_bypass && t_vpDepth == 1 && Vrs::get().onSetViewports(ctx, n, vps)) {
        const D3D11_VIEWPORT one = {0, 0, 1, 1, 0, 1};
        orig(ctx, 1, &one);
    } else {
        orig(ctx, n, vps);
    }
    t_vpDepth--;
}

// Compute work: timed and listed by vrs_trace, SSLR's skipped along with its passes.
using PFN_Dispatch = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using PFN_DispatchIndirect = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
thread_local int t_csDepth = 0;

template <class F>
void dispatched(ID3D11DeviceContext* ctx, const UINT* groups, F&& call) {
    const bool ours = !t_bypass && t_csDepth == 0;
    if (ours && Vrs::get().onDispatch(ctx, groups)) return;
    t_csDepth++;
    call();
    t_csDepth--;
    if (ours) Vrs::get().afterDispatch(ctx);
}
template <int I>
void STDMETHODCALLTYPE hookCS(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z) {
    const UINT groups[3] = {x, y, z};
    dispatched(ctx, groups, [&] { reinterpret_cast<PFN_Dispatch>(g_cs[I].orig)(ctx, x, y, z); });
}
template <int I>
void STDMETHODCALLTYPE hookCSI(ID3D11DeviceContext* ctx, ID3D11Buffer* args, UINT offset) {
    dispatched(ctx, nullptr, [&] { reinterpret_cast<PFN_DispatchIndirect>(g_csi[I].orig)(ctx, args, offset); });
}
void* const kCSHooks[kMaxVariants] = {(void*)hookCS<0>, (void*)hookCS<1>, (void*)hookCS<2>,
                                      (void*)hookCS<3>, (void*)hookCS<4>, (void*)hookCS<5>};
void* const kCSIHooks[kMaxVariants] = {(void*)hookCSI<0>, (void*)hookCSI<1>, (void*)hookCSI<2>,
                                       (void*)hookCSI<3>, (void*)hookCSI<4>, (void*)hookCSI<5>};

void* const kVPHooks[kMaxVariants] = {(void*)hookVP<0>, (void*)hookVP<1>, (void*)hookVP<2>,
                                      (void*)hookVP<3>, (void*)hookVP<4>, (void*)hookVP<5>};
void* const kRTHooks[kMaxVariants] = {(void*)hookRT<0>, (void*)hookRT<1>, (void*)hookRT<2>,
                                      (void*)hookRT<3>, (void*)hookRT<4>, (void*)hookRT<5>};
void* const kRTUAVHooks[kMaxVariants] = {(void*)hookRTUAV<0>, (void*)hookRTUAV<1>, (void*)hookRTUAV<2>,
                                         (void*)hookRTUAV<3>, (void*)hookRTUAV<4>, (void*)hookRTUAV<5>};

// Hooks 'target' unless already done. g_hookMutex held.
bool hookVariant(Variant* table, void* const* hooks, void* target, const char* name) {
    for (int i = 0; i < kMaxVariants; i++)
        if (table[i].target == target) return true;
    for (int i = 0; i < kMaxVariants; i++) {
        if (table[i].target) continue;
        void* orig = nullptr;
        MH_STATUS st = MH_CreateHook(target, hooks[i], &orig);
        if (st == MH_OK) {
            table[i].orig = orig;  // set before the hook can run
            st = MH_EnableHook(target);
        }
        if (st != MH_OK) {
            logf("vrs: cannot hook %s at %p (%s)", name, target, MH_StatusToString(st));
            return false;
        }
        table[i].target = target;
        logf("vrs: hooked %s variant %d at %p", name, i, target);
        return true;
    }
    logf("vrs: too many %s variants, %p not hooked", name, target);
    return false;
}

// Hooks whatever implementations the context's vtable points to right now.
// Cheap when nothing changed; call it whenever the vtable may have switched.
bool hookContext(ID3D11DeviceContext* ctx) {
    void** vtbl = *reinterpret_cast<void***>(ctx);
    void* rt = vtbl[bitxr_vtbl_OMSetRenderTargets()];
    void* rtuav = vtbl[bitxr_vtbl_OMSetRenderTargetsAndUnorderedAccessViews()];
    void* vp = vtbl[bitxr_vtbl_RSSetViewports()];
    void* cs = vtbl[bitxr_vtbl_Dispatch()];
    void* csi = vtbl[bitxr_vtbl_DispatchIndirect()];
    std::lock_guard lock(g_hookMutex);
    if (!g_mhReady) {
        MH_STATUS st = MH_Initialize();
        if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
            logf("vrs: MinHook init failed (%s)", MH_StatusToString(st));
            return false;
        }
        g_mhReady = true;
        // The hooks now live in d3d11.dll's code, so this DLL must never unload.
        HMODULE self;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&hookContext), &self);
    }
    bool ok = hookVariant(g_rt, kRTHooks, rt, "OMSetRenderTargets");
    ok = hookVariant(g_vp, kVPHooks, vp, "RSSetViewports") && ok;
    hookVariant(g_cs, kCSHooks, cs, "Dispatch");  // VRS works without these two
    hookVariant(g_csi, kCSIHooks, csi, "DispatchIndirect");
    return hookVariant(g_rtuav, kRTUAVHooks, rtuav, "OMSetRenderTargetsAndUnorderedAccessViews") && ok;
}

bool installHooks(ID3D11Device* device) {
    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    // Diagnostic only: do the app's deferred contexts (if it uses any) run the
    // same functions? Only the immediate context's are hooked.
    ComPtr<ID3D11DeviceContext> dc;
    if (SUCCEEDED(device->CreateDeferredContext(0, &dc))) {
        void** iv = *reinterpret_cast<void***>(ctx.Get());
        void** dv = *reinterpret_cast<void***>(dc.Get());
        size_t slot = bitxr_vtbl_OMSetRenderTargets();
        logf("vrs: deferred contexts %s the immediate context's OMSetRenderTargets",
             iv[slot] == dv[slot] ? "share" : "do not share (binds on them are not seen)");
    }
    return hookContext(ctx.Get());
}

const NV_PIXEL_SHADING_RATE kNvRates[Vrs::kRateCount] = {
    NV_PIXEL_X1_PER_RASTER_PIXEL,      NV_PIXEL_X1_PER_2X1_RASTER_PIXELS, NV_PIXEL_X1_PER_1X2_RASTER_PIXELS,
    NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_4X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X4_RASTER_PIXELS,
    NV_PIXEL_X1_PER_4X4_RASTER_PIXELS,
};

}  // namespace

Vrs::Bypass::Bypass() { t_bypass++; }
Vrs::Bypass::~Bypass() { t_bypass--; }

Vrs& Vrs::get() {
    static Vrs instance;
    return instance;
}

bool Vrs::init(ID3D11Device* device, bool wanted) {
    std::lock_guard lock(m_mutex);
    m_device = device;
    m_supported = false;

    if (!m_nvapiReady) {
        NvAPI_Status st = NvAPI_Initialize();
        if (st != NVAPI_OK) {
            logf("vrs: NvAPI_Initialize failed (%d); VRS unavailable (not an NVIDIA GPU?)", st);
            return false;
        }
        m_nvapiReady = true;
    }
    if (!wanted) return false;  // the overlay still reads the GPU load
    NV_D3D1x_GRAPHICS_CAPS caps = {};
    NvAPI_Status st = NvAPI_D3D1x_GetGraphicsCapabilities(device, NV_D3D1x_GRAPHICS_CAPS_VER, &caps);
    if (st != NVAPI_OK || !caps.bVariablePixelRateShadingSupported) {
        logf("vrs: variable rate shading not supported by this GPU/driver (status %d)", st);
        return false;
    }
    if (!installHooks(device)) return false;
    {
        ComPtr<ID3D11DeviceContext> imm;
        device->GetImmediateContext(&imm);
        m_ownImmediate.store(imm.Get(), std::memory_order_relaxed);
        m_ownDevice.store(device, std::memory_order_relaxed);
    }
    m_supported = true;
    m_ready = true;
    logf("vrs: ready");
    return true;
}

void Vrs::releaseMasks() {
    for (auto& [k, m] : m_masks)
        if (m.srrv) m.srrv->Release();
    m_masks.clear();
}

void Vrs::shutdown() {
    m_ready = false;
    std::lock_guard lock(m_mutex);
    m_ownImmediate.store(nullptr, std::memory_order_relaxed);
    m_ownDevice.store(nullptr, std::memory_order_relaxed);
    m_ctx.clear();
    m_ctxOn = 0;
    m_skipCtx = nullptr;
    m_skipRtv.Reset();
    m_timing = false;
    releaseTiming();
    releaseLoad();
    releaseLights();
    m_imageEye.clear();
    memset(m_frameKey, 0, sizeof(m_frameKey));
    m_phaseOk = false;
    m_phaseSeen = 0;
    m_sceneW = m_sceneH = m_seenW = m_seenH = 0;
    releaseMasks();
    m_device.Reset();
    m_supported = false;
}

bool Vrs::active() const { return m_ready && m_supported && m_cfg.vrs; }

bool Vrs::ownContext(ID3D11DeviceContext* ctx) const {
    if (ctx == m_ownImmediate.load(std::memory_order_relaxed)) return true;
    ComPtr<ID3D11Device> device;
    ctx->GetDevice(&device);
    return device.Get() == m_ownDevice.load(std::memory_order_relaxed);
}

void Vrs::configure(const Config& cfg) {
    std::lock_guard lock(m_mutex);
    bool shape = cfg.vrsInner != m_cfg.vrsInner || cfg.vrsOuter != m_cfg.vrsOuter || cfg.vrsMid != m_cfg.vrsMid ||
                 cfg.vrsEdge != m_cfg.vrsEdge || cfg.vrsEdgeRate != m_cfg.vrsEdgeRate ||
                 cfg.vrsFar != m_cfg.vrsFar || cfg.vrsCenterX != m_cfg.vrsCenterX || cfg.vrsCenterY != m_cfg.vrsCenterY ||
                 cfg.vrsNear != m_cfg.vrsNear || cfg.fxMid != m_cfg.fxMid || cfg.fxFar != m_cfg.fxFar ||
                 cfg.fxEdgeRate != m_cfg.fxEdgeRate || cfg.fxPerfInner != m_cfg.fxPerfInner ||
                 cfg.fxPerfMid != m_cfg.fxPerfMid || cfg.fxPerfFar != m_cfg.fxPerfFar ||
                 cfg.fxPerfEdge != m_cfg.fxPerfEdge;
    // vrs_trace: 1 = log the next frame's binds, 2 = the next 3 frames' (once
    // per change of the value); 3 = per-pass GPU timing for as long as it is 3.
    if ((cfg.vrsTrace == 1 || cfg.vrsTrace == 2) && cfg.vrsTrace != m_cfg.vrsTrace)
        m_traceLeft = cfg.vrsTrace == 1 ? 1 : 3;
    if (cfg.vrsTrace == 3 && m_cfg.vrsTrace != 3) m_traceLeft = 1;  // the order, along with the times
    m_timingWanted = cfg.vrsTrace == 3;
    m_cfg = cfg;
    m_wanted.store(cfg.vrs, std::memory_order_relaxed);
    m_arrayTargets.store(cfg.vrsArrayTargets, std::memory_order_relaxed);
    if (cfg.vrsCycle && !m_cycling.load()) {
        m_cycleKeys.clear();
        m_cycleCount.clear();
        m_cycleLast.clear();
        m_cycleLogged = -1;
        logf("vrs cycle: on, %.1f s per step; step 0 = VRS on no pass, then one pass type at a time", cfg.vrsCycleSec);
    } else if (!cfg.vrsCycle && m_cycling.load()) {
        logf("vrs cycle: off");
    }
    m_cycleSec = cfg.vrsCycleSec;
    m_cycling.store(cfg.vrsCycle);
    m_skipping.store(!cfg.vrsSkip.empty());
    m_ssaoFoveate.store(cfg.ssaoFoveate);
    m_ssaoOff.store(cfg.ssaoOff);
    m_sslrOff.store(cfg.sslrOff);
    m_xFoveate.store(cfg.xFoveate);
    m_xOff.store(cfg.xOff);
    if (shape) m_version++;
}

void Vrs::setEyeSize(int w, int h) {
    m_eyeW.store(w, std::memory_order_relaxed);
    m_eyeH.store(h, std::memory_order_relaxed);
}

void Vrs::setEyeCenters(float cxL, float cyL, float cxR, float cyR) {
    std::lock_guard lock(m_mutex);
    const float eps = 1e-3f;
    if (std::abs(cxL - m_cx[0]) < eps && std::abs(cyL - m_cy[0]) < eps && std::abs(cxR - m_cx[1]) < eps &&
        std::abs(cyR - m_cy[1]) < eps)
        return;
    m_cx[0] = cxL;
    m_cy[0] = cyL;
    m_cx[1] = cxR;
    m_cy[1] = cyR;
    m_version++;
    logf("vrs: eye centres L (%.3f, %.3f) R (%.3f, %.3f)", cxL, cyL, cxR, cyR);
}

void Vrs::setEyeGeometry(const float tan[2][4], float ipd) {
    std::lock_guard lock(m_mutex);
    if (ipd < 0.04f || ipd > 0.09f) ipd = 0.063f;  // no usable eye positions: a typical IPD
    bool same = m_haveGeometry && std::abs(ipd - m_ipd) < 0.0005f;
    for (int e = 0; e < 2 && same; e++)
        for (int i = 0; i < 4; i++) same = same && std::abs(tan[e][i] - m_tan[e][i]) < 1e-3f;
    if (same) return;
    memcpy(m_tan, tan, sizeof(m_tan));
    m_ipd = ipd;
    m_haveGeometry = true;
    m_version++;
    logf("vrs: eye FOV tangents L %.3f/%.3f/%.3f/%.3f R %.3f/%.3f/%.3f/%.3f, IPD %.1f mm", tan[0][0], tan[0][1],
         tan[0][2], tan[0][3], tan[1][0], tan[1][1], tan[1][2], tan[1][3], ipd * 1000.0f);
}

void Vrs::setImageEye(ID3D11Texture2D* image, int eye) {
    std::lock_guard lock(m_mutex);
    m_imageEye[image] = eye;
}

void Vrs::forgetImage(ID3D11Texture2D* image) {
    std::lock_guard lock(m_mutex);
    m_imageEye.erase(image);
    for (auto& t : m_frameKey[0])
        if (t == image) t = nullptr;
}

void Vrs::beginFrame() {
    std::lock_guard lock(m_mutex);
    memset(m_frameKey, 0, sizeof(m_frameKey));
    // Drawing-order check of the frame that just ended.
    bool ok = m_phaseSeen == 2;
    if (ok != m_phaseOk || !m_phaseLogged) {
        if (ok || m_phaseLogged)
            logf(ok ? "vrs: eyes told apart by drawing order (left eye, left swapchain image, right eye)"
                    : "vrs: drawing order not left image then right image; eyes told apart by depth buffer");
        m_phaseLogged = m_phaseLogged || ok;
    }
    m_phaseOk = ok;
    m_phaseEye = 0;
    m_phaseSeen = 0;
    m_bindIdx = m_eyeBindIdx = 0;
    if (m_seenW > 0) setScene(m_seenW, m_seenH);  // a frame without a scene (a menu) keeps the last one
    m_seenW = m_seenH = 0;
    if (m_cycling.load(std::memory_order_relaxed)) {
        m_cycleLast = m_cycleCount;
        std::fill(m_cycleCount.begin(), m_cycleCount.end(), 0);
        int steps = (int)m_cycleKeys.size() + 1;
        int step = (int)((GetTickCount64() / (uint64_t)(m_cycleSec * 1000.0f)) % (uint64_t)steps);
        m_cycleStep.store(step);
        if (step != m_cycleLogged) {
            m_cycleLogged = step;
            if (step == 0)
                logf("vrs cycle: showing 0: VRS on no pass");
            else
                logf("vrs cycle: showing %d of %d: %s (%d binds last frame)", step, steps - 1,
                     m_cycleKeys[step - 1].c_str(), m_cycleLast[step - 1]);
        }
    }
    if (m_traceLeft > 0) {
        m_traceLeft--;
        m_traceFrame++;
        if (!m_tracing) logf("trace: eye size %dx%d; columns: frame, bind # in frame, eye-size bind #, size x samples, "
                             "render targets [formats], depth [format], texture, context -> decision",
                             m_eyeW.load(), m_eyeH.load());
        m_tracing = true;
    } else if (m_tracing) {
        m_tracing = false;
        logf("trace: done");
    }
}

void Vrs::setScene(int w, int h) {
    if (w == m_sceneW && h == m_sceneH) return;
    m_sceneW = w;
    m_sceneH = h;
    const int eyeW = m_eyeW.load(), eyeH = m_eyeH.load();
    logf("effects: the 3D scene is rendered at %dx%d, %.0f%% of the eye's %dx%d", w, h, eyeW > 0 ? 100.0 * w / eyeW : 0.0,
         eyeW, eyeH);
    m_ssaoLogged = m_xLogged = m_sslrLogged = m_computeLogged = false;  // log the effects' passes again at their new sizes
}

int Vrs::eyeOf(ID3D11Texture2D* tex, const void* depthKey, const char** how) {
    if (auto it = m_imageEye.find(tex); it != m_imageEye.end()) {
        *how = "swapchain image";
        return m_lastEye = it->second;
    }
    // A pass's depth buffer tells the eyes apart even when both eyes reuse one
    // colour target (DCS's geometry pass reuses its G-buffer array).
    if (m_phaseOk) {
        *how = "drawing order";
        return m_lastEye = m_phaseEye;
    }
    const void* key = depthKey ? depthKey : tex;
    const void** seen = m_frameKey[depthKey ? 1 : 0];
    *how = depthKey ? "depth bind order" : "bind order";
    for (int e = 0; e < 2; e++) {
        if (seen[e] == key) return m_lastEye = e;
        if (!seen[e]) {
            seen[e] = key;
            return m_lastEye = e;
        }
    }
    *how = "third target, last eye";
    return m_lastEye;
}

// Logs the share of each rate per eye and saves the mask as a PNG next to the
// log, so a mask can be checked without the headset.
void Vrs::reportMask(const std::vector<uint8_t>& px, int tw, int th, int w, int kind, const char* mode) {
    const int T = NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH;
    int split = kind == kPair ? (w / 2 + T - 1) / T : tw;  // first tile column of the right eye
    for (int part = 0; part < (kind == kPair ? 2 : 1); part++) {
        int x0 = part ? split : 0, x1 = part ? tw : split;
        int eye = kind == kPair ? part : kind;
        double n[3] = {}, total = 0;
        for (int y = 0; y < th; y++)
            for (int x = x0; x < x1; x++) {
                uint8_t r = px[(size_t)y * tw + x];
                n[r == k1x1 ? 0 : (r == k2x1 || r == k1x2) ? 1 : 2]++;
                total++;
            }
        if (total > 0)
            logf("vrs: mask %s %s%s %dx%d: 1x1 %.1f%%, 2x1/1x2 %.1f%%, 2x2+ %.1f%%", mode, kind == kPair ? "pair " : "", eye ? "R" : "L",
                 (x1 - x0) * T, th * T, 100 * n[0] / total, 100 * n[1] / total, 100 * n[2] / total);
    }
    wchar_t name[128];
    swprintf(name, 128, L"\\mask_%hs_%hs_%dx%d.png", mode, kind == kPair ? "pair" : kind == kLeft ? "L" : "R", w,
             th * T);
    dumpMaskPng(px, tw, th, 4, logDir() + name);
}

MaskGeometry Vrs::maskGeometry() const {
    MaskGeometry geo;
    if (m_haveGeometry) {  // else MaskGeometry's 90 degree default
        memcpy(geo.tan, m_tan, sizeof(geo.tan));
        geo.ipd = m_ipd;
    }
    return geo;
}

void Vrs::fill(Mask& m, int w, int h, int kindIn) {
    // The SSAO/X mask: the eye mask's rings with the effects' own rates
    // ([effects] mid_rate, far_rate, edge_rate; default 1x2, 2x2, 4x4).
    const bool soft = (kindIn & kSoft) != 0;
    const int kind = kindIn & 3;
    Config cfg = m_cfg;
    if (soft) {
        cfg.vrsMid = cfg.fxMid;
        cfg.vrsFar = cfg.fxFar;
        cfg.vrsEdgeRate = cfg.fxEdgeRate;
    }
    // With an upscaler 4x4 geometry shows artefacts in the headset: DLSS builds
    // the picture from it, and each coarse pixel covers more of the view.
    if (!soft && m_upscaled) {
        for (VrsRing* r : {&cfg.vrsMid, &cfg.vrsFar, &cfg.vrsEdgeRate})
            if (*r == VrsRing::k4x4 || *r == VrsRing::k4x2 || *r == VrsRing::k2x4) *r = VrsRing::k2x2;
        // Radial is 4x2 / 2x4 / 4x4 in the outer rings.
        for (VrsRing* r : {&cfg.vrsFar, &cfg.vrsEdgeRate})
            if (*r == VrsRing::kRadial) *r = VrsRing::k2x2;
    }
    const bool down = soft && (kindIn & kStepDown);
    if (down) {  // adaptive, GPU busy: [effects] perf_*_rate
        cfg.vrsInnerRate = cfg.fxPerfInner;
        cfg.vrsMid = cfg.fxPerfMid;
        cfg.vrsFar = cfg.fxPerfFar;
        cfg.vrsEdgeRate = cfg.fxPerfEdge;
    }
    const int T = NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH;
    int tw = (w + T - 1) / T, th = (h + T - 1) / T;
    std::vector<uint8_t> px((size_t)tw * th);
    buildMask(cfg, maskGeometry(), px, tw, th, w, h, kind);
    if (m_haveGeometry && !m_loggedBinocular) {
        m_loggedBinocular = true;
        logf("vrs: binocular mask, nose margin %.3f (tan) for %.2f m", 0.5f * m_ipd / m_cfg.vrsNear, m_cfg.vrsNear);
    }
    reportMask(px, tw, th, w, kind, down ? "ssao_down" : soft ? "ssao" : "binocular");
    eyeFilled(m, cfg, w, h, kind, px);  // eye tracking: the rings where the eyes look

    if (!m.tex) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = tw;
        td.Height = th;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8_UINT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m.tex))) return;
        m_device->CreateShaderResourceView(m.tex.Get(), nullptr, &m.srv);

        NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC d = {};
        d.version = NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC_VER;
        d.Format = DXGI_FORMAT_R8_UINT;
        d.ViewDimension = NV_SRRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipSlice = 0;
        NvAPI_Status st = NvAPI_D3D11_CreateShadingRateResourceView(m_device.Get(), m.tex.Get(), &d, &m.srrv);
        if (st != NVAPI_OK) {
            logf("vrs: CreateShadingRateResourceView failed (%d)", st);
            m.srrv = nullptr;
        }
        logf("vrs: shading-rate image %dx%d tiles for %dx%d (%s%s)", tw, th, w, h,
             down ? "SSAO stepped down, " : soft ? "SSAO, " : "",
             kind == kPair ? "side-by-side pair" : kind == kLeft ? "left eye" : "right eye");
    }
    ComPtr<ID3D11DeviceContext> ctx;
    m_device->GetImmediateContext(&ctx);
    ctx->UpdateSubresource(m.tex.Get(), 0, nullptr, px.data(), tw, 0);
    m.version = m_version;
}

Vrs::Mask* Vrs::maskFor(int w, int h, int kind) {
    Mask& m = m_masks[{w, h, kind}];
    if (!m.tex || m.version != m_version) fill(m, w, h, kind);
    return m.tex ? &m : nullptr;
}

Vrs::Mask* Vrs::findMask(int w, int h, int kind) {
    auto it = m_masks.find({w, h, kind});
    if (it != m_masks.end()) it->second.eye.lastUsed = m_eye.frame;
    return it != m_masks.end() && it->second.tex ? &it->second : nullptr;
}

void Vrs::prepare() {
    if (!m_ready) return;
    std::lock_guard lock(m_mutex);
    int w = m_eyeW.load(), h = m_eyeH.load();
    if (!m_device || w <= 0 || h <= 0) return;
    if (upscaled() != m_upscaled) {
        m_upscaled = !m_upscaled;
        m_version++;
        logf("vrs: upscaling %s", m_upscaled ? "on, geometry at most 2x2" : "off, geometry rates as set");
    }
    if (m_cfg.vrs) {
        maskFor(w, h, kLeft);
        maskFor(w, h, kRight);
        maskFor(2 * w, h, kPair);
        const int sw = m_sceneW.load(), sh = m_sceneH.load();
        if (sw > 0 && (sw != w || sh != h)) {
            maskFor(sw, sh, kLeft);
            maskFor(sw, sh, kRight);
        }
    }
    // The SSAO rings at eye size, for the headset's border lines: with
    // foveated SSAO or water, whether or not the geometry passes have VRS.
    if (m_cfg.ssaoShowBorder && (m_cfg.ssaoFoveate || m_cfg.xFoveate)) {
        const int soft = kSoft | (m_stepDown.load() ? kStepDown : 0);
        maskFor(w, h, soft | kLeft);
        maskFor(w, h, soft | kRight);
        maskFor(2 * w, h, soft | kPair);
    }
    eyeRefresh();
}

ID3D11ShaderResourceView* Vrs::maskSrvForImage(ID3D11Texture2D* image, int w, int h, bool soft) {
    if (!m_ready) return nullptr;
    std::lock_guard lock(m_mutex);
    int eyeW = m_eyeW.load(), eyeH = m_eyeH.load();
    if (!m_device || eyeW <= 0 || h != eyeH) return nullptr;
    if (soft ? !(m_cfg.ssaoFoveate || m_cfg.xFoveate) : !m_cfg.vrs) return nullptr;  // nothing to show
    Mask* m = nullptr;
    const int extra = soft ? kSoft | (m_stepDown.load() ? kStepDown : 0) : 0;
    if (w == 2 * eyeW) {
        m = findMask(w, h, kPair | extra);
    } else if (w == eyeW) {
        auto it = m_imageEye.find(image);
        m = findMask(w, h, (it != m_imageEye.end() ? it->second : kLeft) | extra);
    }
    return m ? m->srv.Get() : nullptr;
}

void Vrs::setRates(ID3D11DeviceContext* ctx, bool on, ID3D11NvShadingRateResourceView_V1* srrv) {
    CtxState& cs = m_ctx[ctx];
    if (cs.on == on && cs.srrv == srrv) return;

    NvAPI_Status st = NVAPI_OK;
    if (on) {
        if (cs.srrv != srrv) st = NvAPI_D3D11_RSSetShadingRateResourceView(ctx, srrv);
        if (st == NVAPI_OK && !cs.on) {
            NV_D3D11_VIEWPORT_SHADING_RATE_DESC vps[NV_MAX_NUM_VIEWPORTS] = {};
            for (auto& vp : vps) {
                vp.enableVariablePixelShadingRate = true;
                for (int i = 0; i < NV_MAX_PIXEL_SHADING_RATES; i++)
                    vp.shadingRateTable[i] = i < kRateCount ? kNvRates[i] : NV_PIXEL_X1_PER_RASTER_PIXEL;
            }
            NV_D3D11_VIEWPORTS_SHADING_RATE_DESC desc = {};
            desc.version = NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_VER;
            desc.numViewports = NV_MAX_NUM_VIEWPORTS;
            desc.pViewports = vps;
            st = NvAPI_D3D11_RSSetViewportsPixelShadingRates(ctx, &desc);
        }
    } else {
        NV_D3D11_VIEWPORTS_SHADING_RATE_DESC desc = {};
        desc.version = NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_VER;
        desc.numViewports = 0;  // disables VRS on all viewports
        st = NvAPI_D3D11_RSSetViewportsPixelShadingRates(ctx, &desc);
    }
    if (st != NVAPI_OK) {
        if (!m_loggedError) logf("vrs: NVAPI call failed (%d) on context %p", st, (void*)ctx);
        m_loggedError = true;
        return;
    }
    if (cs.on != on) m_ctxOn.fetch_add(on ? 1 : -1, std::memory_order_relaxed);
    cs.on = on;
    cs.srrv = on ? srrv : nullptr;
}

void Vrs::disableOn(ID3D11DeviceContext* ctx) {
    if (!m_ready) return;
    std::lock_guard lock(m_mutex);
    auto it = m_ctx.find(ctx);
    if (it != m_ctx.end() && it->second.on) setRates(ctx, false, nullptr);
}

void Vrs::invalidate(ID3D11DeviceContext* ctx) {
    if (!m_ready) return;
    // After SwapDeviceContextState the vtable holds "state changed" variants
    // that put the fast-path functions back on the first call. Hook both: the
    // ones there now, then (after a harmless call) the ones it switches back to.
    hookContext(ctx);
    ctx->OMGetRenderTargets(0, nullptr, nullptr);
    hookContext(ctx);
    std::lock_guard lock(m_mutex);
    auto it = m_ctx.find(ctx);
    if (it == m_ctx.end()) return;
    if (it->second.on) m_ctxOn.fetch_sub(1, std::memory_order_relaxed);
    m_ctx.erase(it);
}

const char* fmtName(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_UNKNOWN: return "-";
        case DXGI_FORMAT_R8G8B8A8_UNORM: return "RGBA8";
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return "RGBA8_SRGB";
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return "RGBA8_TYPELESS";
        case DXGI_FORMAT_B8G8R8A8_UNORM: return "BGRA8";
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return "BGRA8_SRGB";
        case DXGI_FORMAT_R10G10B10A2_UNORM: return "RGB10A2";
        case DXGI_FORMAT_R11G11B10_FLOAT: return "R11G11B10F";
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return "RGBA16F";
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return "RGBA32F";
        case DXGI_FORMAT_R16G16_FLOAT: return "RG16F";
        case DXGI_FORMAT_R32_FLOAT: return "R32F";
        case DXGI_FORMAT_R16_FLOAT: return "R16F";
        case DXGI_FORMAT_R8_UNORM: return "R8";
        case DXGI_FORMAT_R8G8_UNORM: return "RG8";
        case DXGI_FORMAT_D24_UNORM_S8_UINT: return "D24S8";
        case DXGI_FORMAT_D32_FLOAT: return "D32F";
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32FS8";
        case DXGI_FORMAT_D16_UNORM: return "D16";
        default: return nullptr;
    }
}

// The app's debug name for an object or, failing that, for its resource
// ("" if it set none; release builds usually don't).
void debugName(ID3D11View* view, char* out, size_t size) {
    out[0] = 0;
    if (!view) return;
    UINT len = (UINT)size - 1;
    if (SUCCEEDED(view->GetPrivateData(WKPDID_D3DDebugObjectName, &len, out)) && len) {
        out[std::min<size_t>(len, size - 1)] = 0;
        return;
    }
    ComPtr<ID3D11Resource> res;
    view->GetResource(&res);
    len = (UINT)size - 1;
    if (res && SUCCEEDED(res->GetPrivateData(WKPDID_D3DDebugObjectName, &len, out)) && len)
        out[std::min<size_t>(len, size - 1)] = 0;
    else
        out[0] = 0;
}

void appendFmt(char* buf, size_t size, DXGI_FORMAT f) {
    size_t len = strlen(buf);
    if (const char* n = fmtName(f))
        snprintf(buf + len, size - len, "%s", n);
    else
        snprintf(buf + len, size - len, "fmt%d", (int)f);
}

// Identifies a pass's depth buffer (+ array slice); null without one.
static const void* depthKeyOf(ID3D11DepthStencilView* dsv) {
    if (!dsv) return nullptr;
    ComPtr<ID3D11Resource> res;
    dsv->GetResource(&res);
    D3D11_DEPTH_STENCIL_VIEW_DESC dd;
    dsv->GetDesc(&dd);
    UINT slice = dd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY     ? dd.Texture2DArray.FirstArraySlice
                 : dd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY ? dd.Texture2DMSArray.FirstArraySlice
                                                                            : 0;
    return (const char*)res.Get() + (slice & 15);  // resources are 16-byte aligned
}

void Vrs::onSetRenderTargets(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtvs,
                             ID3D11DepthStencilView* dsv) {
    if (!m_ready) return;
    // vrs=0 and no tracing: a few atomic loads per bind, nothing else.
    const bool tracing = m_tracing.load(std::memory_order_relaxed);
    const bool timing = m_timing.load(std::memory_order_relaxed);
    if (!tracing && !timing && !m_wanted.load(std::memory_order_relaxed) &&
        m_ctxOn.load(std::memory_order_relaxed) == 0 && !m_ssaoFoveate.load(std::memory_order_relaxed) &&
        !m_ssaoOff.load(std::memory_order_relaxed) && !m_xFoveate.load(std::memory_order_relaxed) &&
        !m_xOff.load(std::memory_order_relaxed) && !m_sslrOff.load(std::memory_order_relaxed) &&
        !m_skipCtx.load(std::memory_order_relaxed))
        return;
    // Another device's context: nothing here is for it. It is still listed by vrs_trace.
    const bool ours = ownContext(ctx);
    if (!ours && !tracing && !timing) return;
    int eyeW = m_eyeW.load(std::memory_order_relaxed), eyeH = m_eyeH.load(std::memory_order_relaxed);
    const bool arrayTargets = m_arrayTargets.load(std::memory_order_relaxed);
    // With an upscaler (DLSS) the 3D scene is smaller than the eye: passes of
    // its size are the main eye passes too.
    const int sw = m_sceneW.load(std::memory_order_relaxed), sh = m_sceneH.load(std::memory_order_relaxed);
    auto eyeSize = [&](int tw, int th) {
        return eyeW > 0 && ((tw == eyeW && th == eyeH) || (sw > 0 && tw == sw && th == sh));
    };

    // Is this one of the main eye passes? (No lock needed: the RT checks only.)
    int w = 0, h = 0, samples = 1;
    bool doubleWide = false, want = false;
    DXGI_FORMAT fmt0 = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D11Texture2D> tex;
    int slice = -1;         // the one slice of an array drawn to
    char slices[48] = "";  // texture-array views (trace/timing only; they don't get VRS)
    if ((eyeW > 0 || tracing || timing) && n >= 1 && rtvs && rtvs[0]) {
        D3D11_RENDER_TARGET_VIEW_DESC rd;
        rtvs[0]->GetDesc(&rd);
        fmt0 = rd.Format;
        if (rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ||
            rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS) {
            ComPtr<ID3D11Resource> res;
            rtvs[0]->GetResource(&res);
            if (SUCCEEDED(res.As(&tex))) {
                D3D11_TEXTURE2D_DESC td;
                tex->GetDesc(&td);
                w = (int)td.Width;
                h = (int)td.Height;
                samples = (int)td.SampleDesc.Count;
                if (eyeSize(w, h))
                    want = true;
                else if (eyeW > 0 && h == eyeH && w == 2 * eyeW)
                    want = doubleWide = true;
            }
        } else if (rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ||
                   rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY) {
            ComPtr<ID3D11Resource> res;
            rtvs[0]->GetResource(&res);
            ComPtr<ID3D11Texture2D> arr;
            if (SUCCEEDED(res.As(&arr))) {
                D3D11_TEXTURE2D_DESC td;
                arr->GetDesc(&td);
                w = (int)td.Width;
                h = (int)td.Height;
                samples = (int)td.SampleDesc.Count;
                bool ms = rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
                UINT first = ms ? rd.Texture2DMSArray.FirstArraySlice : rd.Texture2DArray.FirstArraySlice;
                UINT count = ms ? rd.Texture2DMSArray.ArraySize : rd.Texture2DArray.ArraySize;
                snprintf(slices, sizeof(slices), " array slice %u+%u of %u", first, count, td.ArraySize);
                if (count == 1) slice = (int)first;
                // One slice of an eye-size array: renders like a plain eye target.
                if (count == 1 && eyeSize(w, h) && arrayTargets) {
                    want = true;
                    tex = arr;
                }
            }
        } else if (tracing || timing) {
            snprintf(slices, sizeof(slices), " view dim %d", (int)rd.ViewDimension);
        }
    }
    // No colour target (depth-only pass): show the depth buffer's size instead.
    if ((tracing || timing) && w == 0 && dsv) {
        ComPtr<ID3D11Resource> res;
        dsv->GetResource(&res);
        ComPtr<ID3D11Texture2D> dt;
        if (SUCCEEDED(res.As(&dt))) {
            D3D11_TEXTURE2D_DESC td;
            dt->GetDesc(&td);
            w = (int)td.Width;
            h = (int)td.Height;
            samples = (int)td.SampleDesc.Count;
            if (!slices[0] && td.ArraySize > 1) snprintf(slices, sizeof(slices), " depth array of %u", td.ArraySize);
        }
    }

    // Everything about this bind that could tell passes apart.
    const bool cycling = m_cycling.load(std::memory_order_relaxed);
    const bool skipping = m_skipping.load(std::memory_order_relaxed);
    char fmts[160] = "", depth[32] = "none", names[160] = "";
    if (tracing || timing || ((cycling || skipping) && want)) {
        if (tracing || timing) {  // the names are only in their lines, not in vrs_skip's or vrs_cycle's pass types
            char rn[64] = "", dn[64] = "";
            debugName(n && rtvs ? rtvs[0] : nullptr, rn, sizeof(rn));
            debugName(dsv, dn, sizeof(dn));
            if (rn[0] || dn[0]) snprintf(names, sizeof(names), " \"%s\"/\"%s\"", rn, dn);
        }
        for (UINT i = 0; i < n && i < 8 && rtvs; i++) {
            if (i) strcat_s(fmts, "+");
            if (!rtvs[i]) {
                strcat_s(fmts, "null");
                continue;
            }
            D3D11_RENDER_TARGET_VIEW_DESC rd;
            rtvs[i]->GetDesc(&rd);
            appendFmt(fmts, sizeof(fmts), rd.Format);
        }
        if (!n || !rtvs) strcpy_s(fmts, "none");
        if (dsv) {
            D3D11_DEPTH_STENCIL_VIEW_DESC dd;
            dsv->GetDesc(&dd);
            depth[0] = 0;
            appendFmt(depth, sizeof(depth), dd.Format);
        }
    }

    std::lock_guard lock(m_mutex);
    if (m_skipCtx.load(std::memory_order_relaxed) == ctx) endSkip(ctx);
    // The scene's render size, which the effects' sizes follow.
    if (ours && scenePass(n, rtvs, dsv, w, h, eyeW, eyeH)) {
        if (w > m_seenW) m_seenW = w, m_seenH = h;
        if (!m_sceneW) setScene(w, h);
        const char* how = "";
        eyeOf(tex.Get(), depthKeyOf(dsv), &how);  // also with vrs=0: which eye the effects after it are for
    }
    const int sceneW = m_sceneW ? m_sceneW.load() : eyeW, sceneH = m_sceneW ? m_sceneH.load() : eyeH;
    // [effects] SSAO (its half-size passes) and X (an unidentified 2/3-size
    // HDR pass, one per eye): skipped, or foveated with the soft mask.
    const char* ssaoNote = "";
    const char* ssaoDecision = nullptr;
    bool ssaoOn = false;
    const bool ssaoOff = m_ssaoOff.load(std::memory_order_relaxed) || m_adaptSkip.load(std::memory_order_relaxed);
    const bool ssaoFov = m_ssaoFoveate.load(std::memory_order_relaxed);
    const bool xOff = m_xOff.load(std::memory_order_relaxed);
    const bool xFov = m_xFoveate.load(std::memory_order_relaxed);
    const char* effect = nullptr;
    bool fxOff = false;
    if (ours && (ssaoOff || ssaoFov)) {
        if (Ssao kind = ssaoPass(n, rtvs, dsv, w, h, sceneW, sceneH)) {
            if (!m_ssaoLogged) {
                m_ssaoLogged = true;
                logf("effects: SSAO %s pass found, %dx%d", kind == kSsaoAo ? "AO" : "blur", w, h);
            }
            effect = "SSAO";
            fxOff = ssaoOff;
        }
    }
    if (ours && (xOff || xFov) && !effect && xPass(n, rtvs, dsv, w, h, eyeW, eyeH, sceneW, sceneH)) {
        if (!m_xLogged) {
            m_xLogged = true;
            logf("effects: X pass found, %dx%d", w, h);
        }
        effect = "X";
        fxOff = xOff;
    }
    // SSLR is recognised by its place in the frame too: DCS draws the geometry
    // into the first slices of a scene-size array, later into slices 2 to 4, then
    // SSLR, then the lighting into [RGBA16F]. Another half-size RGBA8 pass comes
    // before slice 2 and must not be cleared.
    if (ours && dsv && slice >= 0 && w == sceneW && h == sceneH) m_sslrNext = slice > 0;
    if (ours && w == sceneW && h == sceneH && fmt0 == DXGI_FORMAT_R16G16B16A16_FLOAT) m_sslrNext = false;
    bool sslr = false, sslrTimed = false;
    if (ours) {
        int p = m_phase.load(std::memory_order_relaxed);
        if (dsv && slice >= 0 && w == sceneW && h == sceneH) {
            p = slice > 0 ? kGeometry2 : kGeometry;
            m_sceneCtx = ctx;
        } else if (w == sceneW && h == sceneH && fmt0 == DXGI_FORMAT_R16G16B16A16_FLOAT) {
            p = kLighting;
        } else if (p >= kGeometry2 && p < kLighting) {
            if ((sslr = sslrPass(n, rtvs, dsv, w, h, sceneW, sceneH)))
                p = std::clamp(p + 1, (int)kSslr1, (int)kSslr4);
            else if (Ssao k = ssaoPass(n, rtvs, dsv, w, h, sceneW, sceneH))
                p = k == kSsaoAo ? kAo : kAoBlur;
        }
        m_phase.store(p, std::memory_order_relaxed);
        sslrTimed = sslr || p == kSslr1;  // its compute work comes after the first pass's next bind
    }
    if (sslrSkipped()) sslrTimed = false;
    if (sslr && sslrSkipped()) {
        if (!m_sslrLogged) {
            m_sslrLogged = true;
            logf("effects: SSLR pass found, %dx%d", w, h);
        }
        m_skipRtv = rtvs[0];
        std::fill(std::begin(m_skipClear), std::end(m_skipClear), 0.0f);  // no reflection
        beginSkip(ctx);
        ssaoNote = " SSLR skipped";
        ssaoDecision = "off (SSLR skipped)";
    }
    if (effect) {
        const bool x = effect[0] == 'X';
        if (fxOff) {
            m_skipRtv = rtvs[0];
            // SSAO: white = no occlusion. X (colour): black, to show what it drew.
            const float v = x ? 0.0f : 1.0f;
            m_skipClear[0] = m_skipClear[1] = m_skipClear[2] = m_skipClear[3] = v;
            beginSkip(ctx);
            ssaoNote = x ? " X skipped" : " SSAO skipped";
            ssaoDecision = x ? "off (X skipped)" : "off (SSAO skipped)";
        } else if (ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) {
            int eye = m_phaseOk ? m_phaseEye : m_lastEye;
            Mask* m = maskFor(w, h, kSoft | eye | (m_stepDown.load(std::memory_order_relaxed) ? kStepDown : 0));
            if (m && m->srrv) {
                m->eye.lastUsed = m_eye.frame;
                setRates(ctx, true, m->srrv);
                ssaoOn = true;
                ssaoNote = x ? " X foveated" : " SSAO foveated";
                ssaoDecision = x ? (eye ? "VRS on (X foveated), right eye" : "VRS on (X foveated), left eye")
                                 : (eye ? "VRS on (SSAO foveated), right eye" : "VRS on (SSAO foveated), left eye");
            }
        }
    }
    // Adaptive's pass timing: an effect pass runs from its bind to the next bind.
    if (m_fxCur.disjoint) fxBind(ctx, (effect && !fxOff) || sslrTimed, effect && effect[0] != 'X');
    // A swapchain image bound as a target: the app is writing that eye's final
    // image, so (for the drawing-order rule) what follows is the next eye.
    if (want && tex && !m_imageEye.empty()) {
        if (auto it = m_imageEye.find(tex.Get()); it != m_imageEye.end()) {
            if (it->second == 0) {
                m_phaseEye = 1;
                if (m_phaseSeen == 0) m_phaseSeen = 1;
                else if (m_phaseSeen == 2) m_phaseSeen = -1;  // left again after right
            } else if (it->second == 1) {
                m_phaseSeen = m_phaseSeen >= 1 ? 2 : -1;      // right before left: unexpected
            }
        }
    }
    // Log the first eye-size binds after VRS starts, to see which passes get VRS.
    bool trace = !tracing && m_traced < 60 && want;
    const char* decision = ssaoDecision ? ssaoDecision
                           : !ours      ? "off (another device)"
                           : want       ? (m_cfg.vrs ? (dsv ? "off (no mask yet)" : "off (no depth)") : "off (vrs=0)")
                                        : "off (not eye size)";
    const char* eyeName = "";
    const char* how = "";
    bool on = ssaoOn;
    if (ours && want && !ssaoDecision && m_cfg.vrs && (dsv || !m_cfg.vrsRequireDepth)) {
        how = "pair";
        // Depth buffer (+ array slice) of this pass, to tell the eyes apart.
        const void* depthKey = doubleWide ? nullptr : depthKeyOf(dsv);
        int kind = doubleWide ? kPair : eyeOf(tex.Get(), depthKey, &how);
        eyeName = kind == kPair ? "side-by-side" : kind == kLeft ? "left eye" : "right eye";
        Mask* m = findMask(w, h, kind);
        bool skip = false;
        char key[256] = "";
        if (cycling || skipping)
            snprintf(key, sizeof(key), "%s%s x%d [%s] depth=[%s]", doubleWide ? "pair" : "eye", slices[0] ? " array" : "",
                     samples, fmts, depth);
        if (skipping) {  // vrs_skip: never these pass types
            char k[sizeof(key)];  // in lower case, as the patterns are; on the stack: this is every eye pass's bind
            size_t len = 0;
            for (; key[len]; len++) k[len] = (char)std::tolower((unsigned char)key[len]);
            k[len] = 0;
            for (auto& pat : m_cfg.vrsSkip)
                if (strstr(k, pat.c_str())) {
                    skip = true;
                    decision = "off (vrs_skip)";
                    break;
                }
        }
        if (cycling && !skip) {  // only the pass type whose turn it is
            size_t i = 0;
            while (i < m_cycleKeys.size() && m_cycleKeys[i] != key) i++;
            if (i == m_cycleKeys.size()) {
                m_cycleKeys.emplace_back(key);
                m_cycleCount.push_back(0);
                m_cycleLast.push_back(0);
                logf("vrs cycle: pass type %d: %s", (int)i + 1, key);
            }
            m_cycleCount[i]++;
            skip = (int)i + 1 != m_cycleStep.load(std::memory_order_relaxed);
            if (skip) decision = "off (vrs_cycle: not its turn)";
        }
        if (m && m->srrv && !skip) {
            setRates(ctx, true, m->srrv);
            m_passes.fetch_add(1, std::memory_order_relaxed);
            decision = "VRS on";
            on = true;
        }
    }
    if (trace)
        logf("vrs: bind %d: %dx%d tex %p depth=%d ctx %p -> %s%s%s%s%s%s", ++m_traced, w, h, (void*)tex.Get(),
             dsv != nullptr, (void*)ctx, decision, on ? ", " : "", on ? eyeName : "", on ? " (" : "", on ? how : "",
             on ? ")" : "");
    if (tracing || timing) {
        if (timing) {
            char key[256];
            snprintf(key, sizeof(key), "%s%dx%d x%d%s [%s] depth=[%s]%s%s%s", doubleWide ? "pair " : want ? "eye " : "",
                     w, h, samples, slices, fmts, depth, names, ssaoNote[0] ? "" : on ? " VRS" : want ? " full rate" : "",
                     ssaoNote);
            stampBind(ctx, key);
            m_bindKey = key;
            m_bindCtx = ctx;
        }
    }
    if (tracing) {
        int idx = ++m_bindIdx;
        int eyeIdx = want ? ++m_eyeBindIdx : 0;
        char eyeIdxStr[16] = "-";
        if (want) snprintf(eyeIdxStr, sizeof(eyeIdxStr), "%d", eyeIdx);
        logf("trace f%d #%d eye#%s: %dx%d x%d%s rt=%u [%s] depth=[%s]%s tex %p ctx %p (%s) -> %s%s%s", m_traceFrame,
             idx, eyeIdxStr, w, h, samples, slices, n, fmts, depth, names, (void*)tex.Get(), (void*)ctx,
             ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED ? "deferred" : "immediate", decision, on ? ", " : "",
             eyeName);
        (void)fmt0;
    }
    if (on) return;
    if (m_ctxOn.load(std::memory_order_relaxed) == 0) return;  // VRS isn't on anywhere: most binds
    auto it = m_ctx.find(ctx);
    if (it != m_ctx.end() && it->second.on) setRates(ctx, false, nullptr);
}

bool Vrs::scenePass(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, int w, int h, int eyeW,
                    int eyeH) const {
    if (!dsv || n < 5 || !rtvs || eyeW <= 0 || eyeH <= 0 || w <= 0 || h <= 0) return false;
    // At most the eye size, at least a quarter of it, and the eye's shape
    // (within 2%: upscalers round the size), so not a mirror or a camera view.
    if (w > eyeW || h > eyeH || w < eyeW / 4) return false;
    if (std::abs((double)w * eyeH / ((double)h * eyeW) - 1.0) > 0.02) return false;
    int rg8 = 0;  // DLAA and DLSS add a target for motion vectors
    for (UINT i = 0; i < n; i++) {
        if (!rtvs[i]) continue;
        D3D11_RENDER_TARGET_VIEW_DESC rd;
        rtvs[i]->GetDesc(&rd);
        rg8 += rd.Format == DXGI_FORMAT_R8G8_UNORM;
    }
    return rg8 >= 5;
}

bool Vrs::xPass(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, int w, int h, int eyeW,
                int eyeH, int sceneW, int sceneH) const {
    // X: one [RGBA16F] target at 2/3 of the eye size (2218x2181 for 3328x3272),
    // no depth buffer.
    if (dsv || n != 1 || !rtvs || !rtvs[0] || eyeW <= 0) return false;
    // With an upscaler too: DLSS Quality's scene (2048x2016) is then almost the
    // same size as water (2047x2013), so the scene's exact size is ruled out.
    if (w == sceneW && h == sceneH) return false;
    if (std::abs(w - eyeW * 2 / 3) > 1 || std::abs(h - eyeH * 2 / 3) > 1) return false;
    D3D11_RENDER_TARGET_VIEW_DESC rd;
    rtvs[0]->GetDesc(&rd);
    return rd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D;
}

// " 576x566 [RGBA8]", " 576x566 mip 2 [R16F]", " 64x64x64 3D [..]" or " buffer";
// w, h: of the 2D texture (that mip), else 0.
static void describeView(ID3D11View* view, DXGI_FORMAT f, UINT mip, char* out, size_t size, int& w, int& h) {
    ComPtr<ID3D11Resource> res;
    view->GetResource(&res);
    ComPtr<ID3D11Texture2D> t2;
    ComPtr<ID3D11Texture3D> t3;
    char fmt[24] = "", at[16] = "";
    appendFmt(fmt, sizeof(fmt), f);
    if (mip) snprintf(at, sizeof(at), " mip %u", mip);
    w = h = 0;
    const size_t len = strlen(out);
    if (SUCCEEDED(res.As(&t2))) {
        D3D11_TEXTURE2D_DESC d;
        t2->GetDesc(&d);
        w = (int)std::max(1u, d.Width >> mip);
        h = (int)std::max(1u, d.Height >> mip);
        char arr[16] = "";
        if (d.ArraySize > 1) snprintf(arr, sizeof(arr), " of %u", d.ArraySize);
        snprintf(out + len, size - len, " %dx%d%s%s [%s]", w, h, arr, at, fmt);
    } else if (SUCCEEDED(res.As(&t3))) {
        D3D11_TEXTURE3D_DESC d;
        t3->GetDesc(&d);
        snprintf(out + len, size - len, " %ux%ux%u 3D%s [%s]", d.Width, d.Height, d.Depth, at, fmt);
    } else {
        snprintf(out + len, size - len, " buffer");
    }
}

static UINT mipOf(const D3D11_SHADER_RESOURCE_VIEW_DESC& d) {
    return d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D        ? d.Texture2D.MostDetailedMip
           : d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? d.Texture2DArray.MostDetailedMip
                                                                   : 0;
}

bool Vrs::onDispatch(ID3D11DeviceContext* ctx, const UINT* groups) {
    if (!m_ready) return false;
    const bool tracing = m_tracing.load(std::memory_order_relaxed), timing = m_timing.load(std::memory_order_relaxed);
    const int phase = m_phase.load(std::memory_order_relaxed);
    // SSLR's: between its passes, writing 2D textures of at most half the scene's
    // size. DCS makes mips 1 to 3 of its result there, after the first pass.
    const bool place = phase >= kSslr1 && phase <= kSslr4;
    const bool off = place && sslrSkipped();
    // DCS's step that prepares its lights: about 100,000 of something in groups of 64, on
    // buffers only. 1563 groups in the P-51, 1564 in the Fw 190 A-8. Others are looked at for the log.
    if (groups && groups[0] >= 256 && groups[1] == 1 && groups[2] == 1 && m_lightsOn.load(std::memory_order_relaxed) &&
        ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && ownContext(ctx)) {
        std::lock_guard lock(m_mutex);
        lightsBegin(ctx, groups[0]);
    }
    if (!tracing && !timing && !off) return false;
    std::lock_guard lock(m_mutex);
    ComPtr<ID3D11UnorderedAccessView> uav[D3D11_PS_CS_UAV_REGISTER_COUNT];
    ctx->CSGetUnorderedAccessViews(0, (UINT)std::size(uav), uav[0].GetAddressOf());
    char outs[160] = "";
    int textures = 0;
    const int sceneW = m_sceneW ? m_sceneW.load() : m_eyeW.load(), sceneH = m_sceneW ? m_sceneH.load() : m_eyeH.load();
    bool halfSize = true;
    for (auto& u : uav) {
        if (!u) continue;
        D3D11_UNORDERED_ACCESS_VIEW_DESC d;
        u->GetDesc(&d);
        const UINT mip = d.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D        ? d.Texture2D.MipSlice
                         : d.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2DARRAY ? d.Texture2DArray.MipSlice
                                                                                 : 0;
        int w, h;
        describeView(u.Get(), d.Format, mip, outs, sizeof(outs), w, h);
        textures += w > 0;
        halfSize = halfSize && (w > 0 ? w <= (sceneW + 1) / 2 && h <= (sceneH + 1) / 2
                                : d.ViewDimension == D3D11_UAV_DIMENSION_BUFFER);
    }
    const bool sslr = place && textures > 0 && halfSize && ctx == m_sceneCtx;
    const bool skip = off && sslr;
    if (tracing || timing) {
        static const char* const kAfter[] = {"other",  "geometry", "geometry 2", "AO",     "SSAO",
                                             "SSLR 1", "SSLR 2",   "SSLR 3",     "SSLR 4", "lighting"};
        char size[40] = "indirect", ins[160] = "", key[480];
        if (groups) snprintf(size, sizeof(size), "%ux%ux%u", groups[0], groups[1], groups[2]);
        ComPtr<ID3D11ShaderResourceView> srv[8];
        ctx->CSGetShaderResources(0, (UINT)std::size(srv), srv[0].GetAddressOf());
        for (auto& s : srv) {
            if (!s) continue;
            D3D11_SHADER_RESOURCE_VIEW_DESC d;
            s->GetDesc(&d);
            int w, h;
            describeView(s.Get(), d.Format, mipOf(d), ins, sizeof(ins), w, h);
        }
        snprintf(key, sizeof(key), "compute after %s, %s:%s from%s%s%s", kAfter[phase], size, outs, ins,
                 sslr ? " (SSLR)" : "", skip ? " skipped" : "");
        if (tracing) {
            ComPtr<ID3D11ComputeShader> cs;
            ctx->CSGetShader(&cs, nullptr, nullptr);
            logf("trace f%d #%d: %s; shader %p ctx %p", m_traceFrame, ++m_bindIdx, key, (void*)cs.Get(), (void*)ctx);
        }
        if (timing) stampBind(ctx, key);
    }
    if (!skip) return false;
    if (!m_computeLogged) {
        m_computeLogged = true;
        logf("effects: SSLR compute found, writes%s", outs);
    }
    const UINT zero[4] = {};
    for (auto& u : uav) {  // no stale reflections; buffers are left alone
        if (!u) continue;
        D3D11_UNORDERED_ACCESS_VIEW_DESC d;
        u->GetDesc(&d);
        if (d.ViewDimension != D3D11_UAV_DIMENSION_BUFFER) ctx->ClearUnorderedAccessViewUint(u.Get(), zero);
    }
    if (timing && ctx == m_bindCtx) stampBind(ctx, m_bindKey.c_str(), true);
    return true;
}

void Vrs::afterDispatch(ID3D11DeviceContext* ctx) {
    if (m_lightCtx.load(std::memory_order_relaxed) == ctx) {
        std::lock_guard lock(m_mutex);
        lightsEnd(ctx);
    }
    if (!m_ready || !m_timing.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(m_mutex);
    if (ctx == m_bindCtx) stampBind(ctx, m_bindKey.c_str(), true);
}

bool Vrs::sslrPass(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, int w, int h,
                   int sceneW, int sceneH) const {
    // DCS: four passes per eye into one [RGBA8] target at half the scene size,
    // no depth buffer.
    if (!m_sslrNext || dsv || n != 1 || !rtvs || !rtvs[0] || sceneW <= 0) return false;
    if ((w != sceneW / 2 && w != (sceneW + 1) / 2) || (h != sceneH / 2 && h != (sceneH + 1) / 2)) return false;
    D3D11_RENDER_TARGET_VIEW_DESC rd;
    rtvs[0]->GetDesc(&rd);
    return rd.Format == DXGI_FORMAT_R8G8B8A8_UNORM && rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D;
}

Vrs::Ssao Vrs::ssaoPass(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, int w, int h,
                        int sceneW, int sceneH) const {
    // DCS: the AO pass writes [R8 AO + R16F] at half the scene size, its blur
    // [R8] at the same size; neither has a depth buffer.
    if (dsv || n < 1 || n > 2 || !rtvs || !rtvs[0] || sceneW <= 0) return kNotSsao;
    if ((w != sceneW / 2 && w != (sceneW + 1) / 2) || (h != sceneH / 2 && h != (sceneH + 1) / 2)) return kNotSsao;
    D3D11_RENDER_TARGET_VIEW_DESC rd;
    rtvs[0]->GetDesc(&rd);
    if (rd.Format != DXGI_FORMAT_R8_UNORM || rd.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D) return kNotSsao;
    if (n == 1) return kSsaoBlur;
    if (!rtvs[1]) return kNotSsao;
    rtvs[1]->GetDesc(&rd);
    return rd.Format == DXGI_FORMAT_R16_FLOAT ? kSsaoAo : kNotSsao;
}

void Vrs::beginSkip(ID3D11DeviceContext* ctx) {
    Bypass bypass;
    UINT count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    ctx->RSGetViewports(&count, m_appVp);
    m_appVpCount = count;
    const D3D11_VIEWPORT one = {0, 0, 1, 1, 0, 1};
    ctx->RSSetViewports(1, &one);
    m_skipCtx.store(ctx, std::memory_order_relaxed);
}

void Vrs::endSkip(ID3D11DeviceContext* ctx) {
    Bypass bypass;
    m_skipCtx.store(nullptr, std::memory_order_relaxed);
    ctx->RSSetViewports(m_appVpCount, m_appVp);
    // The one pixel the pass did shade, and whatever was there before: the
    // neutral value (SSAO: no occlusion).
    if (m_skipRtv) {
        ctx->ClearRenderTargetView(m_skipRtv.Get(), m_skipClear);
        m_skipRtv.Reset();
    }
}

bool Vrs::onSetViewports(ID3D11DeviceContext* ctx, UINT n, const D3D11_VIEWPORT* vps) {
    if (m_skipCtx.load(std::memory_order_relaxed) != ctx) return false;
    std::lock_guard lock(m_mutex);
    if (m_skipCtx.load(std::memory_order_relaxed) != ctx) return false;
    m_appVpCount = std::min<UINT>(n, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
    if (vps && m_appVpCount) memcpy(m_appVp, vps, m_appVpCount * sizeof(D3D11_VIEWPORT));
    return true;
}

}  // namespace bitxr
