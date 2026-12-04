// Offline test for oxring: loads oxring.dll, puts a fake OpenXR runtime
// underneath it (backed by a real D3D11 device), and drives one frame the way
// DCS would. Checks that the layer shrinks the recommended size, upscales into
// a full-size swapchain, rewrites the projection views, and leaves the app's
// D3D11 state alone. Writes before/after crops as BMP files for eyeballing.
//
// Usage: oxring_harness.exe <path-to-oxring.dll> <out-dir> [double-wide]

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

static int g_failures = 0;
#define CHECK(cond, ...)                         \
    do {                                         \
        if (!(cond)) {                           \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                 \
            printf("\n");                        \
            g_failures++;                        \
        }                                        \
    } while (0)

// ------------------------------------------------------------- fake runtime

constexpr uint32_t kRecW = 3072, kRecH = 3216;
ComPtr<ID3D11Device> g_device;
ComPtr<ID3D11DeviceContext> g_ctx;

struct FakeSwapchain {
    XrSwapchainCreateInfo info;
    std::vector<ComPtr<ID3D11Texture2D>> images;
    uint32_t next = 0;
};
std::vector<FakeSwapchain*> g_fakeSwapchains;
XrFrameEndInfo g_lastEnd{};
std::vector<XrCompositionLayerProjection> g_lastProj;
std::vector<XrCompositionLayerProjectionView> g_lastViews;

