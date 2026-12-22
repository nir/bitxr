#pragma once
#include <d3d11_1.h>
#include <wrl/client.h>

#include <map>
#include <tuple>

namespace bitxr {

using Microsoft::WRL::ComPtr;

struct Rect {
    int x, y, w, h;
};

// bitxr's own GPU work on the app's D3D11 device: the VRS debug overlay and
// the optional downsampling. The overlay runs inside begin()/end(), which swap in a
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
    // Draws 'number' as big 7-segment digits, yellow on a dark box, centred at (cx, cy) with digit height h.
    void digits(ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice, int cx, int cy, int h, int number);
    void overlay(ID3D11ShaderResourceView* mask, ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice,
                 const Rect& dstRect, float alpha, int border);  // border: 0 tint, 1 blue lines, 2 orange, 3 grey

    // Resamples srcRect of one slice of src (format srcFormat, the swapchain's
    // view format) to dstRect of dst with a separable Lanczos-2 whose kernel is
    // stretched by the ratio, so every source pixel counts (thin lines are
    // averaged, not skipped). Filters in linear light for sRGB formats.
    void downsample(ID3D11Texture2D* src, DXGI_FORMAT srcFormat, UINT srcSlice, const Rect& srcRect,
                    ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice, const Rect& dstRect);

    // [fov] smear: copies srcRect of src (DCS's picture) to (x0, y0) of dst, a black frame of
    // dstW x dstH, and draws the soft edges around it (smear_ps.hlsl). band: how wide they are
    // past the left, right, top and bottom edges, in pixels (0: none). 'eye' picks the textures.
    void smear(ID3D11Texture2D* src, DXGI_FORMAT fmt, const Rect& srcRect, ID3D11Texture2D* dst, int dstW, int dstH,
               int x0, int y0, const int band[4], int eye);

    // [fov] soft edges drawn onto a picture where it is: pic (its place in tex, texW x texH)
    // fades to black over band pixels inside its left, right, top and bottom edges.
    void fade(ID3D11Texture2D* tex, DXGI_FORMAT fmt, int texW, int texH, const Rect& pic, const int band[4]);

    // GPU time of the work between timerBegin() and timerEnd(), read a few frames later without
    // waiting: timerRead() returns the ms of the oldest finished measurement, or -1 if none is ready.
    // timerMark() inside it notes a point (smear: after the copy); 'mark' gets the ms up to it.
    void timerBegin();
    void timerMark();
    void timerEnd();
    double timerRead(double* mark = nullptr);

    ID3D11DeviceContext* context() const { return m_context.Get(); }
    ID3D11Device1* device() const { return m_device.Get(); }

    // Drop cached views for a texture that is about to be destroyed.
    void forget(ID3D11Texture2D* texture);

private:
    struct Params {
        float srcRect[4];
        float dstRect[4];
        float srcTexSize[2];
        float alpha;
        float border;  // 1 = only the borders where the rate changes, as blue lines; 2 = orange; 3 = grey
    };
    ID3D11RenderTargetView* rtvFor(ID3D11Texture2D* tex, DXGI_FORMAT fmt, UINT slice);
    void fade(ID3D11RenderTargetView* rtv, int dstW, int dstH, const Rect& pic, const int band[4]);
    void setParams(const Params& p);

    ComPtr<ID3D11Device1> m_device;
    ComPtr<ID3D11DeviceContext1> m_context;
    ComPtr<ID3DDeviceContextState> m_state;
    ComPtr<ID3DDeviceContextState> m_savedState;

    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11PixelShader> m_overlayPs;
    ComPtr<ID3D11PixelShader> m_downHPs, m_downVPs;
    // Downsampling scratch: a copy of the source rect (so the app's swapchain
    // needs no extra usage flags) and the horizontal pass's output.
    ComPtr<ID3D11Texture2D> m_copy, m_mid;
    ComPtr<ID3D11ShaderResourceView> m_copySrv, m_midSrv;
    ComPtr<ID3D11RenderTargetView> m_midRtv;
    D3D11_TEXTURE2D_DESC m_copyDesc = {};
    DXGI_FORMAT m_copyViewFmt = DXGI_FORMAT_UNKNOWN;
    int m_midW = 0, m_midH = 0;
    // smear: per eye and edge (top, bottom, left, right), the strip of DCS's picture along the
    // edge and the small soft copy made from it; the shaders, sampler, constants, scissor state.
    ComPtr<ID3D11Texture2D> m_strip[2][4], m_quarter[2][4], m_soft[2][4];
    ComPtr<ID3D11ShaderResourceView> m_stripSrv[2][4], m_quarterSrv[2][4], m_softSrv[2][4];
    ComPtr<ID3D11RenderTargetView> m_quarterRtv[2][4], m_softRtv[2][4];
    int m_stripW[2] = {}, m_stripH[2] = {}, m_stripDepth[2][4] = {};
    DXGI_FORMAT m_stripTexFmt[2] = {}, m_stripFmt[2] = {};
    ComPtr<ID3D11PixelShader> m_smearPs, m_smearSoftPs;
    ComPtr<ID3D11SamplerState> m_linear;
    ComPtr<ID3D11Buffer> m_smearParams;
    ComPtr<ID3D11RasterizerState> m_scissor;
    static constexpr int kTimers = 6;
    struct Timer {
        ComPtr<ID3D11Query> disjoint, start, mid, stop;
        bool marked = false;
        bool pending = false;
    } m_timers[kTimers];
    int m_timerNext = 0, m_timerRead = 0;
    bool m_timerOpen = false;
    ComPtr<ID3D11BlendState> m_blendAlpha, m_blendFade;
    ComPtr<ID3D11RasterizerState> m_raster;
    ComPtr<ID3D11Buffer> m_params;

    using ViewKey = std::tuple<ID3D11Texture2D*, DXGI_FORMAT, UINT>;
    std::map<ViewKey, ComPtr<ID3D11RenderTargetView>> m_rtvs;
};

}  // namespace bitxr
