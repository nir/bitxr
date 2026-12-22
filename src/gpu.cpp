#include "gpu.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "fullscreen_vs.h"
#include "log.h"
#include "overlay_ps.h"
#include "downscale_h_ps.h"
#include "downscale_v_ps.h"
#include "smear_soft_ps.h"
#include "smear_ps.h"

namespace bitxr {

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
    if (SUCCEEDED(hr)) hr = m_device->CreatePixelShader(g_smear_ps, sizeof(g_smear_ps), nullptr, &m_smearPs);
    if (SUCCEEDED(hr))
        hr = m_device->CreatePixelShader(g_smear_soft_ps, sizeof(g_smear_soft_ps), nullptr, &m_smearSoftPs);
    if (SUCCEEDED(hr)) {
        D3D11_RASTERIZER_DESC sr = rd;
        sr.ScissorEnable = TRUE;
        hr = m_device->CreateRasterizerState(&sr, &m_scissor);
    }
    if (SUCCEEDED(hr)) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        hr = m_device->CreateSamplerState(&sd, &m_linear);
    }
    if (SUCCEEDED(hr)) {
        D3D11_BUFFER_DESC sb = {};
        sb.ByteWidth = 64;
        sb.Usage = D3D11_USAGE_DYNAMIC;
        sb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        sb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        hr = m_device->CreateBuffer(&sb, nullptr, &m_smearParams);
    }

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
                  const Rect& dstRect, float alpha, int border) {
    ID3D11RenderTargetView* rtv = rtvFor(dst, dstFormat, dstSlice);
    if (!mask || !rtv) return;
    Params p = {};
    // The mask covers the view rect 1:1 (srcRect.zw / dstRect.zw = 1).
    p.srcRect[2] = p.dstRect[2] = (float)dstRect.w;
    p.srcRect[3] = p.dstRect[3] = (float)dstRect.h;
    p.dstRect[0] = (float)dstRect.x;
    p.dstRect[1] = (float)dstRect.y;
    p.alpha = alpha;
    p.border = (float)border;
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

void Gpu::smear(ID3D11Texture2D* src, DXGI_FORMAT fmt, const Rect& r, ID3D11Texture2D* dst, int dstW, int dstH,
                int x0, int y0, const int band[4], int eye) {
    if (eye < 0 || eye > 1 || r.w <= 0 || r.h <= 0) return;
    ID3D11RenderTargetView* rtv = rtvFor(dst, fmt, 0);
    if (!rtv) return;
    const float black[4] = {0, 0, 0, 1};
    m_context->ClearRenderTargetView(rtv, black);
    const D3D11_BOX box = {(UINT)r.x, (UINT)r.y, 0, (UINT)(r.x + r.w), (UINT)(r.y + r.h), 1};
    m_context->CopySubresourceRegion(dst, 0, x0, y0, 0, src, 0, &box);
    timerMark();  // the clear and the copy alone, for the log
    if (band[0] <= 0 && band[1] <= 0 && band[2] <= 0 && band[3] <= 0) return;  // no soft edges

    // Each strip goes as far into the picture as its band is wide, in steps of 32 pixels, so
    // that the textures stay while the offsets slide the view. Order: top, bottom, left, right.
    int depth[4];
    for (int i = 0; i < 4; i++) {
        const int b = band[i < 2 ? 2 + i : i - 2];
        depth[i] = std::clamp((b + 31) / 32 * 32, 1, i < 2 ? r.h : r.w);
    }
    auto width = [&](int i) { return i < 2 ? r.w : depth[i]; };
    auto height = [&](int i) { return i < 2 ? depth[i] : r.h; };
    D3D11_TEXTURE2D_DESC sd;
    src->GetDesc(&sd);
    if (!m_strip[eye][0] || m_stripW[eye] != r.w || m_stripH[eye] != r.h || m_stripTexFmt[eye] != sd.Format ||
        m_stripFmt[eye] != fmt || memcmp(m_stripDepth[eye], depth, sizeof(depth)) != 0) {
        HRESULT hr = S_OK;
        for (int i = 0; i < 4; i++) {
            m_strip[eye][i].Reset(), m_stripSrv[eye][i].Reset();
            m_quarter[eye][i].Reset(), m_quarterSrv[eye][i].Reset(), m_quarterRtv[eye][i].Reset();
            m_soft[eye][i].Reset(), m_softSrv[eye][i].Reset(), m_softRtv[eye][i].Reset();
            D3D11_TEXTURE2D_DESC d = {};
            d.Width = width(i);
            d.Height = height(i);
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = sd.Format;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SHADER_RESOURCE_VIEW_DESC v = {};
            v.Format = fmt;
            v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            v.Texture2D.MipLevels = 1;
            if (SUCCEEDED(hr)) hr = m_device->CreateTexture2D(&d, nullptr, &m_strip[eye][i]);
            if (SUCCEEDED(hr)) hr = m_device->CreateShaderResourceView(m_strip[eye][i].Get(), &v, &m_stripSrv[eye][i]);
            d.Width = std::max(1, width(i) / 4), d.Height = std::max(1, height(i) / 4), d.Format = fmt;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            if (SUCCEEDED(hr)) hr = m_device->CreateTexture2D(&d, nullptr, &m_quarter[eye][i]);
            if (SUCCEEDED(hr)) hr = m_device->CreateShaderResourceView(m_quarter[eye][i].Get(), &v, &m_quarterSrv[eye][i]);
            if (SUCCEEDED(hr)) hr = m_device->CreateRenderTargetView(m_quarter[eye][i].Get(), nullptr, &m_quarterRtv[eye][i]);
            d.Width = std::max(1, width(i) / 16), d.Height = std::max(1, height(i) / 16);
            if (SUCCEEDED(hr)) hr = m_device->CreateTexture2D(&d, nullptr, &m_soft[eye][i]);
            if (SUCCEEDED(hr)) hr = m_device->CreateShaderResourceView(m_soft[eye][i].Get(), &v, &m_softSrv[eye][i]);
            if (SUCCEEDED(hr)) hr = m_device->CreateRenderTargetView(m_soft[eye][i].Get(), nullptr, &m_softRtv[eye][i]);
        }
        if (FAILED(hr)) {
            logf("smear: the soft edges' textures failed 0x%08x", hr);
            for (int i = 0; i < 4; i++) m_strip[eye][i].Reset();
            return;
        }
        m_stripW[eye] = r.w, m_stripH[eye] = r.h;
        m_stripTexFmt[eye] = sd.Format, m_stripFmt[eye] = fmt;
        memcpy(m_stripDepth[eye], depth, sizeof(depth));
        logf("smear: %s eye's picture %dx%d goes at %d,%d of a %dx%d frame; soft edges %d/%d/%d/%d px",
             eye ? "right" : "left", r.w, r.h, x0, y0, dstW, dstH, band[0], band[1], band[2], band[3]);
    }
    const UINT L = r.x, T = r.y, R = r.x + r.w, B = r.y + r.h;
    const UINT dt = depth[0], db = depth[1], dl = depth[2], dr = depth[3];
    const D3D11_BOX boxes[4] = {{L, T, 0, R, T + dt, 1}, {L, B - db, 0, R, B, 1}, {L, T, 0, L + dl, B, 1}, {R - dr, T, 0, R, B, 1}};
    auto constants = [&](const float (&c)[12]) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(m_context->Map(m_smearParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
        memcpy(m.pData, c, sizeof(c));
        m_context->Unmap(m_smearParams.Get(), 0);
        return true;
    };
    ID3D11Buffer* cbs[] = {m_smearParams.Get()};
    m_context->PSSetConstantBuffers(1, 1, cbs);
    ID3D11SamplerState* ss[] = {m_linear.Get()};
    m_context->PSSetSamplers(0, 1, ss);
    m_context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    // The soft copies.
    m_context->RSSetState(m_raster.Get());
    m_context->PSSetShader(m_smearSoftPs.Get(), nullptr, 0);
    for (int i = 0; i < 4; i++) {
        m_context->CopySubresourceRegion(m_strip[eye][i].Get(), 0, 0, 0, 0, src, 0, &boxes[i]);
        // To a quarter (each texel its own 4 x 4 pixels), then to a sixteenth, overlapping.
        auto shrink = [&](int by, float area, float taps, ID3D11ShaderResourceView* from, ID3D11RenderTargetView* to) {
            const float w = (float)std::max(1, width(i) / by), h = (float)std::max(1, height(i) / by);
            const float c[12] = {w, h, area, taps};
            if (!constants(c)) return false;
            const D3D11_VIEWPORT part = {0, 0, w, h, 0, 1};
            m_context->RSSetViewports(1, &part);
            ID3D11ShaderResourceView* none = nullptr;
            m_context->PSSetShaderResources(0, 1, &none);
            m_context->OMSetRenderTargets(1, &to, nullptr);
            m_context->PSSetShaderResources(0, 1, &from);
            m_context->Draw(3, 0);
            return true;
        };
        if (!shrink(4, 1, 2, m_stripSrv[eye][i].Get(), m_quarterRtv[eye][i].Get())) return;
        if (!shrink(16, 2, 4, m_quarterSrv[eye][i].Get(), m_softRtv[eye][i].Get())) return;
    }
    // The bands around the picture.
    const float c[12] = {(float)x0, (float)y0, (float)(x0 + r.w), (float)(y0 + r.h),
                         (float)band[0], (float)band[1], (float)band[2], (float)band[3],
                         (float)depth[2], (float)depth[3], (float)depth[0], (float)depth[1]};
    if (!constants(c)) return;
    m_context->OMSetRenderTargets(1, &rtv, nullptr);
    const D3D11_VIEWPORT vp = {0, 0, (float)dstW, (float)dstH, 0, 1};
    m_context->RSSetViewports(1, &vp);
    m_context->RSSetState(m_scissor.Get());
    m_context->PSSetShader(m_smearPs.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srvs[4];
    for (int i = 0; i < 4; i++) srvs[i] = m_softSrv[eye][i].Get();
    m_context->PSSetShaderResources(0, 4, srvs);
    const int ix1 = x0 + r.w, iy1 = y0 + r.h;
    const int ox0 = std::max(x0 - band[0], 0), oy0 = std::max(y0 - band[2], 0);
    const int ox1 = std::min(ix1 + band[1], dstW), oy1 = std::min(iy1 + band[3], dstH);
    const D3D11_RECT sides[4] = {{ox0, oy0, ox1, y0}, {ox0, iy1, ox1, oy1}, {ox0, y0, x0, iy1}, {ix1, y0, ox1, iy1}};
    for (auto& s : sides) {
        if (s.right <= s.left || s.bottom <= s.top) continue;
        m_context->RSSetScissorRects(1, &s);
        m_context->Draw(3, 0);
    }
    ID3D11ShaderResourceView* none[4] = {};
    m_context->PSSetShaderResources(0, 4, none);
    m_context->OMSetRenderTargets(0, nullptr, nullptr);
    m_context->RSSetState(m_raster.Get());
}

void Gpu::timerBegin() {
    Timer& t = m_timers[m_timerNext];
    if (t.pending) return;  // all in flight: skip this frame
    if (!t.disjoint) {
        D3D11_QUERY_DESC d = {D3D11_QUERY_TIMESTAMP_DISJOINT};
        D3D11_QUERY_DESC ts = {D3D11_QUERY_TIMESTAMP};
        if (FAILED(m_device->CreateQuery(&d, &t.disjoint)) || FAILED(m_device->CreateQuery(&ts, &t.start)) ||
            FAILED(m_device->CreateQuery(&ts, &t.mid)) || FAILED(m_device->CreateQuery(&ts, &t.stop)))
            return;
    }
    m_context->Begin(t.disjoint.Get());
    m_context->End(t.start.Get());
    t.marked = false;
    m_timerOpen = true;
}

void Gpu::timerMark() {
    if (!m_timerOpen) return;
    Timer& t = m_timers[m_timerNext];
    m_context->End(t.mid.Get());
    t.marked = true;
}

void Gpu::timerEnd() {
    if (!m_timerOpen) return;
    Timer& t = m_timers[m_timerNext];
    m_context->End(t.stop.Get());
    m_context->End(t.disjoint.Get());
    t.pending = true;
    m_timerOpen = false;
    m_timerNext = (m_timerNext + 1) % kTimers;
}

double Gpu::timerRead(double* mark) {
    if (mark) *mark = -1;
    Timer& t = m_timers[m_timerRead];
    if (!t.pending) return -1;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    UINT64 a, b, m = 0;
    const UINT f = D3D11_ASYNC_GETDATA_DONOTFLUSH;
    if (m_context->GetData(t.disjoint.Get(), &dj, sizeof(dj), f) != S_OK ||
        m_context->GetData(t.start.Get(), &a, sizeof(a), f) != S_OK ||
        m_context->GetData(t.stop.Get(), &b, sizeof(b), f) != S_OK ||
        (t.marked && m_context->GetData(t.mid.Get(), &m, sizeof(m), f) != S_OK))
        return -1;
    t.pending = false;
    m_timerRead = (m_timerRead + 1) % kTimers;
    if (dj.Disjoint || !dj.Frequency || b < a) return -1;
    if (mark && t.marked && m >= a && m <= b) *mark = double(m - a) * 1000.0 / double(dj.Frequency);
    return double(b - a) * 1000.0 / double(dj.Frequency);
}

void Gpu::forget(ID3D11Texture2D* texture) {
    std::erase_if(m_rtvs, [&](const auto& kv) { return std::get<0>(kv.first) == texture; });
}

}  // namespace bitxr
