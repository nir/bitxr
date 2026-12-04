#pragma once
#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>

#include "config.h"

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
    // Tells the hook which eye a swapchain image shows, so an app that renders
    // straight into per-eye swapchain images gets the right eye's mask.
    void setImageEye(ID3D11Texture2D* image, int eye);
    void forgetImage(ID3D11Texture2D* image);
    // Start of a frame: resets the per-frame eye guess for other render targets
    // (first distinct eye-size texture bound in a frame = left, second = right).
    void beginFrame();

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
    ID3D11ShaderResourceView* maskSrvForImage(ID3D11Texture2D* image, int w, int h);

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

    // Mask kinds: one eye (left or right), or a side-by-side pair.
    enum Kind { kLeft = 0, kRight = 1, kPair = 2 };
    Mask* maskFor(int w, int h, int kind);   // m_mutex held; creates/updates (render thread only)
    Mask* findMask(int w, int h, int kind);  // m_mutex held; lookup only
    void fill(Mask& m, int w, int h, int kind);
    int eyeOf(ID3D11Texture2D* tex, const char** how);  // m_mutex held
    void setRates(ID3D11DeviceContext* ctx, bool on, ID3D11NvShadingRateResourceView_V1* srrv);
    void releaseMasks();

    std::mutex m_mutex;
    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    bool m_supported = false;
    bool m_nvapiReady = false;
    std::atomic<bool> m_ready{false};
    // Fast exit for the hook: VRS switched off and no context still has it on.
    std::atomic<bool> m_wanted{false};
    std::atomic<int> m_ctxOn{0};

    Config m_cfg;
    uint64_t m_version = 1;  // bumps when anything that shapes the mask changes
    std::atomic<int> m_eyeW{0}, m_eyeH{0};
    float m_cx[2] = {0.5f, 0.5f}, m_cy[2] = {0.5f, 0.5f};

    std::map<std::tuple<int, int, int>, Mask> m_masks;
    std::unordered_map<ID3D11Texture2D*, int> m_imageEye;  // swapchain image -> eye
    ID3D11Texture2D* m_frameTex[2] = {};                    // eye-size targets seen this frame, in order
    int m_lastEye = 0;
    // Frame trace (vrs_trace): frames left to trace, and per-frame counters.
    int m_traceLeft = 0;
    std::atomic<bool> m_tracing{false};
    int m_traceFrame = 0, m_bindIdx = 0, m_eyeBindIdx = 0;
    std::unordered_map<ID3D11DeviceContext*, CtxState> m_ctx;
    std::atomic<uint64_t> m_passes{0};
    bool m_loggedError = false;
    int m_traced = 0;
};

}  // namespace oxring
