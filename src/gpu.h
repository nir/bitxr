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

// oxring's own GPU work on the app's D3D11 device: the VRS debug overlay. The overlay runs inside begin()/end(), which swap in a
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

    ID3D11DeviceContext* context() const { return m_context.Get(); }

    // Drop cached views for a texture that is about to be destroyed.
    void forget(ID3D11Texture2D* texture);

private:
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
