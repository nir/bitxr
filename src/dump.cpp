#include "dump.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstring>
#include <thread>
#include <vector>

#include "log.h"

namespace oxring {

using Microsoft::WRL::ComPtr;

namespace {

// 0 = RGBA byte order, 1 = BGRA, -1 = unsupported.
int byteOrder(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return 0;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return 1;
        default:
            return -1;
    }
}

void writePng(std::vector<uint8_t> bgra, int w, int h, std::wstring path) {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        ComPtr<IWICImagingFactory> factory;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (SUCCEEDED(hr)) hr = factory->CreateStream(&stream);
        if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
        if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
        if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
        if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
        if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
        if (SUCCEEDED(hr)) hr = frame->SetSize((UINT)w, (UINT)h);
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
        if (SUCCEEDED(hr) && fmt != GUID_WICPixelFormat32bppBGRA) hr = E_FAIL;
        if (SUCCEEDED(hr)) hr = frame->WritePixels((UINT)h, (UINT)w * 4, (UINT)bgra.size(), bgra.data());
        if (SUCCEEDED(hr)) hr = frame->Commit();
        if (SUCCEEDED(hr)) hr = encoder->Commit();
        if (SUCCEEDED(hr))
            logf("dump: wrote %ls (%dx%d)", path.c_str(), w, h);
        else
            logf("dump: writing %ls failed 0x%08x", path.c_str(), hr);
    }
    if (SUCCEEDED(co)) CoUninitialize();
}

}  // namespace

bool dumpPng(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, UINT slice, const Rect& r,
             const std::wstring& path) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    int order = byteOrder(d.Format);
    if (order < 0 || d.SampleDesc.Count != 1) {
        logf("dump: format %d x%u not supported; skipped %ls", d.Format, d.SampleDesc.Count, path.c_str());
        return false;
    }
    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width = r.w;
    sd.Height = r.h;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = d.Format;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) {
        logf("dump: staging texture failed; skipped %ls", path.c_str());
        return false;
    }
    D3D11_BOX box = {(UINT)r.x, (UINT)r.y, 0, (UINT)(r.x + r.w), (UINT)(r.y + r.h), 1};
    ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex, D3D11CalcSubresource(0, slice, d.MipLevels), &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {  // waits for the GPU
        logf("dump: readback failed; skipped %ls", path.c_str());
        return false;
    }
    std::vector<uint8_t> bgra((size_t)r.w * r.h * 4);
    for (int y = 0; y < r.h; y++) {
        const uint8_t* src = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
        uint8_t* dst = &bgra[(size_t)y * r.w * 4];
        for (int x = 0; x < r.w; x++) {
            dst[4 * x + 0] = order ? src[4 * x + 0] : src[4 * x + 2];
            dst[4 * x + 1] = src[4 * x + 1];
            dst[4 * x + 2] = order ? src[4 * x + 2] : src[4 * x + 0];
            dst[4 * x + 3] = 255;
        }
    }
    ctx->Unmap(staging.Get(), 0);
    std::thread(writePng, std::move(bgra), r.w, r.h, path).detach();
    return true;
}

void dumpMaskPng(const std::vector<uint8_t>& rates, int tw, int th, int scale, const std::wstring& path) {
    // BGRA, by rate: 1x1, 2x1, 1x2, 2x2, 4x2, 2x4, 4x4.
    static const uint8_t kColour[7][3] = {{60, 60, 60},  {255, 80, 40}, {60, 200, 60}, {40, 220, 240},
                                          {20, 140, 255}, {20, 140, 255}, {20, 140, 255}};
    int w = tw * scale, h = th * scale;
    std::vector<uint8_t> bgra((size_t)w * h * 4);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t r = rates[(size_t)(y / scale) * tw + x / scale];
            const uint8_t* c = kColour[r < 7 ? r : 6];
            uint8_t* p = &bgra[((size_t)y * w + x) * 4];
            bool edge = (x % scale == 0) || (y % scale == 0);  // faint tile grid
            p[0] = edge ? c[0] * 3 / 4 : c[0];
            p[1] = edge ? c[1] * 3 / 4 : c[1];
            p[2] = edge ? c[2] * 3 / 4 : c[2];
            p[3] = 255;
        }
    std::thread(writePng, std::move(bgra), w, h, path).detach();
}

}  // namespace oxring
