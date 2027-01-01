#pragma once
#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>
#include <vector>

#include "config.h"
#include "mask.h"
#include "vrs_eye.h"  // eye tracking

struct ID3D11NvShadingRateResourceView_V1;

namespace bitxr {

// Foveated variable rate shading for D3D11 apps via NVAPI.
//
// Hooks ID3D11DeviceContext::OMSetRenderTargets(+AndUnorderedAccessViews)
// (the d3d11.dll functions themselves, via MinHook). When the app binds a render target the size of an eye
// image (or a double-wide pair) and, by default, a depth buffer, the hook
// binds a shading-rate image: full rate in the centre, coarser towards the
// edges. Any other render target turns VRS off again.
class Vrs {
public:
    static Vrs& get();

    // Called from xrCreateSession. Installs the hooks once per process.
    bool init(ID3D11Device* device, bool wanted = true);  // wanted false: no hooks, only the GPU load
    // Called from xrDestroySession. Hooks stay installed (and the DLL pinned)
    // but become pass-throughs.
    void shutdown();

    void configure(const Config& cfg);
    // Per-eye image size the app renders (taken from submitted projection views).
    void setEyeSize(int w, int h);
    // Projection centre of each eye in [0,1] image coordinates (from the FOV).
    void setEyeCenters(float cxL, float cyL, float cxR, float cyR);
    // Per-eye FOV as tangents {left, right, up, down} (left/down negative) and
    // the distance between the eyes in metres, for the mask.
    void setEyeGeometry(const float tan[2][4], float ipd);
    void setGaze(const GazeRings& gaze);  // eye tracking (vrs_eye.h): where the rings are from now on
    // Tells the hook which eye a swapchain image shows, so an app that renders
    // straight into per-eye swapchain images gets the right eye's mask.
    void setImageEye(ID3D11Texture2D* image, int eye);
    void forgetImage(ID3D11Texture2D* image);
    // Start of a frame: resets the per-frame eye guess for other render targets
    // (first distinct eye-size texture bound in a frame = left, second = right).
    void beginFrame();
    // End of a frame (xrEndFrame, render thread). With vrs_trace=3: closes this
    // frame's per-pass GPU timing, collects older frames' results (never
    // waits) and logs a summary every interval. Otherwise does nothing.
    void endFrame();
    // [effects] adaptive: foveated SSAO/X stepped down one rate right now.
    bool stepDown() const { return m_stepDown.load(std::memory_order_relaxed); }
    // [effects] adaptive stage 2: SSAO skipped right now.
    bool ssaoSkipped() const { return m_adaptSkip.load(std::memory_order_relaxed); }

    // GPU time of DCS's step that prepares its lights, ms per frame (both eyes), over
    // the last second; -1 = not measured, or no such step seen. It is next to nothing
    // until the cockpit's flood lights are on. Measured only while wanted (the panel).
    // The step is known by its size, sizeMin to sizeMax groups, and its four outputs.
    void wantLights(bool on, int sizeMin, int sizeMax) {
        m_lightSizeMin.store(sizeMin, std::memory_order_relaxed);
        m_lightSizeMax.store(sizeMax, std::memory_order_relaxed);
        m_lightsOn.store(on, std::memory_order_relaxed);
    }
    double lightsMs() const { return m_lightsMs.load(std::memory_order_relaxed); }

    // The driver's GPU utilization over the last second, in percent; -1 =
    // unknown. Render thread only. Each call asks the driver.
    double readGpuLoad();

    // Creates/refreshes the shading-rate images for the current eye size and
    // settings. Uses the immediate context, so call it on the render thread
    // (from xrEndFrame). The hook itself only looks masks up.
    void prepare();

    // Turn VRS off on a context (before bitxr's own passes).
    void disableOn(ID3D11DeviceContext* ctx);
    // Forget what we bound on a context, so the next eye pass binds everything
    // again (needed after SwapDeviceContextState, which drops NVAPI's VRS state),
    // and hook any method variants the runtime switched the context to.
    void invalidate(ID3D11DeviceContext* ctx);
    // For the debug overlay: the mask (R8_UINT SRV, one texel per 16x16 tile)
    // the hook would bind for an image of w x h (one eye or a side-by-side
    // pair); null if that size isn't an eye image or masks aren't ready.
    // soft = the SSAO mask's rings at that size (full rate, 1x2, 2x2, 4x4), for
    // the border lines.
    ID3D11ShaderResourceView* maskSrvForImage(ID3D11Texture2D* image, int w, int h, bool soft = false);

