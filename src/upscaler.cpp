#include "upscaler.h"

#include <algorithm>

#include "fullscreen_vs.h"
#include "log.h"
#include "sharpen_ps.h"
#include "upscale_ps.h"
#include "downscale_h_ps.h"
#include "downscale_v_ps.h"

namespace oxring {

bool Upscaler::init(ID3D11Device* device) {
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&m_device)))) {
        logf("upscaler: ID3D11Device1 not available");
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
        logf("upscaler: CreateDeviceContextState failed 0x%08x", hr);
        return false;
    }

    hr = m_device->CreateVertexShader(g_fullscreen_vs, sizeof(g_fullscreen_vs), nullptr, &m_vs);
    if (SUCCEEDED(hr)) hr = m_device->CreatePixelShader(g_upscale_ps, sizeof(g_upscale_ps), nullptr, &m_upscalePs);
    if (SUCCEEDED(hr)) hr = m_device->CreatePixelShader(g_sharpen_ps, sizeof(g_sharpen_ps), nullptr, &m_sharpenPs);
    if (SUCCEEDED(hr)) hr = m_device->CreatePixelShader(g_downscale_h_ps, sizeof(g_downscale_h_ps), nullptr, &m_downHPs);
    if (SUCCEEDED(hr)) hr = m_device->CreatePixelShader(g_downscale_v_ps, sizeof(g_downscale_v_ps), nullptr, &m_downVPs);
    if (FAILED(hr)) {
        logf("upscaler: shader creation failed 0x%08x", hr);
        return false;
    }

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    hr = m_device->CreateSamplerState(&sd, &m_sampler);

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
    if (FAILED(hr)) {
        logf("upscaler: state object creation failed 0x%08x", hr);
        return false;
    }

    D3D11_QUERY_DESC qd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    D3D11_QUERY_DESC qt = {D3D11_QUERY_TIMESTAMP, 0};
    for (auto& slot : m_slots) {
        if (SUCCEEDED(hr)) hr = m_device->CreateQuery(&qd, &slot.disjoint);
        for (auto& q : slot.stamps)
            if (SUCCEEDED(hr)) hr = m_device->CreateQuery(&qt, &q);
    }
    if (FAILED(hr)) {
        logf("upscaler: timestamp queries unavailable (0x%08x); stats disabled", hr);
        for (auto& slot : m_slots) slot = TimerSlot{};
    }

    logf("upscaler: ready (feature level 0x%x)", level);
    return true;
}

void Upscaler::stamp(StampKind kind) {
    if (!m_timingThisFrame) return;
    TimerSlot& slot = m_slots[m_slot];
    if (slot.used >= kMaxStamps) return;
    m_context->End(slot.stamps[slot.used].Get());
    slot.kinds[slot.used] = kind;
    slot.used++;
}

