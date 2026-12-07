#include "gpu.h"

#include <algorithm>
#include <cstring>

#include "fullscreen_vs.h"
#include "log.h"
#include "overlay_ps.h"
#include "downscale_h_ps.h"
#include "downscale_v_ps.h"

namespace oxring {

bool Gpu::init(ID3D11Device* device) {
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&m_device)))) {
        logf("gpu: ID3D11Device1 not available");
        return false;
    }
    ComPtr<ID3D11DeviceContext1> ctx;
    m_device->GetImmediateContext1(&ctx);
    m_context = ctx;

    D3D_FEATURE_LEVEL level = m_device->GetFeatureLevel();
    UINT stateFlags = (m_device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
                          ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED
                          : 0;
    HRESULT hr = m_device->CreateDeviceContextState(stateFlags, &level, 1, D3D11_SDK_VERSION,
                                                    __uuidof(ID3D11Device1), nullptr, &m_state);
    if (FAILED(hr)) {
        logf("gpu: CreateDeviceContextState failed 0x%08x", hr);
        return false;
    }

    hr = m_device->CreateVertexShader(g_fullscreen_vs, sizeof(g_fullscreen_vs), nullptr, &m_vs);
    if (SUCCEEDED(hr)) hr = m_device->CreatePixelShader(g_overlay_ps, sizeof(g_overlay_ps), nullptr, &m_overlayPs);
    if (SUCCEEDED(hr))
        hr = m_device->CreatePixelShader(g_downscale_h_ps, sizeof(g_downscale_h_ps), nullptr, &m_downHPs);
    if (SUCCEEDED(hr))
        hr = m_device->CreatePixelShader(g_downscale_v_ps, sizeof(g_downscale_v_ps), nullptr, &m_downVPs);

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (SUCCEEDED(hr)) hr = m_device->CreateRasterizerState(&rd, &m_raster);

    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(Params);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (SUCCEEDED(hr)) hr = m_device->CreateBuffer(&bd, nullptr, &m_params);

    D3D11_BLEND_DESC bl = {};
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (SUCCEEDED(hr)) hr = m_device->CreateBlendState(&bl, &m_blendAlpha);
    if (FAILED(hr)) {
        logf("gpu: shader/state creation failed 0x%08x", hr);
        return false;
    }

    return true;
}

void Gpu::shutdown() {
    m_rtvs.clear();
    m_copy.Reset();
    m_copySrv.Reset();
    m_mid.Reset();
    m_midSrv.Reset();
    m_midRtv.Reset();
    m_midW = m_midH = 0;
    m_state.Reset();
    m_savedState.Reset();
    m_context.Reset();
    m_device.Reset();
}

void Gpu::begin() {
    m_context->SwapDeviceContextState(m_state.Get(), &m_savedState);
    m_context->IASetInputLayout(nullptr);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_context->VSSetShader(m_vs.Get(), nullptr, 0);
    m_context->RSSetState(m_raster.Get());
    m_context->OMSetDepthStencilState(nullptr, 0);
    ID3D11Buffer* cbs[] = {m_params.Get()};
    m_context->PSSetConstantBuffers(0, 1, cbs);
}

void Gpu::end() {
    ID3D11ShaderResourceView* nullSrv[] = {nullptr};
    m_context->PSSetShaderResources(0, 1, nullSrv);
    m_context->OMSetRenderTargets(0, nullptr, nullptr);
    m_context->SwapDeviceContextState(m_savedState.Get(), nullptr);
    m_savedState.Reset();
}

void Gpu::digits(ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice, int cx, int cy, int h, int number) {
    ID3D11RenderTargetView* rtv = rtvFor(dst, dstFormat, dstSlice);
    if (!rtv || number < 0) return;
    char text[12];
    snprintf(text, sizeof(text), "%d", number);
    int count = (int)strlen(text);
    int w = h / 2, t = std::max(2, h / 8), gap = h / 4;
    int total = count * w + (count - 1) * gap;
    int x0 = cx - total / 2, y0 = cy - h / 2;
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const float yellow[4] = {1.0f, 0.9f, 0.0f, 1.0f};
    D3D11_RECT box = {x0 - t * 2, y0 - t * 2, x0 + total + t * 2, y0 + h + t * 2};
    m_context->ClearView(rtv, black, &box, 1);
    // Segments a..g: top, top right, bottom right, bottom, bottom left, top left, middle.
    static const uint8_t kSeg[10] = {0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f};
    for (int i = 0; i < count; i++) {
        int x = x0 + i * (w + gap), m = y0 + h / 2;
        D3D11_RECT seg[7] = {
            {x, y0, x + w, y0 + t},                  // a
            {x + w - t, y0, x + w, m},               // b
            {x + w - t, m, x + w, y0 + h},           // c
            {x, y0 + h - t, x + w, y0 + h},          // d
            {x, m, x + t, y0 + h},                   // e
            {x, y0, x + t, m},                       // f
            {x, m - t / 2, x + w, m + t - t / 2},    // g
        };
        D3D11_RECT on[7];
        int n = 0;
        for (int s = 0; s < 7; s++)
            if (kSeg[text[i] - '0'] & (1 << s)) on[n++] = seg[s];
        m_context->ClearView(rtv, yellow, on, n);
    }
}