    // vrs_cycle: the step shown now (0 = VRS on no pass, n = only on pass type
    // n), or -1 when not cycling. For the overlay's digits.
    // Where eye 'eye' looks straight ahead, in [0,1] image coordinates.
    void eyeCenter(int eye, float& cx, float& cy) {
        std::lock_guard lock(m_mutex);
        cx = m_cx[eye & 1];
        cy = m_cy[eye & 1];
    }
    int cycleStep() const { return m_cycling.load(std::memory_order_relaxed) ? m_cycleStep.load() : -1; }

    bool supported() const { return m_supported; }
    bool active() const;
    // Number of render-target binds that enabled VRS since the last call.
    uint64_t takePassCount() { return m_passes.exchange(0); }

    // Rate indices stored in the mask; they index the NVAPI shading-rate table.
    enum Rate : uint8_t { k1x1, k2x1, k1x2, k2x2, k4x2, k2x4, k4x4, kRateCount };

    // Marks bitxr's own D3D11 calls so the hook ignores them.
    struct Bypass {
        Bypass();
        ~Bypass();
    };

    // Hook entry point.
    void onSetRenderTargets(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtvs,
                            ID3D11DepthStencilView* dsv);
    // RSSetViewports hook: while a skipped pass (ssao_off) is bound on ctx,
    // remembers the app's viewports and returns true (the hook then sets a
    // 1x1 viewport instead, so the pass's draws shade one pixel).
    bool onSetViewports(ID3D11DeviceContext* ctx, UINT n, const D3D11_VIEWPORT* vps);

    // Dispatch hooks, before the call: names it for vrs_trace, and returns true
    // if it must not run (SSLR's, while that is skipped). groups null = DispatchIndirect.
    bool onDispatch(ID3D11DeviceContext* ctx, const UINT* groups);
    void afterDispatch(ID3D11DeviceContext* ctx);

private:
    struct Mask {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        ID3D11NvShadingRateResourceView_V1* srrv = nullptr;
        uint64_t version = 0;
        EyeMask eye;  // eye tracking (vrs_eye.h)
    };
    struct CtxState {
        bool on = false;
        ID3D11NvShadingRateResourceView_V1* srrv = nullptr;
    };

    // Mask kinds: one eye (left or right), or a side-by-side pair. kSoft +
    // an eye: the SSAO/X mask (the eye mask's rings with the effects'
    // rates, by default 1x2, 2x2, 4x4). kStepDown + kSoft: the perf rates (by default
    // 2x2, 4x4, 4x4, 4x4).
    enum Kind { kLeft = 0, kRight = 1, kPair = 2, kSoft = 4, kStepDown = 8 };
    Mask* maskFor(int w, int h, int kind);   // m_mutex held; creates/updates (render thread only)
    Mask* findMask(int w, int h, int kind);  // m_mutex held; lookup only
    void fill(Mask& m, int w, int h, int kind);
    void reportMask(const std::vector<uint8_t>& px, int tw, int th, int w, int kind, const char* mode);
    // DCS's geometry pass (five RG8 targets with a depth buffer), at the eye's
    // aspect ratio: its size is the size DCS renders the 3D scene at. With an
    // upscaler (DLSS) that is smaller than the eye.
    bool scenePass(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, int w, int h, int eyeW,
                   int eyeH) const;
    // SSAO passes (half the scene size): 0 = not one, else which.
    // One of SSLR's passes (half the scene size, RGBA8), given m_sslrNext.
    bool sslrPass(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, int w, int h, int sceneW,
                  int sceneH) const;
    enum Ssao { kNotSsao, kSsaoAo, kSsaoBlur };
    Ssao ssaoPass(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, int w, int h,
                  int sceneW, int sceneH) const;
    bool xPass(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, int w, int h, int eyeW,
               int eyeH, int sceneW, int sceneH) const;
    void beginSkip(ID3D11DeviceContext* ctx);  // m_mutex held
    void endSkip(ID3D11DeviceContext* ctx);    // m_mutex held
    void setScene(int w, int h);  // m_mutex held
    int eyeOf(ID3D11Texture2D* tex, const void* depthKey, const char** how);  // m_mutex held
    void setRates(ID3D11DeviceContext* ctx, bool on, ID3D11NvShadingRateResourceView_V1* srrv);
    void releaseMasks();
    // Per-pass GPU timing (vrs_trace=3), see vrs_timing.cpp. m_mutex held.
    void stampBind(ID3D11DeviceContext* ctx, const char* key, bool resumed = false);
    void collectTiming(ID3D11DeviceContext* imm, bool final);
    void logTiming(double seconds);
    void releaseTiming();
    // The lights' step (wantLights), see vrs_timing.cpp. m_mutex held.
    void lightsBegin(ID3D11DeviceContext* ctx, unsigned size);
    void lightsEnd(ID3D11DeviceContext* ctx);
    void lightsTick(ID3D11DeviceContext* imm, unsigned long long now);
    void releaseLights();
    // [effects] adaptive, see vrs_timing.cpp. m_mutex held.
    void loadTick();
    void loadSample(double pct);
    void releaseLoad();
    // Adaptive's pass timing (see vrs_timing.cpp).
    void fxWindow(int mode, unsigned long long now, unsigned long long delayMs);
    void fxBind(ID3D11DeviceContext* ctx, bool effect, bool ssao);
    void fxTick(ID3D11DeviceContext* imm, unsigned long long now);
    void fxFinish(unsigned long long now, bool cut);
    Microsoft::WRL::ComPtr<ID3D11Query> fxQuery();
    unsigned long long quietFor(unsigned long long from, double extra, double low, unsigned long long now) const;