bool Upscaler::collect(TimerSlot& slot) {
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    if (m_context->GetData(slot.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return false;
    UINT64 t[kMaxStamps];
    for (int i = 0; i < slot.used; i++)
        if (m_context->GetData(slot.stamps[i].Get(), &t[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            return false;
    slot.pending = false;
    if (dj.Disjoint || !dj.Frequency || slot.used < 2) {
        m_stats.skipped++;
        return true;
    }
    double toMs = 1000.0 / double(dj.Frequency);
    double up = 0, sh = 0, dn = 0;
    bool anyUp = false, anySharpen = false, anyDown = false;
    for (int i = 1; i < slot.used; i++) {
        double dt = double(t[i] - t[i - 1]) * toMs;
        switch (slot.kinds[i]) {
            case kSharpen: sh += dt; anySharpen = true; break;
            case kDownscale: dn += dt; anyDown = true; break;
            default: up += dt; anyUp = true; break;
        }
    }
    if (anyUp) m_stats.upscale.add(up);
    if (anySharpen) m_stats.sharpen.add(sh);
    if (anyDown) m_stats.downscale.add(dn);
    m_stats.total.add(double(t[slot.used - 1] - t[0]) * toMs);
    return true;
}

GpuStats Upscaler::takeStats() {
    GpuStats s = m_stats;
    m_stats = GpuStats{};
    return s;
}

void Upscaler::shutdown() {
    m_srvs.clear();
    m_rtvs.clear();
    for (auto& slot : m_slots) slot = TimerSlot{};
    m_mid.Reset();
    m_midSrv.Reset();
    m_midRtv.Reset();
    m_state.Reset();
    m_savedState.Reset();
    m_context.Reset();
    m_device.Reset();
}

void Upscaler::begin() {
    m_context->SwapDeviceContextState(m_state.Get(), &m_savedState);

    m_context->IASetInputLayout(nullptr);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_context->VSSetShader(m_vs.Get(), nullptr, 0);
    m_context->RSSetState(m_raster.Get());
    m_context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    m_context->OMSetDepthStencilState(nullptr, 0);
    ID3D11SamplerState* samplers[] = {m_sampler.Get()};
    m_context->PSSetSamplers(0, 1, samplers);
    ID3D11Buffer* cbs[] = {m_params.Get()};
    m_context->PSSetConstantBuffers(0, 1, cbs);

    m_timingThisFrame = false;
    TimerSlot& slot = m_slots[m_slot];
    if (m_timing && slot.disjoint) {
        if (slot.pending && !collect(slot)) {
            m_stats.skipped++;  // GPU is more than kTimerSlots frames behind; don't wait
        } else {
            m_context->Begin(slot.disjoint.Get());
            slot.used = 0;
            m_timingThisFrame = true;
            stamp(kStart);
        }
    }
}

void Upscaler::end() {
    if (m_timingThisFrame) {
        m_context->End(m_slots[m_slot].disjoint.Get());
        m_slots[m_slot].pending = true;
        m_slot = (m_slot + 1) % kTimerSlots;
        m_timingThisFrame = false;
        // Make sure the queries actually reach the GPU; otherwise, if nothing
        // else flushes, results never come back and every frame is skipped.
        // Only done while stats are on.
        m_context->Flush();
    }
    ID3D11ShaderResourceView* nullSrv[] = {nullptr};
    m_context->PSSetShaderResources(0, 1, nullSrv);
    m_context->OMSetRenderTargets(0, nullptr, nullptr);
    m_context->SwapDeviceContextState(m_savedState.Get(), nullptr);
    m_savedState.Reset();
}

void Upscaler::setParams(const Params& p) {
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (SUCCEEDED(m_context->Map(m_params.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        memcpy(mapped.pData, &p, sizeof(p));
        m_context->Unmap(m_params.Get(), 0);
    }
}

ID3D11ShaderResourceView* Upscaler::srvFor(ID3D11Texture2D* tex, DXGI_FORMAT fmt, UINT slice) {
    auto key = ViewKey{tex, fmt, slice};
    auto it = m_srvs.find(key);
    if (it != m_srvs.end()) return it->second.Get();

    D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
    d.Format = fmt;
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    d.Texture2DArray.MostDetailedMip = 0;
    d.Texture2DArray.MipLevels = 1;
    d.Texture2DArray.FirstArraySlice = slice;
    d.Texture2DArray.ArraySize = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    HRESULT hr = m_device->CreateShaderResourceView(tex, &d, &srv);
    if (FAILED(hr)) {
        logf("upscaler: CreateShaderResourceView(format %d, slice %u) failed 0x%08x", fmt, slice, hr);
        return nullptr;
    }
    m_srvs[key] = srv;
    return srv.Get();
}

ID3D11RenderTargetView* Upscaler::rtvFor(ID3D11Texture2D* tex, DXGI_FORMAT fmt, UINT slice) {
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
        logf("upscaler: CreateRenderTargetView(format %d, slice %u) failed 0x%08x", fmt, slice, hr);
        return nullptr;
    }
    m_rtvs[key] = rtv;
    return rtv.Get();
}

bool Upscaler::ensureIntermediate(int w, int h) {
    if (m_mid && w <= m_midW && h <= m_midH) return true;
    m_midW = std::max(w, m_midW);
    m_midH = std::max(h, m_midH);
    m_mid.Reset();
    m_midSrv.Reset();
    m_midRtv.Reset();

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = m_midW;
    td.Height = m_midH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = m_device->CreateTexture2D(&td, nullptr, &m_mid);
    if (SUCCEEDED(hr)) hr = m_device->CreateShaderResourceView(m_mid.Get(), nullptr, &m_midSrv);
    if (SUCCEEDED(hr)) hr = m_device->CreateRenderTargetView(m_mid.Get(), nullptr, &m_midRtv);
    if (FAILED(hr)) {
        logf("upscaler: intermediate %dx%d failed 0x%08x", m_midW, m_midH, hr);
        m_mid.Reset();
        m_midW = m_midH = 0;
        return false;
    }
    logf("upscaler: intermediate texture %dx%d", m_midW, m_midH);
    return true;
}

void Upscaler::upscale(ID3D11Texture2D* src, DXGI_FORMAT srcFormat, UINT srcSlice, const Rect& srcRect,
                       ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice, const Rect& dstRect,
                       float sharpness) {
    ID3D11ShaderResourceView* srcSrv = srvFor(src, srcFormat, srcSlice);
    ID3D11RenderTargetView* dstRtv = rtvFor(dst, dstFormat, dstSlice);
    if (!srcSrv || !dstRtv) return;

    D3D11_TEXTURE2D_DESC srcDesc;
    src->GetDesc(&srcDesc);

    bool sharpen = sharpness > 0.0f && ensureIntermediate(dstRect.w, dstRect.h);

    Params p = {};
    p.srcRect[0] = (float)srcRect.x;
    p.srcRect[1] = (float)srcRect.y;
    p.srcRect[2] = (float)srcRect.w;
    p.srcRect[3] = (float)srcRect.h;
    p.srcTexSize[0] = (float)srcDesc.Width;
    p.srcTexSize[1] = (float)srcDesc.Height;
    p.sharpness = sharpness;

    // Pass 1: upscale, either into the intermediate (at origin) or straight into dst.
    p.dstRect[0] = sharpen ? 0.0f : (float)dstRect.x;
    p.dstRect[1] = sharpen ? 0.0f : (float)dstRect.y;
    p.dstRect[2] = (float)dstRect.w;
    p.dstRect[3] = (float)dstRect.h;
    setParams(p);

    D3D11_VIEWPORT vp = {p.dstRect[0], p.dstRect[1], p.dstRect[2], p.dstRect[3], 0.0f, 1.0f};
    ID3D11RenderTargetView* rt1 = sharpen ? m_midRtv.Get() : dstRtv;
    ID3D11ShaderResourceView* nullSrv[] = {nullptr};
    m_context->PSSetShaderResources(0, 1, nullSrv);
    m_context->OMSetRenderTargets(1, &rt1, nullptr);
    m_context->RSSetViewports(1, &vp);
    m_context->PSSetShader(m_upscalePs.Get(), nullptr, 0);
    m_context->PSSetShaderResources(0, 1, &srcSrv);
    m_context->Draw(3, 0);
    stamp(kUpscale);

    if (!sharpen) return;

    // Pass 2: sharpen from the intermediate into dst.
    p.dstRect[0] = (float)dstRect.x;
    p.dstRect[1] = (float)dstRect.y;
    setParams(p);
    vp.TopLeftX = p.dstRect[0];
    vp.TopLeftY = p.dstRect[1];
    m_context->PSSetShaderResources(0, 1, nullSrv);
    m_context->OMSetRenderTargets(1, &dstRtv, nullptr);
    m_context->RSSetViewports(1, &vp);
    m_context->PSSetShader(m_sharpenPs.Get(), nullptr, 0);
    ID3D11ShaderResourceView* midSrv = m_midSrv.Get();
    m_context->PSSetShaderResources(0, 1, &midSrv);
    m_context->Draw(3, 0);
    stamp(kSharpen);
}

void Upscaler::downscale(ID3D11Texture2D* src, DXGI_FORMAT srcFormat, UINT srcSlice, const Rect& srcRect,
                         ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice, const Rect& dstRect) {
    ID3D11ShaderResourceView* srcSrv = srvFor(src, srcFormat, srcSlice);
    ID3D11RenderTargetView* dstRtv = rtvFor(dst, dstFormat, dstSlice);
    if (!srcSrv || !dstRtv) return;
    // Intermediate holds the horizontally resampled image: output width x source height.
    if (!ensureIntermediate(dstRect.w, srcRect.h)) return;

    D3D11_TEXTURE2D_DESC srcDesc;
    src->GetDesc(&srcDesc);
    ID3D11ShaderResourceView* nullSrv[] = {nullptr};

    // Pass 1: horizontal, app image -> intermediate.
    Params p = {};
    p.srcRect[0] = (float)srcRect.x;
    p.srcRect[1] = (float)srcRect.y;
    p.srcRect[2] = (float)srcRect.w;
    p.srcRect[3] = (float)srcRect.h;
    p.dstRect[2] = (float)dstRect.w;
    p.dstRect[3] = (float)srcRect.h;
    p.srcTexSize[0] = (float)srcDesc.Width;
    p.srcTexSize[1] = (float)srcDesc.Height;
    setParams(p);
    D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)dstRect.w, (float)srcRect.h, 0.0f, 1.0f};
    ID3D11RenderTargetView* mid = m_midRtv.Get();
    m_context->PSSetShaderResources(0, 1, nullSrv);
    m_context->OMSetRenderTargets(1, &mid, nullptr);
    m_context->RSSetViewports(1, &vp);
    m_context->PSSetShader(m_downHPs.Get(), nullptr, 0);
    m_context->PSSetShaderResources(0, 1, &srcSrv);
    m_context->Draw(3, 0);

    // Pass 2: vertical, intermediate -> runtime swapchain.
    p.srcRect[0] = 0.0f;
    p.srcRect[1] = 0.0f;
    p.srcRect[2] = (float)dstRect.w;
    p.srcRect[3] = (float)srcRect.h;
    p.dstRect[0] = (float)dstRect.x;
    p.dstRect[1] = (float)dstRect.y;
    p.dstRect[2] = (float)dstRect.w;
    p.dstRect[3] = (float)dstRect.h;
    setParams(p);
    vp = {(float)dstRect.x, (float)dstRect.y, (float)dstRect.w, (float)dstRect.h, 0.0f, 1.0f};
    m_context->PSSetShaderResources(0, 1, nullSrv);
    m_context->OMSetRenderTargets(1, &dstRtv, nullptr);
    m_context->RSSetViewports(1, &vp);
    m_context->PSSetShader(m_downVPs.Get(), nullptr, 0);
    ID3D11ShaderResourceView* midSrv = m_midSrv.Get();
    m_context->PSSetShaderResources(0, 1, &midSrv);
    m_context->Draw(3, 0);
    stamp(kDownscale);
}

void Upscaler::forget(ID3D11Texture2D* texture) {
    std::erase_if(m_srvs, [&](const auto& kv) { return std::get<0>(kv.first) == texture; });
    std::erase_if(m_rtvs, [&](const auto& kv) { return std::get<0>(kv.first) == texture; });
}

}  // namespace oxring
