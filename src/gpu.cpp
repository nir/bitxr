#include "gpu.h"

#include <cstring>

#include "fullscreen_vs.h"
#include "log.h"
#include "overlay_ps.h"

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

    D3D11_QUERY_DESC qd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    D3D11_QUERY_DESC qt = {D3D11_QUERY_TIMESTAMP, 0};
    for (auto& fs : m_frameSlots) {
        if (SUCCEEDED(hr)) hr = m_device->CreateQuery(&qd, &fs.disjoint);
        if (SUCCEEDED(hr)) hr = m_device->CreateQuery(&qt, &fs.start);
        if (SUCCEEDED(hr)) hr = m_device->CreateQuery(&qt, &fs.end);
    }
    if (FAILED(hr)) {
        for (auto& fs : m_frameSlots) fs = FrameSlot{};
        logf("gpu: timestamp queries unavailable (0x%08x); GPU times off", hr);
    }
    return true;
}

void Gpu::shutdown() {
    m_rtvs.clear();
    for (auto& fs : m_frameSlots) fs = FrameSlot{};
    m_state.Reset();
    m_savedState.Reset();
    m_context.Reset();
    m_device.Reset();
}

bool Gpu::collectFrame(FrameSlot& slot) {
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    UINT64 t0, t1;
    const UINT f = D3D11_ASYNC_GETDATA_DONOTFLUSH;
    if (m_context->GetData(slot.disjoint.Get(), &dj, sizeof(dj), f) != S_OK) return false;
    if (m_context->GetData(slot.start.Get(), &t0, sizeof(t0), f) != S_OK) return false;
    if (m_context->GetData(slot.end.Get(), &t1, sizeof(t1), f) != S_OK) return false;
    slot.pending = false;
    if (!dj.Disjoint && dj.Frequency && t1 >= t0)
        m_stats.frame.add(double(t1 - t0) * 1000.0 / double(dj.Frequency));
    else
        m_stats.skipped++;
    return true;
}

void Gpu::markFrameStart() {
    if (!m_timing || !m_context) return;
    FrameSlot& fs = m_frameSlots[m_frameSlot];
    if (!fs.disjoint || fs.open) return;
    if (fs.pending && !collectFrame(fs)) {  // GPU more than kTimerSlots frames behind; don't wait
        m_stats.skipped++;
        return;
    }
    m_context->Begin(fs.disjoint.Get());
    m_context->End(fs.start.Get());
    fs.open = true;
}

void Gpu::markFrameEnd() {
    if (!m_context) return;
    FrameSlot& fs = m_frameSlots[m_frameSlot];
    if (!fs.open) return;
    m_context->End(fs.end.Get());
    m_context->End(fs.disjoint.Get());
    fs.open = false;
    fs.pending = true;
    m_frameSlot = (m_frameSlot + 1) % kTimerSlots;
    // Make sure the queries reach the GPU, or results never come back. Only
    // while stats are on.
    m_context->Flush();
}

GpuStats Gpu::takeStats() {
    GpuStats s = m_stats;
    m_stats = GpuStats{};
    return s;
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

void Gpu::overlay(ID3D11ShaderResourceView* mask, ID3D11Texture2D* dst, DXGI_FORMAT dstFormat, UINT dstSlice,
                  const Rect& dstRect, float alpha) {
    ID3D11RenderTargetView* rtv = rtvFor(dst, dstFormat, dstSlice);
    if (!mask || !rtv) return;
    Params p = {};
    // The mask covers the view rect 1:1 (srcRect.zw / dstRect.zw = 1).
    p.srcRect[2] = p.dstRect[2] = (float)dstRect.w;
    p.srcRect[3] = p.dstRect[3] = (float)dstRect.h;
    p.dstRect[0] = (float)dstRect.x;
    p.dstRect[1] = (float)dstRect.y;
    p.alpha = alpha;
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