    // The hooks are in d3d11.dll, so they see every D3D11 device in the process (a
    // runtime's or an overlay's own, too). VRS, the skipped passes and the timing
    // are only for contexts of the app's device: the masks and queries are that
    // device's. Its immediate context is told by its address, which costs nothing;
    // any other context is asked for its device.
    bool ownContext(ID3D11DeviceContext* ctx) const;
    std::atomic<ID3D11Device*> m_ownDevice{nullptr};            // compared, never used
    std::atomic<ID3D11DeviceContext*> m_ownImmediate{nullptr};  // lives as long as the device, which m_device holds

    std::mutex m_mutex;
    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    bool m_supported = false;
    bool m_nvapiReady = false;
    std::atomic<bool> m_ready{false};
    // Fast exit for the hook: VRS switched off and no context still has it on.
    std::atomic<bool> m_wanted{false};
    std::atomic<int> m_ctxOn{0};
    std::atomic<bool> m_arrayTargets{true};
    // [effects]: SSAO foveated / skipped. m_skipCtx: the context on which a
    // skipped pass is bound right now (its draws get a 1x1 viewport).
    std::atomic<bool> m_ssaoFoveate{false}, m_ssaoOff{false};
    std::atomic<ID3D11DeviceContext*> m_skipCtx{nullptr};
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_skipRtv;  // set to "no occlusion" when the pass ends
    D3D11_VIEWPORT m_appVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT m_appVpCount = 0;
    bool m_ssaoLogged = false;
    std::atomic<bool> m_xFoveate{false}, m_xOff{false};
    bool m_xLogged = false;
    std::atomic<bool> m_sslrOff{false};
    bool m_sslrNext = false;  // past the geometry passes' second half, before the lighting: where SSLR is drawn
    bool m_sslrLogged = false;
    // Where in an eye's frame DCS is, to name compute work by and to find SSLR's.
    enum Phase { kOther, kGeometry, kGeometry2, kAo, kAoBlur, kSslr1, kSslr2, kSslr3, kSslr4, kLighting };
    std::atomic<int> m_phase{kOther};
    ID3D11DeviceContext* m_sceneCtx = nullptr;  // the context the geometry was drawn on
    bool m_computeLogged = false;
    // Off with sslr_off, and whenever stepped down (Adaptive's both stages, perf_force).
    bool sslrSkipped() const {
        return m_sslrOff.load(std::memory_order_relaxed) || m_stepDown.load(std::memory_order_relaxed);
    }
    std::string m_bindKey;                      // vrs_trace=3: the last bind's pass type, which goes on after a Dispatch
    ID3D11DeviceContext* m_bindCtx = nullptr;
    float m_skipClear[4] = {1, 1, 1, 1};  // what a skipped pass's target is cleared to
    // [effects] adaptive: the GPU's utilization (the driver's "busy in the last
    // second", in percent), sampled every 250 ms from xrEndFrame.
    std::atomic<bool> m_stepDown{false};
    bool m_forced = false;  // stepped down by perf_force
    void* m_gpu = nullptr;  // NvPhysicalGpuHandle; null: not found (yet)
    bool m_gpuTried = false;
    bool m_loadOn = false;
    unsigned long long m_lastSample = 0;
    int m_loadSamples = 0;
    double m_loadMean = 0;  // running mean of the samples, percent
    // While stepped down: what full quality would cost is the current load plus
    // the saving: the SSAO, SSLR and water passes' GPU time at full rate minus at
    // coarse (timed, see m_fx*), in points of load. Without timing results, the
    // load before stepping down minus the load 1.5 s later (at most 12 points).
    // At least 3 points: the two are timed in different scenes.
    double m_meanAtDown = 0, m_saving = -1;  // percent; m_saving < 0: not measured yet
    unsigned long long m_downSince = 0;
    // Recent smoothed load samples (time, percent): "quiet" is judged on them
    // once the saving is known, from a second after the switch (the driver's
    // window), so measuring and waiting overlap.
    std::deque<std::pair<unsigned long long, double>> m_hist;
    // Stage 2 (adaptive_ssao_off): SSAO skipped. Watched from a second after
    // stage 1 starts (or stage 2 ends): the mean of the last 4 raw samples (a
    // second) still above high skips SSAO. Its saving is the SSAO passes' timed
    // coarse cost; back once load + that saving stays under low for
    // adaptive_quiet_sec.
    std::atomic<bool> m_adaptSkip{false};
    unsigned long long m_watchFrom = 0, m_skipSince = 0, m_lastUnskip = 0;
    double m_meanAtSkip = 0, m_skipSaving = -1;
    double m_raw[4] = {};
    int m_rawN = 0, m_rawPos = 0;
    // Pass timing for adaptive: for a second (a window) when the load first
    // nears adaptive_load_high and after each switch, timestamps go around the
    // SSAO and water passes on the immediate context (one before, one at the
    // next bind) plus a disjoint query per frame; results are read back frames
    // later without waiting. Mode 0 = full rate, 1 = coarse.
    struct FxStamp {
        Microsoft::WRL::ComPtr<ID3D11Query> b, e;
        bool ssao;
    };
    struct FxFrame {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint;
        std::vector<FxStamp> stamps;
        int age = 0, gen = 0;
    };
    FxFrame m_fxCur;
    std::deque<FxFrame> m_fxPending;
    std::vector<Microsoft::WRL::ComPtr<ID3D11Query>> m_fxFree, m_fxFreeDisjoint;
    Microsoft::WRL::ComPtr<ID3D11Query> m_fxOpen;  // an effect pass's start, waiting for the next bind
    bool m_fxOpenSsao = false;
    size_t m_fxQueries = 0;
    int m_fxGen = 0, m_fxMode = 0, m_fxFrames = 0, m_fxSubmitted = 0;
    unsigned long long m_fxFrom = 0, m_fxTo = 0;  // m_fxTo 0: no window
    double m_fxSsaoSum = 0, m_fxXSum = 0;
    bool m_fxHave[2] = {}, m_fxNew = false;
    double m_fxSsaoMs[2] = {}, m_fxXMs[2] = {}, m_fxFps[2] = {};
    unsigned long long m_fxAt[2] = {};
    struct LightTimer {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint, b, e;
        bool pending = false;
    };
    LightTimer m_lights[12];
    int m_lightNext = 0, m_lightRead = 0;
    std::atomic<ID3D11DeviceContext*> m_lightCtx{nullptr};  // the step being timed is on it
    std::atomic<bool> m_lightsOn{false};
    std::atomic<int> m_lightSizeMin{0}, m_lightSizeMax{0};
    std::vector<unsigned> m_lightSizes;  // seen and logged
    std::atomic<double> m_lightsMs{-1};
    double m_lightSum = 0;                                   // since m_lightFrom
    int m_lightTimed = 0, m_lightSteps = 0, m_lightFrames = 0;
    unsigned long long m_lightFrom = 0;
    // Per stats interval.
    double m_loadSum = 0, m_loadMax = 0;
    uint64_t m_loadCount = 0, m_loadDownCount = 0;
    unsigned long long m_loadWindowStart = 0;