void Gpu::overlay(ID3D11ShaderResourceView* mask, ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice,
                  const Rect& dstRect, float alpha, bool borderOnly) {
    ID3D11RenderTargetView* rtv = rtvFor(dst, dstFormat, dstSlice);
    if (!mask || !rtv) return;
    Params p = {};
    // The mask covers the view rect 1:1 (srcRect.zw / dstRect.zw = 1).
    p.srcRect[2] = p.dstRect[2] = (float)dstRect.w;
    p.srcRect[3] = p.dstRect[3] = (float)dstRect.h;
    p.dstRect[0] = (float)dstRect.x;
    p.dstRect[1] = (float)dstRect.y;
    p.alpha = alpha;
    p.border = borderOnly ? 1.0f : 0.0f;
    setParams(p);
    D3D11_VIEWPORT vp = {p.dstRect[0], p.dstRect[1], p.dstRect[2], p.dstRect[3], 0.0f, 1.0f};
    m_context->OMSetRenderTargets(1, &rtv, nullptr);
    m_context->OMSetBlendState(m_blendAlpha.Get(), nullptr, 0xffffffff);
    m_context->RSSetViewports(1, &vp);
    m_context->PSSetShader(m_overlayPs.Get(), nullptr, 0);
    m_context->PSSetShaderResources(0, 1, &mask);
    m_context->Draw(3, 0);
    m_context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
}

