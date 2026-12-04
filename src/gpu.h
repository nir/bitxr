#pragma once
#include <d3d11_1.h>
#include <wrl/client.h>

#include <cstdint>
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
    // GPU time from xrBeginFrame to xrEndFrame: the app's whole frame.
    Series frame;
    uint64_t skipped = 0;  // frames not timed because results were not back yet, or disjoint
};

// oxring's own GPU work on the app's D3D11 device: whole-frame timing and the
// VRS debug overlay. The overlay runs inside begin()/end(), which swap in a
// private device context state so the app's pipeline state is left exactly
// as it was.
class Gpu {
public:
    bool init(ID3D11Device* device);
    void shutdown();

    void begin();
    void end();

    // Alpha-blends a tint by VRS rate (from an R8_UINT mask with one texel per
    // 16x16 tile) over dstRect of one slice of dst, in place. alpha = tint
    // opacity for the 2x rates (4x rates get a little more).
    void overlay(ID3D11ShaderResourceView* mask, ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice,
                 const Rect& dstRect, float alpha);

    // Whole-frame GPU timing. Call from xrBeginFrame and from xrEndFrame; no-ops
    // while timing is off. Results are collected a few frames later without
    // stalling and accumulated until takeStats().
    void setTiming(bool enabled) { m_timing = enabled; }
    void markFrameStart();
    void markFrameEnd();
    GpuStats takeStats();

    ID3D11DeviceContext* context() const { return m_context.Get(); }

    // Drop cached views for a texture that is about to be destroyed.
    void forget(ID3D11Texture2D* texture);

private:
    static constexpr int kTimerSlots = 4;  // frames in flight before a slot is reused
    struct FrameSlot {
        ComPtr<ID3D11Query> disjoint, start, end;
        bool open = false, pending = false;
    };
    bool collectFrame(FrameSlot& slot);
    FrameSlot m_frameSlots[kTimerSlots];
    int m_frameSlot = 0;
    bool m_timing = false;
    GpuStats m_stats;

    struct Params {
        float srcRect[4];
        float dstRect[4];
        float srcTexSize[2];
        float alpha;
        float pad;
    };
    ID3D11RenderTargetView* rtvFor(ID3D11Texture2D* tex, DXGI_FORMAT fmt, UINT slice);
    void setParams(const Params& p);

    ComPtr<ID3D11Device1> m_device;
    ComPtr<ID3D11DeviceContext1> m_context;
    ComPtr<ID3DDeviceContextState> m_state;
    ComPtr<ID3DDeviceContextState> m_savedState;

    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11PixelShader> m_overlayPs;
    ComPtr<ID3D11BlendState> m_blendAlpha;
    ComPtr<ID3D11RasterizerState> m_raster;
    ComPtr<ID3D11Buffer> m_params;

    using ViewKey = std::tuple<ID3D11Texture2D*, DXGI_FORMAT, UINT>;
    std::map<ViewKey, ComPtr<ID3D11RenderTargetView>> m_rtvs;
};

}  // namespace oxring