    Config m_cfg;
    // The scene is smaller than the eye (DLSS): geometry at most 2x2, see fill().
    bool upscaled() const { return m_sceneW > 0 && m_sceneW < m_eyeW; }
    bool m_upscaled = false;  // upscaled() at the last prepare(); m_mutex held
    uint64_t m_version = 1;  // bumps when anything that shapes the mask changes
    std::atomic<int> m_eyeW{0}, m_eyeH{0};
    // The scene's render size (see scenePass): the largest one of the last
    // frame that had any. 0 = none seen: taken to be the eye size.
    std::atomic<int> m_sceneW{0}, m_sceneH{0};
    int m_seenW = 0, m_seenH = 0;  // this frame's largest so far
    float m_cx[2] = {0.5f, 0.5f}, m_cy[2] = {0.5f, 0.5f};
    float m_tan[2][4] = {};
    float m_ipd = 0.063f;
    bool m_haveGeometry = false;
    bool m_loggedBinocular = false;

    std::map<std::tuple<int, int, int>, Mask> m_masks;
    MaskGeometry maskGeometry() const;
    // Eye tracking (vrs_eye.cpp).
    void eyeFilled(Mask& m, const Config& cfg, int w, int h, int kind, std::vector<uint8_t>& px);
    void eyeRefresh();
    EyeVrs m_eye;
    std::unordered_map<ID3D11Texture2D*, int> m_imageEye;  // swapchain image -> eye
    // Eye-size targets seen this frame, in bind order (first = left eye): keyed
    // by depth buffer (+ slice) when the pass has one, else by colour texture.
    const void* m_frameKey[2][2] = {};
    int m_lastEye = 0;
    // Eye by drawing order: apps like DCS draw the whole left eye, write it into
    // the left swapchain image, then draw the right eye. Within a frame, passes
    // before the left swapchain image is bound are the left eye, after it the
    // right. Used only while the previous frame showed exactly that order
    // (left image bound, then right image); otherwise the depth-buffer guess.
    int m_phaseEye = 0;       // this frame: 0 until the left swapchain image was bound
    int m_phaseSeen = 0;      // this frame: 1 = left image bound, 2 = then right, -1 = unexpected order
    bool m_phaseOk = false;   // the previous frame's order checked out
    bool m_phaseLogged = false;
    // Frame trace (vrs_trace): frames left to trace, and per-frame counters.
    int m_traceLeft = 0;
    // vrs_cycle: pass types (by formats) that qualified for VRS, in the order
    // first seen; VRS goes only on the one whose number is m_cycleStep.
    std::atomic<bool> m_cycling{false};
    std::atomic<bool> m_skipping{false};  // vrs_skip is not empty
    std::atomic<int> m_cycleStep{0};
    std::vector<std::string> m_cycleKeys;
    std::vector<int> m_cycleCount, m_cycleLast;  // binds this frame / last frame, per type
    int m_cycleLogged = -1;
    float m_cycleSec = 2.0f;
    std::atomic<bool> m_tracing{false};
    int m_traceFrame = 0, m_bindIdx = 0, m_eyeBindIdx = 0;
    // Per-pass GPU timing (vrs_trace=3). A timestamp query goes into the app's
    // command stream at every render-target bind (on whatever context it binds
    // on); a pass's time is the gap to the next bind on the same context.
    struct Stamp {
        Microsoft::WRL::ComPtr<ID3D11Query> q;
        ID3D11DeviceContext* ctx;
        int key;
        bool resumed;  // the same pass, after a Dispatch
    };
    struct TimedFrame {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint, end;  // on the immediate context
        std::vector<Stamp> stamps;
        int age = 0;
    };
    struct PassType {
        std::string name;
        uint64_t binds = 0, frames = 0;
        double sum = 0, min = 1e30, max = 0;  // ms per frame, over frames it appears in
    };
    std::atomic<bool> m_timing{false};  // hook stamps binds
    bool m_timingWanted = false;        // vrs_trace == 3
    TimedFrame m_cur;
    std::deque<TimedFrame> m_timed;  // waiting for results
    std::vector<Microsoft::WRL::ComPtr<ID3D11Query>> m_freeStamps, m_freeDisjoint;
    size_t m_queries = 0;
    std::vector<PassType> m_types;
    std::unordered_map<std::string, int> m_typeIdx;
    std::unordered_map<ID3D11DeviceContext*, int> m_timedCtx;  // context -> kImmediate/kDeferred/kForeign
    enum { kImmediate, kDeferred, kForeign };
    uint64_t m_tFrames = 0, m_tDropped = 0, m_tUnclosed = 0, m_tSkipped = 0;
    double m_tSum = 0, m_tMin = 1e30, m_tMax = 0;
    unsigned long long m_tWindowStart = 0;
    std::unordered_map<ID3D11DeviceContext*, CtxState> m_ctx;
    std::atomic<uint64_t> m_passes{0};
    bool m_loggedError = false;
    int m_traced = 0;
};

}  // namespace bitxr