XrResult XRAPI_CALL rt_EnumerateViewConfigurationViews(XrInstance, XrSystemId, XrViewConfigurationType, uint32_t cap,
                                                       uint32_t* count, XrViewConfigurationView* views) {
    *count = 2;
    if (cap == 0) return XR_SUCCESS;
    for (int i = 0; i < 2; i++) {
        views[i] = {XR_TYPE_VIEW_CONFIGURATION_VIEW};
        views[i].recommendedImageRectWidth = kRecW;
        views[i].recommendedImageRectHeight = kRecH;
        views[i].maxImageRectWidth = 8192;
        views[i].maxImageRectHeight = 8192;
        views[i].recommendedSwapchainSampleCount = 1;
        views[i].maxSwapchainSampleCount = 1;
    }
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_CreateSession(XrInstance, const XrSessionCreateInfo*, XrSession* s) {
    *s = (XrSession)(uintptr_t)0x5E55;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_DestroySession(XrSession) { return XR_SUCCESS; }
XrResult XRAPI_CALL rt_DestroyInstance(XrInstance) { return XR_SUCCESS; }

XrResult XRAPI_CALL rt_CreateSwapchain(XrSession, const XrSwapchainCreateInfo* ci, XrSwapchain* out) {
    auto* sc = new FakeSwapchain{*ci};
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = ci->width;
    td.Height = ci->height;
    td.MipLevels = ci->mipCount;
    td.ArraySize = ci->arraySize;
    td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;  // like real runtimes: typeless backing
    td.SampleDesc.Count = 1;
    if (ci->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) td.BindFlags |= D3D11_BIND_RENDER_TARGET;
    if (ci->usageFlags & XR_SWAPCHAIN_USAGE_SAMPLED_BIT) td.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    for (int i = 0; i < 3; i++) {
        ComPtr<ID3D11Texture2D> t;
        if (FAILED(g_device->CreateTexture2D(&td, nullptr, &t))) return XR_ERROR_RUNTIME_FAILURE;
        sc->images.push_back(t);
    }
    g_fakeSwapchains.push_back(sc);
    *out = (XrSwapchain)sc;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_DestroySwapchain(XrSwapchain h) {
    auto* sc = (FakeSwapchain*)h;
    std::erase(g_fakeSwapchains, sc);
    delete sc;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_EnumerateSwapchainImages(XrSwapchain h, uint32_t cap, uint32_t* count,
                                                XrSwapchainImageBaseHeader* imgs) {
    auto* sc = (FakeSwapchain*)h;
    *count = (uint32_t)sc->images.size();
    if (cap == 0) return XR_SUCCESS;
    auto* d3d = reinterpret_cast<XrSwapchainImageD3D11KHR*>(imgs);
    for (uint32_t i = 0; i < *count && i < cap; i++) d3d[i].texture = sc->images[i].Get();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_AcquireSwapchainImage(XrSwapchain h, const XrSwapchainImageAcquireInfo*, uint32_t* idx) {
    auto* sc = (FakeSwapchain*)h;
    *idx = sc->next;
    sc->next = (sc->next + 1) % sc->images.size();
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rt_WaitSwapchainImage(XrSwapchain, const XrSwapchainImageWaitInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL rt_ReleaseSwapchainImage(XrSwapchain, const XrSwapchainImageReleaseInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL rt_EndFrame(XrSession, const XrFrameEndInfo* info) {
    g_lastEnd = *info;
    g_lastProj.clear();
    g_lastViews.clear();
    for (uint32_t i = 0; i < info->layerCount; i++) {
        if (info->layers[i]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        auto* p = (const XrCompositionLayerProjection*)info->layers[i];
        g_lastProj.push_back(*p);
        g_lastViews.assign(p->views, p->views + p->viewCount);
    }
    return XR_SUCCESS;
}

XrResult XRAPI_CALL rt_GetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
#define RT(f)                                                   \
    if (strcmp(name, "xr" #f) == 0) {                           \
        *fn = reinterpret_cast<PFN_xrVoidFunction>(rt_##f);     \
        return XR_SUCCESS;                                      \
    }
    RT(EnumerateViewConfigurationViews) RT(CreateSession) RT(DestroySession) RT(DestroyInstance)
    RT(CreateSwapchain) RT(DestroySwapchain) RT(EnumerateSwapchainImages) RT(AcquireSwapchainImage)
    RT(WaitSwapchainImage) RT(ReleaseSwapchainImage) RT(EndFrame) RT(GetInstanceProcAddr)
#undef RT
    *fn = nullptr;
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}
XrResult XRAPI_CALL rt_CreateApiLayerInstance(const XrInstanceCreateInfo*, const XrApiLayerCreateInfo*,
                                              XrInstance* inst) {
    *inst = (XrInstance)(uintptr_t)0x1257;
    return XR_SUCCESS;
}

// ------------------------------------------------------------- helpers

// Zone plate plus a few hard edges: shows aliasing, ringing and blur clearly.
uint8_t pattern(int x, int y, int w, int h, int eye) {
    double cx = x - w / 2.0, cy = y - h / 2.0;
    double r2 = (cx * cx + cy * cy) / (w * 2.5);
    double v = 0.5 + 0.5 * std::cos(r2);
    if (std::abs(cx) < w * 0.1 && std::abs(cy - h * 0.25) < h * 0.05) v = eye ? 0.0 : 1.0;  // a solid block
    if (((x / 16) + (y / 16)) % 2 == 0 && y > h * 0.75) v = 1.0 - v;                     // checker band
    return (uint8_t)std::lround(std::clamp(v, 0.0, 1.0) * 255);
}

void fill(ID3D11Texture2D* tex, UINT slice, int x0, int y0, int w, int h, int eye) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    std::vector<uint32_t> px((size_t)w * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t v = pattern(x, y, w, h, eye);
            px[(size_t)y * w + x] = 0xff000000u | (v << 16) | (v << 8) | v;
        }
    D3D11_BOX box{(UINT)x0, (UINT)y0, 0, (UINT)(x0 + w), (UINT)(y0 + h), 1};
    g_ctx->UpdateSubresource(tex, D3D11CalcSubresource(0, slice, d.MipLevels), &box, px.data(), w * 4, 0);
}

std::vector<uint32_t> readback(ID3D11Texture2D* tex, UINT slice, int& w, int& h) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    w = d.Width;
    h = d.Height;
    d.ArraySize = 1;
    d.MipLevels = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    g_device->CreateTexture2D(&d, nullptr, &staging);
    D3D11_TEXTURE2D_DESC src;
    tex->GetDesc(&src);
    g_ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex, D3D11CalcSubresource(0, slice, src.MipLevels),
                                 nullptr);
    D3D11_MAPPED_SUBRESOURCE m;
    std::vector<uint32_t> out((size_t)w * h);
    if (SUCCEEDED(g_ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        for (int y = 0; y < h; y++) memcpy(&out[(size_t)y * w], (uint8_t*)m.pData + (size_t)y * m.RowPitch, w * 4);
        g_ctx->Unmap(staging.Get(), 0);
    }
    return out;
}

void writeBmp(const std::string& path, const std::vector<uint32_t>& px, int stride, int x0, int y0, int w, int h) {
    int rowBytes = (w * 3 + 3) & ~3;
    BITMAPFILEHEADER fh = {};
    BITMAPINFOHEADER ih = {};
    fh.bfType = 0x4d42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + rowBytes * h;
    ih.biSize = sizeof(ih);
    ih.biWidth = w;
    ih.biHeight = -h;
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    std::vector<uint8_t> row(rowBytes);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t p = px[(size_t)(y0 + y) * stride + x0 + x];  // RGBA8 in memory: R lowest byte
            row[x * 3 + 0] = (p >> 16) & 0xff;
            row[x * 3 + 1] = (p >> 8) & 0xff;
            row[x * 3 + 2] = p & 0xff;
        }
        fwrite(row.data(), rowBytes, 1, f);
    }
    fclose(f);
}

// ------------------------------------------------------------- test

int main(int argc, char** argv) {
    if (argc < 3) {
        printf("usage: %s <oxring.dll> <out-dir> [double-wide]\n", argv[0]);
        return 2;
    }
    std::string outDir = argv[2];
    bool doubleWide = argc > 3 && strcmp(argv[3], "double-wide") == 0;
    printf("mode: %s\n", doubleWide ? "one double-wide swapchain" : "one swapchain per eye");

    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &g_device,
                                 nullptr, &g_ctx))) {
        printf("no D3D11 device\n");
        return 2;
    }

    HMODULE dll = LoadLibraryA(argv[1]);
    if (!dll) {
        printf("cannot load %s\n", argv[1]);
        return 2;
    }
    auto negotiate = (PFN_xrNegotiateLoaderApiLayerInterface)GetProcAddress(dll, "xrNegotiateLoaderApiLayerInterface");
    CHECK(negotiate, "negotiate export missing");
    if (!negotiate) return 1;

    XrNegotiateLoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION,
                             sizeof(XrNegotiateLoaderInfo), 1, 1, XR_MAKE_VERSION(1, 0, 0), XR_CURRENT_API_VERSION};
    XrNegotiateApiLayerRequest req{XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST, XR_API_LAYER_INFO_STRUCT_VERSION,
                                   sizeof(XrNegotiateApiLayerRequest)};
    CHECK(XR_SUCCEEDED(negotiate(&li, "XR_APILAYER_NIR_oxring", &req)), "negotiate failed");

    XrApiLayerNextInfo next{XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO, XR_API_LAYER_NEXT_INFO_STRUCT_VERSION,
                            sizeof(XrApiLayerNextInfo)};
    strcpy_s(next.layerName, "XR_APILAYER_NIR_oxring");
    next.nextGetInstanceProcAddr = rt_GetInstanceProcAddr;
    next.nextCreateApiLayerInstance = rt_CreateApiLayerInstance;
    XrApiLayerCreateInfo lci{XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO, XR_API_LAYER_CREATE_INFO_STRUCT_VERSION,
                             sizeof(XrApiLayerCreateInfo)};
    lci.nextInfo = &next;

    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ici.applicationInfo.applicationName, "DCS World");
    strcpy_s(ici.applicationInfo.engineName, "DCS");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    XrInstance instance;
    CHECK(XR_SUCCEEDED(req.createApiLayerInstance(&ici, &lci, &instance)), "create instance failed");

    auto gipa = req.getInstanceProcAddr;
#define GET(f)              \
    PFN_xr##f xr##f = nullptr; \
    gipa(instance, "xr" #f, (PFN_xrVoidFunction*)&xr##f);
    GET(EnumerateViewConfigurationViews) GET(CreateSession) GET(CreateSwapchain) GET(EnumerateSwapchainImages)
    GET(AcquireSwapchainImage) GET(WaitSwapchainImage) GET(ReleaseSwapchainImage) GET(EndFrame)
    GET(DestroySwapchain) GET(DestroySession) GET(DestroyInstance)
#undef GET
    CHECK(xrEndFrame != rt_EndFrame, "layer did not hook xrEndFrame (app not matched?)");

    // 1. Recommended size is reduced.
    XrViewConfigurationView vcv[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t n = 0;
    xrEnumerateViewConfigurationViews(instance, 1, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, vcv);
    uint32_t w = vcv[0].recommendedImageRectWidth, h = vcv[0].recommendedImageRectHeight;
    printf("app sees recommended %ux%u (runtime %ux%u)\n", w, h, kRecW, kRecH);
    CHECK(w == 2048 && h == 2144, "expected 2048x2144 at 0.6667, got %ux%u", w, h);
    // Simulate DCS pixel density: the app renders at PD x the told size.
    double pd = 1.0;
    if (const char* pe = getenv("OXRING_HARNESS_PD")) pd = atof(pe);
    bool relative = getenv("OXRING_HARNESS_RELATIVE") != nullptr;
    uint32_t sw = (uint32_t)std::lround(w * pd), sh = (uint32_t)std::lround(h * pd);
    uint32_t expW = relative ? (uint32_t)std::lround(kRecW * pd) : kRecW;
    uint32_t expH = relative ? (uint32_t)std::lround(kRecH * pd) : kRecH;
    // Within the default 2% tolerance the layer submits the app's image untouched.
    bool expectPass = std::abs(double(expW) / sw - 1.0) <= 0.02 && std::abs(double(expH) / sh - 1.0) <= 0.02;
    if (expectPass) expW = sw, expH = sh;
    printf("app renders %ux%u (pd %.2f), expecting output %ux%u%s\n", sw, sh, pd, expW, expH,
           expectPass ? " (passthrough)" : "");

    // 2. Session + swapchains, as DCS would create them.
    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR, nullptr, g_device.Get()};
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO, &binding};
    XrSession session;
    xrCreateSession(instance, &sci, &session);

    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    ci.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    ci.sampleCount = 1;
    ci.width = doubleWide ? 2 * sw : sw;
    ci.height = sh;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    int numSc = doubleWide ? 1 : 2;
    XrSwapchain sc[2] = {};
    std::vector<ID3D11Texture2D*> scImages[2];
    for (int i = 0; i < numSc; i++) {
        CHECK(XR_SUCCEEDED(xrCreateSwapchain(session, &ci, &sc[i])), "create swapchain");
        uint32_t cnt = 0;
        xrEnumerateSwapchainImages(sc[i], 0, &cnt, nullptr);
        std::vector<XrSwapchainImageD3D11KHR> imgs(cnt, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        xrEnumerateSwapchainImages(sc[i], cnt, &cnt, (XrSwapchainImageBaseHeader*)imgs.data());
        for (auto& im : imgs) scImages[i].push_back(im.texture);
    }

    // 3. Render a frame: two frames actually, so the image index moves past 0.
    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                              {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    D3D11_VIEWPORT appVp = {1, 2, 3, 4, 0, 1};
    // OXRING_HARNESS_FRAMES runs more frames (e.g. to exercise the stats log); images are
    // filled only until every swapchain image has content.
    int frames = 2;
    if (const char* fe = getenv("OXRING_HARNESS_FRAMES")) frames = std::max(2, atoi(fe));
    for (int frame = 0; frame < frames; frame++) {
        for (int eye = 0; eye < 2; eye++) {
            int s = doubleWide ? 0 : eye;
            if (eye == 0 || !doubleWide) {
                uint32_t idx;
                XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                xrAcquireSwapchainImage(sc[s], &ai, &idx);
                XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
                xrWaitSwapchainImage(sc[s], &wi);
                if (frame < 3) {
                    fill(scImages[s][idx], 0, 0, 0, sw, sh, doubleWide ? 0 : eye);
                    if (doubleWide) fill(scImages[s][idx], 0, sw, 0, sw, sh, 1);
                }
                XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                xrReleaseSwapchainImage(sc[s], &ri);
            }
            pv[eye].subImage.swapchain = sc[s];
            pv[eye].subImage.imageRect = {{doubleWide ? eye * (int)sw : 0, 0}, {(int)sw, (int)sh}};
            pv[eye].subImage.imageArrayIndex = 0;
        }
        XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        proj.viewCount = 2;
        proj.views = pv;
        const XrCompositionLayerBaseHeader* layers[] = {(const XrCompositionLayerBaseHeader*)&proj};
        XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
        fei.layerCount = 1;
        fei.layers = layers;
        g_ctx->RSSetViewports(1, &appVp);
        CHECK(XR_SUCCEEDED(xrEndFrame(session, &fei)), "xrEndFrame failed");
        if (frames > 2) Sleep(11);  // ~90 Hz pacing so stats windows hold a realistic frame count
    }

    // 4. App state untouched.
    UINT nvp = 1;
    D3D11_VIEWPORT vpAfter{};
    g_ctx->RSGetViewports(&nvp, &vpAfter);
    CHECK(nvp == 1 && memcmp(&vpAfter, &appVp, sizeof(appVp)) == 0, "app viewport was clobbered");

    // 5. Views were rewritten to a full-size swapchain.
    CHECK(g_lastViews.size() == 2, "runtime got %zu views", g_lastViews.size());
    for (int eye = 0; eye < 2 && eye < (int)g_lastViews.size(); eye++) {
        auto& v = g_lastViews[eye];
        printf("eye %d -> swapchain %p rect (%d,%d %dx%d)\n", eye, (void*)v.subImage.swapchain,
               v.subImage.imageRect.offset.x, v.subImage.imageRect.offset.y, v.subImage.imageRect.extent.width,
               v.subImage.imageRect.extent.height);
        if (expectPass)
            CHECK(v.subImage.swapchain == sc[0] || v.subImage.swapchain == sc[1], "eye %d not passed through", eye);
        else
            CHECK(v.subImage.swapchain != sc[0] && v.subImage.swapchain != sc[1], "eye %d still on app swapchain", eye);
        CHECK(std::abs(v.subImage.imageRect.extent.width - (int)expW) <= 2 &&
                  std::abs(v.subImage.imageRect.extent.height - (int)expH) <= 2,
              "eye %d output rect not ~%ux%u", eye, expW, expH);
    }

    // 6. Pixels: compare the upscaled image to the pattern evaluated at full resolution.
    for (int eye = 0; eye < 2 && eye < (int)g_lastViews.size(); eye++) {
        auto& v = g_lastViews[eye];
        auto* out = (FakeSwapchain*)v.subImage.swapchain;
        int ow, oh;
        // the most recently acquired image is the one before 'next'
        uint32_t last = (out->next + (uint32_t)out->images.size() - 1) % (uint32_t)out->images.size();
        auto px = readback(out->images[last].Get(), 0, ow, oh);
        int rx = v.subImage.imageRect.offset.x, rw = v.subImage.imageRect.extent.width,
            rh = v.subImage.imageRect.extent.height;

        // Mean absolute error vs the ideal pattern, over the smooth central region.
        double err = 0;
        int cnt = 0;
        for (int y = rh / 4; y < rh / 2; y += 7)
            for (int x = rw / 4; x < 3 * rw / 4; x += 7) {
                double sx = (x + 0.5) * sw / rw - 0.5, sy = (y + 0.5) * sh / rh - 0.5;
                int ideal = pattern((int)std::lround(sx), (int)std::lround(sy), sw, sh, eye);
                int got = px[(size_t)y * ow + rx + x] & 0xff;
                err += std::abs(ideal - got);
                cnt++;
            }
        err /= cnt;
        printf("eye %d: mean abs error vs pattern = %.2f / 255\n", eye, err);
        CHECK(err < 12.0, "eye %d output does not resemble input (err %.2f)", eye, err);

        // Crops for visual inspection: centre 512x512 of output, matching ~341x341 of input.
        writeBmp(outDir + "\\eye" + std::to_string(eye) + "_output_crop.bmp", px, ow, rx + rw / 2 - 256, rh / 2 - 256,
                 512, 512);
    }
    {
        int iw, ih;
        uint32_t last = (((FakeSwapchain*)sc[0])->next + 2) % 3;
        auto in = readback(((FakeSwapchain*)sc[0])->images[last].Get(), 0, iw, ih);
        writeBmp(outDir + "\\eye0_input_crop.bmp", in, iw, sw / 2 - 171, sh / 2 - 171, 342, 342);
    }

    for (int i = 0; i < numSc; i++) xrDestroySwapchain(sc[i]);
    xrDestroySession(session);
    xrDestroyInstance(instance);
    CHECK(g_fakeSwapchains.empty(), "%zu runtime swapchains leaked", g_fakeSwapchains.size());

    printf(g_failures ? "%d FAILURE(S)\n" : "ALL CHECKS PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
