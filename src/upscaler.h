#pragma once
#include <d3d11_1.h>
#include <wrl/client.h>

#include <map>
#include <tuple>

namespace oxring {

using Microsoft::WRL::ComPtr;

struct Rect {
    int x, y, w, h;
};

// Per-frame GPU milliseconds, accumulated between takeStats() calls.
struct GpuStats {
    struct Series {
        uint64_t n = 0;
        double sum = 0, min = 1e30, max = 0;
        void add(double v) {
            n++;
            sum += v;
            if (v < min) min = v;
            if (v > max) max = v;
        }
        double avg() const { return n ? sum / n : 0.0; }
        double lo() const { return n ? min : 0.0; }
    };
    Series upscale, sharpen, downscale, total;
    uint64_t skipped = 0;  // frames not timed because results were not back yet, or disjoint
};

// Runs the upscale (+ optional sharpen) passes on the app's D3D11 device.
// All work happens inside begin()/end(), which swap in a private device
// context state so the app's pipeline state is left exactly as it was.
class Upscaler {
public:
    bool init(ID3D11Device* device);
    void shutdown();

    void begin();
    void end();

    // src: one slice of an app swapchain image; dst: one slice of a runtime swapchain image.
    void upscale(ID3D11Texture2D* src, DXGI_FORMAT srcFormat, UINT srcSlice, const Rect& srcRect,
                 ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice, const Rect& dstRect,
                 float sharpness);

    // Separable Lanczos-2 with a footprint stretched by the ratio; for sources
    // larger than the destination. No sharpening.
    void downscale(ID3D11Texture2D* src, DXGI_FORMAT srcFormat, UINT srcSlice, const Rect& srcRect,
                   ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice, const Rect& dstRect);

    // Drop cached views for a texture that is about to be destroyed.
    void forget(ID3D11Texture2D* texture);

    // GPU timing. When enabled, each begin()/end() batch is bracketed with
    // timestamp queries; results are collected without stalling a few
    // frames later and accumulated until takeStats().
    void setTiming(bool enabled) { m_timing = enabled; }
    GpuStats takeStats();

private:
    static constexpr int kTimerSlots = 4;   // frames in flight before a slot is reused
    static constexpr int kMaxStamps = 17;   // start + 2 passes x up to 8 views
    enum StampKind : uint8_t { kStart, kUpscale, kSharpen, kDownscale };
    struct TimerSlot {
        ComPtr<ID3D11Query> disjoint;
        ComPtr<ID3D11Query> stamps[kMaxStamps];
        StampKind kinds[kMaxStamps] = {};
        int used = 0;
        bool pending = false;
    };
    bool collect(TimerSlot& slot);
    void stamp(StampKind kind);

    bool m_timing = false;
    bool m_timingThisFrame = false;
    TimerSlot m_slots[kTimerSlots];
    int m_slot = 0;
    GpuStats m_stats;

    struct Params {
        float srcRect[4];
        float dstRect[4];
        float srcTexSize[2];
        float sharpness;
        float pad;
    };

    ID3D11ShaderResourceView* srvFor(ID3D11Texture2D* tex, DXGI_FORMAT fmt, UINT slice);
    ID3D11RenderTargetView* rtvFor(ID3D11Texture2D* tex, DXGI_FORMAT fmt, UINT slice);
    bool ensureIntermediate(int w, int h);
    void setParams(const Params& p);

    ComPtr<ID3D11Device1> m_device;
    ComPtr<ID3D11DeviceContext1> m_context;
    ComPtr<ID3DDeviceContextState> m_state;
    ComPtr<ID3DDeviceContextState> m_savedState;

    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11PixelShader> m_upscalePs;
    ComPtr<ID3D11PixelShader> m_sharpenPs;
    ComPtr<ID3D11PixelShader> m_downHPs;
    ComPtr<ID3D11PixelShader> m_downVPs;
    ComPtr<ID3D11SamplerState> m_sampler;
    ComPtr<ID3D11RasterizerState> m_raster;
    ComPtr<ID3D11Buffer> m_params;

    ComPtr<ID3D11Texture2D> m_mid;
    ComPtr<ID3D11ShaderResourceView> m_midSrv;
    ComPtr<ID3D11RenderTargetView> m_midRtv;
    int m_midW = 0, m_midH = 0;

    using ViewKey = std::tuple<ID3D11Texture2D*, DXGI_FORMAT, UINT>;
    std::map<ViewKey, ComPtr<ID3D11ShaderResourceView>> m_srvs;
    std::map<ViewKey, ComPtr<ID3D11RenderTargetView>> m_rtvs;
};

}  // namespace oxring