void Gpu::downsample(ID3D11Texture2D* src, DXGI_FORMAT srcFormat, UINT srcSlice, const Rect& srcRect,
                     ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice, const Rect& dstRect) {
    ID3D11RenderTargetView* dstRtv = rtvFor(dst, dstFormat, dstSlice);
    if (!dstRtv || srcRect.w <= 0 || srcRect.h <= 0 || dstRect.w <= 0 || dstRect.h <= 0) return;

    // 1. Copy the source rect into a private texture we can sample.
    D3D11_TEXTURE2D_DESC sd;
    src->GetDesc(&sd);
    if (!m_copy || m_copyDesc.Width != (UINT)srcRect.w || m_copyDesc.Height != (UINT)srcRect.h ||
        m_copyDesc.Format != sd.Format || m_copyViewFmt != srcFormat) {
        m_copy.Reset();
        m_copySrv.Reset();
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = srcRect.w;
        td.Height = srcRect.h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = sd.Format;  // same (possibly typeless) format, so CopySubresourceRegion works
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
        vd.Format = srcFormat;
        vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipLevels = 1;
        HRESULT hr = m_device->CreateTexture2D(&td, nullptr, &m_copy);
        if (SUCCEEDED(hr)) hr = m_device->CreateShaderResourceView(m_copy.Get(), &vd, &m_copySrv);
        if (FAILED(hr)) {
            logf("downsample: source copy %dx%d (format %d) failed 0x%08x", srcRect.w, srcRect.h, srcFormat, hr);
            m_copy.Reset();
            m_copySrv.Reset();
            return;
        }
        m_copyDesc = td;
        m_copyViewFmt = srcFormat;
    }
    D3D11_BOX box = {(UINT)srcRect.x, (UINT)srcRect.y, 0, (UINT)(srcRect.x + srcRect.w), (UINT)(srcRect.y + srcRect.h), 1};
    m_context->CopySubresourceRegion(m_copy.Get(), 0, 0, 0, 0, src, D3D11CalcSubresource(0, srcSlice, sd.MipLevels),
                                     &box);

    // 2. Intermediate for the horizontal pass: output width x source height.
    if (!m_mid || m_midW < dstRect.w || m_midH < srcRect.h) {
        m_mid.Reset();
        m_midSrv.Reset();
        m_midRtv.Reset();
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = std::max(dstRect.w, m_midW);
        td.Height = std::max(srcRect.h, m_midH);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = m_device->CreateTexture2D(&td, nullptr, &m_mid);
        if (SUCCEEDED(hr)) hr = m_device->CreateShaderResourceView(m_mid.Get(), nullptr, &m_midSrv);
        if (SUCCEEDED(hr)) hr = m_device->CreateRenderTargetView(m_mid.Get(), nullptr, &m_midRtv);
        if (FAILED(hr)) {
            logf("downsample: intermediate %ux%u failed 0x%08x", td.Width, td.Height, hr);
            m_mid.Reset();
            m_midW = m_midH = 0;
            return;
        }
        m_midW = (int)td.Width;
        m_midH = (int)td.Height;
    }

    ID3D11ShaderResourceView* nullSrv[] = {nullptr};
    // 3. Horizontal: copy (srcW x srcH) -> mid (dstW x srcH).
    Params p = {};
    p.srcRect[2] = (float)srcRect.w;
    p.srcRect[3] = (float)srcRect.h;
    p.dstRect[2] = (float)dstRect.w;
    p.dstRect[3] = (float)srcRect.h;
    setParams(p);
    D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)dstRect.w, (float)srcRect.h, 0.0f, 1.0f};
    ID3D11RenderTargetView* mid = m_midRtv.Get();
    m_context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    m_context->OMSetRenderTargets(1, &mid, nullptr);
    m_context->RSSetViewports(1, &vp);
    m_context->PSSetShader(m_downHPs.Get(), nullptr, 0);
    ID3D11ShaderResourceView* copy = m_copySrv.Get();
    m_context->PSSetShaderResources(0, 1, &copy);
    m_context->Draw(3, 0);

    // 4. Vertical: mid (dstW x srcH) -> dst rect.
    p.srcRect[2] = (float)dstRect.w;
    p.srcRect[3] = (float)srcRect.h;
    p.dstRect[0] = (float)dstRect.x;
    p.dstRect[1] = (float)dstRect.y;
    p.dstRect[2] = (float)dstRect.w;
    p.dstRect[3] = (float)dstRect.h;
    setParams(p);
    vp = {p.dstRect[0], p.dstRect[1], p.dstRect[2], p.dstRect[3], 0.0f, 1.0f};
    m_context->PSSetShaderResources(0, 1, nullSrv);
    m_context->OMSetRenderTargets(1, &dstRtv, nullptr);
    m_context->RSSetViewports(1, &vp);
    m_context->PSSetShader(m_downVPs.Get(), nullptr, 0);
    ID3D11ShaderResourceView* midSrv = m_midSrv.Get();
    m_context->PSSetShaderResources(0, 1, &midSrv);
    m_context->Draw(3, 0);
    m_context->PSSetShaderResources(0, 1, nullSrv);
}

void Gpu::setParams(const Params& p) {
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (SUCCEEDED(m_context->Map(m_params.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        memcpy(mapped.pData, &p, sizeof(p));
        m_context->Unmap(m_params.Get(), 0);
    }
}

ID3D11RenderTargetView* Gpu::rtvFor(ID3D11Texture2D* tex, DXGI_FORMAT fmt, UINT slice) {
    auto key = ViewKey{tex, fmt, slice};
    auto it = m_rtvs.find(key);
    if (it != m_rtvs.end()) return it->second.Get();

    D3D11_RENDER_TARGET_VIEW_DESC d = {};
    d.Format = fmt;
    d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
    d.Texture2DArray.MipSlice = 0;
    d.Texture2DArray.FirstArraySlice = slice;
    d.Texture2DArray.ArraySize = 1;
    ComPtr<ID3D11RenderTargetView> rtv;
    HRESULT hr = m_device->CreateRenderTargetView(tex, &d, &rtv);
    if (FAILED(hr)) {
        logf("gpu: CreateRenderTargetView(format %d, slice %u) failed 0x%08x", fmt, slice, hr);
        return nullptr;
    }
    m_rtvs[key] = rtv;
    return rtv.Get();
}

void Gpu::forget(ID3D11Texture2D* texture) {
    std::erase_if(m_rtvs, [&](const auto& kv) { return std::get<0>(kv.first) == texture; });
}

}  // namespace oxring
