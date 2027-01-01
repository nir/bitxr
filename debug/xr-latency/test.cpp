// Top layer > a stand-in for the layer under test > bottom layer > a fake runtime, without any headset.
// The app has two threads, like DCS. The stand-in passes calls through, or answers at once like a turbo mode.
#include <windows.h>
#include <unknwn.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>
#include "perf_stats.h"
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <string>
#include <thread>

int64_t qpc() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
double perMs() { LARGE_INTEGER t; QueryPerformanceFrequency(&t); return double(t.QuadPart) / 1000; }
const double kPeriod = 1000.0 / 72, kLatency = 40;  // ms: answer to display
int64_t g_t0;

// ---- fake runtime: answers on a 72 Hz tick, display time 40 ms after it, on a clock of its own
int64_t toXr(int64_t q) { return int64_t(double(q - g_t0) / perMs() * 1e6) + 5000000000000; }
XrResult XRAPI_CALL rtWait(XrSession, const XrFrameWaitInfo*, XrFrameState* st) {
    const double now = double(qpc() - g_t0) / perMs();
    const double tick = (std::floor(now / kPeriod) + 1) * kPeriod;
    const int64_t until = g_t0 + int64_t(tick * perMs());
    while (qpc() < until) if (double(until - qpc()) / perMs() > 2) Sleep(1); else YieldProcessor();
    st->predictedDisplayTime = toXr(until + int64_t(kLatency * perMs()));
    st->predictedDisplayPeriod = int64_t(kPeriod * 1e6);
    st->shouldRender = XR_TRUE;
    return XR_SUCCESS;
}
// Like Virtual Desktop's runtime: the address of its LibOVR's function in a variable.
int32_t (*g_perfStats)(void*, bitxr::PerfStats*) = nullptr;
XrResult XRAPI_CALL rtBegin(XrSession, const XrFrameBeginInfo*) {
    bitxr::PerfStats s;
    if (g_perfStats) g_perfStats(nullptr, &s);
    return XR_SUCCESS;
}
int g_ends = 0, g_boards = 0;
double g_endMs = 0, g_endMax = 0;
XrCompositionLayerQuad g_lastQuad;
ID3D11Device* g_device;
ID3D11DeviceContext* g_ctx;
ID3D11Texture2D* g_tex[3];
uint32_t g_img = 0;
// "counter": the app's own swapchain, both eyes side by side. Every frame's box goes to argv[2], raw.
constexpr UINT kEyeW = 3000, kEyeH = 3000, kBoxW = 240, kBoxH = 180, kBoxX = (kEyeW - kBoxW) / 2, kBoxY = 2110;
ID3D11Texture2D *g_eyes[3], *g_read;
uint32_t g_eyeImg = 0;
FILE* g_boxes = nullptr;
void saveBoxes() {
    if (!g_read) {
        D3D11_TEXTURE2D_DESC d{kBoxW, kBoxH, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
        g_device->CreateTexture2D(&d, nullptr, &g_read);
    }
    for (UINT e = 0; e < 2; e++) {
        const D3D11_BOX b{e * kEyeW + kBoxX, kBoxY, 0, e * kEyeW + kBoxX + kBoxW, kBoxY + kBoxH, 1};
        g_ctx->CopySubresourceRegion(g_read, 0, 0, 0, 0, g_eyes[g_eyeImg], 0, &b);
        D3D11_MAPPED_SUBRESOURCE m;
        g_ctx->Map(g_read, 0, D3D11_MAP_READ, 0, &m);
        for (UINT y = 0; y < kBoxH; y++) fwrite((char*)m.pData + y * m.RowPitch, 4, kBoxW, g_boxes);
        g_ctx->Unmap(g_read, 0);
    }
}
XrResult XRAPI_CALL rtEnd(XrSession, const XrFrameEndInfo* i) {
    g_ends++;
    if (g_boxes) saveBoxes();
    g_ctx->Flush();
    if (i->layerCount == 2 && i->layers[1]->type == XR_TYPE_COMPOSITION_LAYER_QUAD) g_boards++, g_lastQuad = *(const XrCompositionLayerQuad*)i->layers[1];
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rtCreateSession(XrInstance, const XrSessionCreateInfo*, XrSession* s) { *s = XrSession(1); return XR_SUCCESS; }
XrResult XRAPI_CALL rtDestroySession(XrSession) { return XR_SUCCESS; }
XrResult XRAPI_CALL rtFormats(XrSession, uint32_t cap, uint32_t* n, int64_t* f) { *n = 1; if (cap) *f = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; return XR_SUCCESS; }
XrResult XRAPI_CALL rtChain(XrSession, const XrSwapchainCreateInfo* c, XrSwapchain* s) {
    if (c->width == 2 * kEyeW) {
        D3D11_TEXTURE2D_DESC d{c->width, c->height, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET};
        for (auto& t : g_eyes) g_device->CreateTexture2D(&d, nullptr, &t);
        *s = XrSwapchain(4);
        return XR_SUCCESS;
    }
    D3D11_TEXTURE2D_DESC d{c->width, c->height, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE};
    for (auto& t : g_tex) g_device->CreateTexture2D(&d, nullptr, &t);
    *s = XrSwapchain(2);
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rtImages(XrSwapchain s, uint32_t cap, uint32_t* n, XrSwapchainImageBaseHeader* i) {
    *n = 3;
    for (uint32_t k = 0; k < cap; k++) ((XrSwapchainImageD3D11KHR*)i)[k].texture = (s == XrSwapchain(4) ? g_eyes : g_tex)[k];
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rtSpace(XrSession, const XrReferenceSpaceCreateInfo*, XrSpace* s) { *s = XrSpace(3); return XR_SUCCESS; }
XrResult XRAPI_CALL rtAcquire(XrSwapchain s, const XrSwapchainImageAcquireInfo*, uint32_t* i) {
    if (s == XrSwapchain(4)) { *i = g_eyeImg = (g_eyeImg + 1) % 3; return XR_SUCCESS; }
    *i = g_img = (g_img + 1) % 3; return XR_SUCCESS;
}
XrResult XRAPI_CALL rtWaitImage(XrSwapchain, const XrSwapchainImageWaitInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL rtRelease(XrSwapchain, const XrSwapchainImageReleaseInfo*) { return XR_SUCCESS; }
XrResult XRAPI_CALL rtDestroyChain(XrSwapchain) { return XR_SUCCESS; }
XrResult XRAPI_CALL rtDestroySpace(XrSpace) { return XR_SUCCESS; }
void saveBoard(const char* path) {  // raw RGBA after "width height\n"
    D3D11_TEXTURE2D_DESC d;
    g_tex[g_img]->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* t;
    g_device->CreateTexture2D(&d, nullptr, &t);
    g_ctx->CopyResource(t, g_tex[g_img]);
    D3D11_MAPPED_SUBRESOURCE m;
    g_ctx->Map(t, 0, D3D11_MAP_READ, 0, &m);
    if (FILE* f = fopen(path, "wb")) {
        fprintf(f, "%u %u\n", d.Width, d.Height);
        for (UINT y = 0; y < d.Height; y++) fwrite((char*)m.pData + y * m.RowPitch, 4, d.Width, f);
        fclose(f);
    }
}
XrResult XRAPI_CALL rtDestroy(XrInstance) { return XR_SUCCESS; }
XrResult XRAPI_CALL rtConvert(XrInstance, XrTime t, LARGE_INTEGER* q) {
    q->QuadPart = g_t0 + int64_t(double(t - 5000000000000) / 1e6 * perMs());
    return XR_SUCCESS;
}
XrResult XRAPI_CALL rtGipa(XrInstance, const char* n, PFN_xrVoidFunction* f) {
    *f = nullptr;
#define F(name, fn) if (!strcmp(n, name)) *f = reinterpret_cast<PFN_xrVoidFunction>(fn)
    F("xrWaitFrame", rtWait); F("xrBeginFrame", rtBegin); F("xrEndFrame", rtEnd); F("xrDestroyInstance", rtDestroy);
    F("xrConvertTimeToWin32PerformanceCounterKHR", rtConvert);
    F("xrCreateSession", rtCreateSession); F("xrDestroySession", rtDestroySession); F("xrEnumerateSwapchainFormats", rtFormats);
    F("xrCreateSwapchain", rtChain); F("xrEnumerateSwapchainImages", rtImages); F("xrCreateReferenceSpace", rtSpace);
    F("xrAcquireSwapchainImage", rtAcquire); F("xrWaitSwapchainImage", rtWaitImage); F("xrReleaseSwapchainImage", rtRelease);
    F("xrDestroySwapchain", rtDestroyChain); F("xrDestroySpace", rtDestroySpace);
    return *f ? XR_SUCCESS : XR_ERROR_FUNCTION_UNSUPPORTED;
}
XrResult XRAPI_CALL rtCreate(const XrInstanceCreateInfo*, const XrApiLayerCreateInfo*, XrInstance* i) { *i = XrInstance(1); return XR_SUCCESS; }

// ---- stand-in for the layer under test
bool g_turbo = false;
PFN_xrGetInstanceProcAddr midNext;
PFN_xrWaitFrame mWait; PFN_xrBeginFrame mBegin; PFN_xrEndFrame mEnd;
std::shared_future<XrFrameState> g_real;
std::mutex g_midMutex;
XrTime g_lastReal = 0;
int g_ahead = 0;  // app frames let go and not handed in
void midStart() { g_real = std::async(std::launch::async, [] { XrFrameState st{XR_TYPE_FRAME_STATE}; mWait(XrSession(1), nullptr, &st); return st; }).share(); }
XrResult XRAPI_CALL midWait(XrSession s, const XrFrameWaitInfo* i, XrFrameState* st) {
    if (!g_turbo) return mWait(s, i, st);
    std::lock_guard lock(g_midMutex);
    if (!g_real.valid()) midStart();
    static int64_t last = 0;
    st->predictedDisplayTime = last = std::max(last + 1000000, toXr(qpc()) + 60000000);  // made up, plainly wrong
    st->predictedDisplayPeriod = int64_t(kPeriod * 1e6);
    st->shouldRender = XR_TRUE;
    return XR_SUCCESS;
}
XrResult XRAPI_CALL midBegin(XrSession s, const XrFrameBeginInfo* i) { return g_turbo ? XR_SUCCESS : mBegin(s, i); }
XrResult XRAPI_CALL midEnd(XrSession s, const XrFrameEndInfo* i) {
    if (!g_turbo) return mEnd(s, i);
    std::shared_future<XrFrameState> f;
    { std::lock_guard lock(g_midMutex); f = g_real; }
    XrFrameEndInfo e = *i;
    e.displayTime = f.get().predictedDisplayTime;
    mBegin(s, nullptr);
    const XrResult r = mEnd(s, &e);
    std::lock_guard lock(g_midMutex);
    midStart();
    return r;
}
XrResult XRAPI_CALL midGipa(XrInstance i, const char* n, PFN_xrVoidFunction* f) {
    const XrResult r = midNext(i, n, f);
    F("xrWaitFrame", midWait); F("xrBeginFrame", midBegin); F("xrEndFrame", midEnd);
    return r;
}
XrResult XRAPI_CALL midCreate(const XrInstanceCreateInfo* c, const XrApiLayerCreateInfo* l, XrInstance* i) {
    XrApiLayerCreateInfo chain = *l;
    chain.nextInfo = l->nextInfo->next;
    const XrResult r = l->nextInfo->nextCreateApiLayerInstance(c, &chain, i);
    midNext = l->nextInfo->nextGetInstanceProcAddr;
    PFN_xrVoidFunction f;
    midNext(*i, "xrWaitFrame", &f); mWait = (PFN_xrWaitFrame)f;
    midNext(*i, "xrBeginFrame", &f); mBegin = (PFN_xrBeginFrame)f;
    midNext(*i, "xrEndFrame", &f); mEnd = (PFN_xrEndFrame)f;
    return r;
}

int main(int argc, char** argv) {
    g_turbo = argc > 1 && !strcmp(argv[1], "turbo");
    const bool swapped = argc > 1 && !strcmp(argv[1], "swapped");
    g_t0 = qpc();
    timeBeginPeriod(1);
    SetEnvironmentVariableA("XRLAT_RUNTIME", "test.exe");
    if (HMODULE ovr = LoadLibraryA("test_libovrrt64.dll")) g_perfStats = (decltype(g_perfStats))GetProcAddress(ovr, "ovr_GetPerfStats");
    void* const perfBefore = (void*)g_perfStats;
    XrNegotiateApiLayerRequest req[2];
    const char* dll[2] = {"latency_top.dll", "latency_bottom.dll"};
    const char* name[2] = {"XR_APILAYER_LOCAL_latency_top", "XR_APILAYER_LOCAL_latency_bottom"};
    for (int k = 0; k < 2; k++) {
        HMODULE h = LoadLibraryA(dll[k]);
        auto neg = h ? (PFN_xrNegotiateLoaderApiLayerInterface)GetProcAddress(h, "xrNegotiateLoaderApiLayerInterface") : nullptr;
        XrNegotiateLoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION, sizeof(li), 1, XR_CURRENT_LOADER_API_LAYER_VERSION,
                                 XR_MAKE_VERSION(1, 0, 0), XR_MAKE_VERSION(1, 0x3ff, 0xfff)};
        req[k] = {XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST, XR_API_LAYER_INFO_STRUCT_VERSION, sizeof(req[k])};
        if (!neg || XR_FAILED(neg(&li, name[k], &req[k]))) { printf("FAIL: %s\n", dll[k]); return 1; }
    }
    const int a = swapped ? 1 : 0, b = 1 - a;
    auto info = [](const char* n, PFN_xrGetInstanceProcAddr g, PFN_xrCreateApiLayerInstance c, XrApiLayerNextInfo* next) {
        XrApiLayerNextInfo x{XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO, XR_API_LAYER_NEXT_INFO_STRUCT_VERSION, sizeof(x)};
        strcpy_s(x.layerName, n); x.nextGetInstanceProcAddr = g; x.nextCreateApiLayerInstance = c; x.next = next;
        return x;
    };
    XrApiLayerNextInfo low = info(name[b], rtGipa, rtCreate, nullptr);
    XrApiLayerNextInfo mid = info("middle", req[b].getInstanceProcAddr, req[b].createApiLayerInstance, &low);
    XrApiLayerNextInfo top = info(name[a], midGipa, midCreate, &mid);
    XrApiLayerCreateInfo ci{XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO, XR_API_LAYER_CREATE_INFO_STRUCT_VERSION, sizeof(ci)};
    ci.nextInfo = &top;
    XrInstanceCreateInfo ic{XR_TYPE_INSTANCE_CREATE_INFO};
    XrInstance inst;
    if (XR_FAILED(req[a].createApiLayerInstance(&ic, &ci, &inst))) { printf("FAIL: create\n"); return 1; }
    auto get = [&](const char* n) { PFN_xrVoidFunction f = nullptr; req[a].getInstanceProcAddr(inst, n, &f); return f; };
    auto wait = (PFN_xrWaitFrame)get("xrWaitFrame"); auto begin = (PFN_xrBeginFrame)get("xrBeginFrame");
    auto end = (PFN_xrEndFrame)get("xrEndFrame"); auto destroy = (PFN_xrDestroyInstance)get("xrDestroyInstance");
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_device, nullptr, &g_ctx);
    XrGraphicsBindingD3D11KHR bind{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR, nullptr, g_device};
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO, &bind};
    XrSession session;
    if (XR_FAILED(((PFN_xrCreateSession)get("xrCreateSession"))(inst, &sci, &session))) { printf("FAIL: session\n"); return 1; }
    // "late": every 25th frame gives the GPU 40 ms of work, the others none.
    const bool lateMode = argc > 1 && !strcmp(argv[1], "late");
    int lateFrames = 0;
    UINT loops = 1000;
    ID3D11ComputeShader* cs = nullptr; ID3D11Buffer *cb = nullptr, *ub = nullptr; ID3D11UnorderedAccessView* uav = nullptr;
    auto work = [&](UINT n) {
        for (UINT done = 0; done < n; done += 1000) {  // in pieces, so that the desktop stays smooth
            const UINT c[4] = {1000};
            g_ctx->UpdateSubresource(cb, 0, nullptr, c, 0, 0);
            g_ctx->CSSetShader(cs, nullptr, 0); g_ctx->CSSetConstantBuffers(0, 1, &cb); g_ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            g_ctx->Dispatch(256, 1, 1);
        }
    };
    if (lateMode) {
        const char* src = "RWBuffer<float> a : register(u0); cbuffer C : register(b0) { uint n; }; [numthreads(64,1,1)] void main(uint3 i : SV_DispatchThreadID)"
                          "{ float x = i.x; [loop] for (uint k = 0; k < n; k++) x = sin(x + k); a[i.x % 64] = x; }";
        ID3DBlob* blob = nullptr;
        D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &blob, nullptr);
        g_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &cs);
        D3D11_BUFFER_DESC c{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER}, u{256, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS};
        g_device->CreateBuffer(&c, nullptr, &cb); g_device->CreateBuffer(&u, nullptr, &ub);
        D3D11_UNORDERED_ACCESS_VIEW_DESC v{DXGI_FORMAT_R32_FLOAT, D3D11_UAV_DIMENSION_BUFFER}; v.Buffer.NumElements = 64;
        g_device->CreateUnorderedAccessView(ub, &v, &uav);
        ID3D11Query* query; D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT}; g_device->CreateQuery(&qd, &query);
        for (int i = 0; i < 4; i++) {
            const UINT n = i ? 50000 : 1000;
            const int64_t t0 = qpc(); work(n); g_ctx->End(query); BOOL ok = FALSE;
            while (g_ctx->GetData(query, &ok, sizeof(ok), 0) != S_OK) Sleep(0);
            const double ms = double(qpc() - t0) / perMs();
            if (i) loops = std::max(1000u, UINT(n * 40 / ms));
        }
        printf("%u loops take the GPU 40 ms\n", loops);
    }
    XrSwapchain eyes = XR_NULL_HANDLE;
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    auto acquire = (PFN_xrAcquireSwapchainImage)get("xrAcquireSwapchainImage");
    auto release = (PFN_xrReleaseSwapchainImage)get("xrReleaseSwapchainImage");
    if (argc > 2 && !strcmp(argv[1], "counter")) {
        XrSwapchainCreateInfo c{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        c.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; c.sampleCount = c.faceCount = c.arraySize = c.mipCount = 1;
        c.width = 2 * kEyeW; c.height = kEyeH;
        ((PFN_xrCreateSwapchain)get("xrCreateSwapchain"))(session, &c, &eyes);
        for (int e = 0; e < 2; e++) views[e].subImage = {eyes, {{e * int(kEyeW), 0}, {int(kEyeW), int(kEyeH)}}, 0}, views[e].fov = {-.8f, .8f, .8f, -.8f};
        g_boxes = fopen(argv[2], "wb");
    }
    std::mutex m; std::condition_variable cv; std::deque<XrTime> q; bool stop = false;
    int lateN = 0;
    std::thread render([&] {
        for (;;) {
            XrTime d;
            { std::unique_lock l(m); cv.wait(l, [&] { return stop || !q.empty(); }); if (q.empty()) return; d = q.front(); }
            begin(XrSession(1), nullptr);
            Sleep(4);
            XrFrameEndInfo e{XR_TYPE_FRAME_END_INFO}; e.displayTime = d;
            XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
            const XrCompositionLayerBaseHeader* layers[] = {(const XrCompositionLayerBaseHeader*)&proj};
            e.layerCount = 1; e.layers = layers;
            if (eyes) {
                uint32_t i;
                acquire(eyes, nullptr, &i);
                release(eyes, nullptr);
                proj.viewCount = 2; proj.views = views;
            }
            if (lateMode && ++lateN % 25 == 0) work(loops), lateFrames++;
            const int64_t t0 = qpc();
            end(XrSession(1), &e);
            const double ms = double(qpc() - t0) / perMs();
            g_endMs += ms; g_endMax = std::max(g_endMax, ms);
            std::lock_guard l(m); q.pop_front(); cv.notify_all();
        }
    });
    const int64_t until = qpc() + int64_t(6000 * perMs());
    while (qpc() < until) {
        { std::unique_lock l(m); cv.wait(l, [&] { return q.size() <= 1; }); }
        XrFrameState st{XR_TYPE_FRAME_STATE};
        wait(XrSession(1), nullptr, &st);
        Sleep(2);
        std::lock_guard l(m); q.push_back(st.predictedDisplayTime); cv.notify_all();
    }
    { std::lock_guard l(m); stop = true; cv.notify_all(); }
    render.join();
    if (g_real.valid()) g_real.wait();
    printf("%d of %d frames had the board; the app's xrEndFrame took %.3f ms on average, %.3f at most\n", g_boards, g_ends,
           g_endMs / g_ends, g_endMax);
    if (lateMode) printf("%d frames were made late\n", lateFrames);
    if (g_boards) {
        printf("board: x %.3f, top edge %.2f degrees up, %.2f x %.2f m\n", g_lastQuad.pose.position.x,
               (std::asin(g_lastQuad.pose.position.y / 1.2) + g_lastQuad.size.height / 2 / 1.2) * 57.2958, g_lastQuad.size.width, g_lastQuad.size.height);
        if (g_boxes) fclose(g_boxes); else saveBoard(argv[2]);
    }
    if (g_boards < g_ends / 2) printf("FAIL: no board\n");
    ((PFN_xrDestroySession)get("xrDestroySession"))(session);
    const bool listened = (void*)g_perfStats != perfBefore;
    destroy(inst);
    printf("perf stats: %s\n", !listened ? "FAIL: not listened to" : (void*)g_perfStats == perfBefore ? "listened to, and put back" : "FAIL: not put back");
    printf("done\n");
}
