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

struct ID3D11NvShadingRateResourceView_V1;

namespace oxring {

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
    bool init(ID3D11Device* device);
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
    // The runtime's display period (xrWaitFrame), the GPU budget for [effects] adaptive.
    // xrWaitFrame returned: the frame's GPU timing starts at the next bind
    // (so the time the app spends waiting for the display isn't counted).
    void frameWaited(int64_t periodNs) {
        m_periodNs.store(periodNs, std::memory_order_relaxed);
        m_sawWait.store(true, std::memory_order_relaxed);
        if (m_loadOpen.exchange(false)) m_loadArmed.store(true);
    }
    // [effects] adaptive: foveated SSAO/X stepped down one rate right now.
    bool stepDown() const { return m_stepDown.load(std::memory_order_relaxed); }

    // Creates/refreshes the shading-rate images for the current eye size and
    // settings. Uses the immediate context, so call it on the render thread
    // (from xrEndFrame). The hook itself only looks masks up.
    void prepare();

    // Turn VRS off on a context (before oxring's own passes).
    void disableOn(ID3D11DeviceContext* ctx);
    // Forget what we bound on a context, so the next eye pass binds everything
    // again (needed after SwapDeviceContextState, which drops NVAPI's VRS state),
    // and hook any method variants the runtime switched the context to.
    void invalidate(ID3D11DeviceContext* ctx);
    // For the debug overlay: the mask (R8_UINT SRV, one texel per 16x16 tile)
    // the hook would bind for an image of w x h (one eye or a side-by-side
    // pair); null if that size isn't an eye image or masks aren't ready.
    // soft = the SSAO mask's rings at that size (full rate, 2x2, 4x4), for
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

    // Marks oxring's own D3D11 calls so the hook ignores them.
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

private:
    struct Mask {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        ID3D11NvShadingRateResourceView_V1* srrv = nullptr;
        uint64_t version = 0;
    };
    struct CtxState {
        bool on = false;
        ID3D11NvShadingRateResourceView_V1* srrv = nullptr;
    };

    // Mask kinds: one eye (left or right), or a side-by-side pair. kSoft +
    // an eye: the SSAO/X mask (full rate where the eye mask is, 2x2 out to
    // edge_deg, 4x4 beyond). kStepDown + kSoft: one rate coarser (2x2, 4x4, 4x4).
    enum Kind { kLeft = 0, kRight = 1, kPair = 2, kSoft = 4, kStepDown = 8 };
    Mask* maskFor(int w, int h, int kind);   // m_mutex held; creates/updates (render thread only)
    Mask* findMask(int w, int h, int kind);  // m_mutex held; lookup only
    void fill(Mask& m, int w, int h, int kind);
    void reportMask(const std::vector<uint8_t>& px, int tw, int th, int w, int kind, const char* mode);
    // SSAO passes (half eye size): 0 = not one, else which.
    enum Ssao { kNotSsao, kSsaoAo, kSsaoBlur };
    Ssao ssaoPass(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, int w, int h,
                  int eyeW, int eyeH) const;
    bool xPass(UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, int w, int h, int eyeW,
               int eyeH) const;
    void beginSkip(ID3D11DeviceContext* ctx);  // m_mutex held
    void endSkip(ID3D11DeviceContext* ctx);    // m_mutex held
    int eyeOf(ID3D11Texture2D* tex, const void* depthKey, const char** how);  // m_mutex held
    void setRates(ID3D11DeviceContext* ctx, bool on, ID3D11NvShadingRateResourceView_V1* srrv);
    void releaseMasks();
    // Per-pass GPU timing (vrs_trace=3), see vrs_timing.cpp. m_mutex held.
    void stampBind(ID3D11DeviceContext* ctx, const char* key);
    void collectTiming(ID3D11DeviceContext* imm, bool final);
    void logTiming(double seconds);
    void releaseTiming();
    // [effects] adaptive, see vrs_timing.cpp. m_mutex held.
    void loadFrame(ID3D11DeviceContext* imm);
    void loadResult(double ms, double budgetMs);
    bool isImmediate(ID3D11DeviceContext* ctx);  // the app device's immediate context
    void releaseLoad();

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
    float m_skipClear[4] = {1, 1, 1, 1};  // what a skipped pass's target is cleared to
    // [effects] adaptive. Each frame's GPU time: a timestamp at the app's first
    // render-target bind on the immediate context after xrEndFrame (m_loadArmed
    // until then) to one at the next xrEndFrame, inside a disjoint query.
    struct LoadFrame {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint, begin, end;
        bool begun = false;
        int age = 0;
        int64_t periodNs = 0;
    };
    std::atomic<bool> m_loadArmed{false};
    std::atomic<bool> m_loadOpen{false};  // opened at xrEndFrame, armed by the next xrWaitFrame
    std::atomic<bool> m_sawWait{false};   // the app's xrWaitFrame reaches the layer
    bool m_waitAfterEnd = true;           // false: the app waits before ending the last frame; arm at xrEndFrame
    int m_unwaited = 0;                   // frames in a row that saw no xrWaitFrame after xrEndFrame
    int m_loadSamples = 0;                // frames in the running mean
    bool m_loggedCtx = false;
    std::atomic<bool> m_stepDown{false};
    std::atomic<int64_t> m_periodNs{0};
    ID3D11DeviceContext* m_imm = nullptr;  // the device's immediate context (not a reference)
    bool m_loadOn = false;
    LoadFrame m_load;
    std::deque<LoadFrame> m_loadPending;
    std::vector<LoadFrame> m_loadFree;
    double m_loadMean = -1;  // running mean of the GPU frame time (ms); < 0: none yet
    // While stepped down: what quality mode would cost is the current mean plus
    // the saving measured when stepping down (mean before minus mean once
    // settled), so the step-down's own saving doesn't switch it back.
    double m_meanAtDown = 0, m_saving = -1;  // ms; m_saving < 0: not measured yet
    unsigned long long m_downSince = 0, m_lastUp = 0;
    unsigned long long m_quietMs = 1000;  // doubles (to 30 s) when it steps down again soon after stepping up
    unsigned long long m_quietSince = 0;  // 0: not quiet
    // Per stats interval: GPU time sum/count and frames stepped down.
    double m_loadSum = 0, m_loadMax = 0;
    uint64_t m_loadFrames = 0, m_loadDownFrames = 0, m_loadDropped = 0;
    unsigned long long m_loadWindowStart = 0;

    Config m_cfg;
    uint64_t m_version = 1;  // bumps when anything that shapes the mask changes
    std::atomic<int> m_eyeW{0}, m_eyeH{0};
    float m_cx[2] = {0.5f, 0.5f}, m_cy[2] = {0.5f, 0.5f};
    float m_tan[2][4] = {};
    float m_ipd = 0.063f;
    bool m_haveGeometry = false;
    bool m_loggedBinocular = false;

    std::map<std::tuple<int, int, int>, Mask> m_masks;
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

}  // namespace oxring
