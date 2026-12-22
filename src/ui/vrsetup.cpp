#include "vrsetup.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <windows.h>
#include <wrl/client.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include "log.h"
#include "fov.h"
#include "mask.h"

#include <nvapi.h>

using Microsoft::WRL::ComPtr;

namespace bitxr::vrsetup {

namespace {

std::mutex g_mutex;
std::string g_status = "";
std::thread g_thread;
std::atomic<bool> g_running{false}, g_stop{false};
Config g_edges;        // the page's [fov] values, shown live
bool g_finished = false;  // both eyes done: the page turns [fov] on

// The setup's own log: setup.log in BitXR's folder, new each time the setup opens.
FILE* g_log = nullptr;
void slog(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a;
    va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}

void setStatus(const std::string& s) {
    std::lock_guard lock(g_mutex);
    g_status = s;
    slog("%s", s.c_str());
}

// The active runtime's library, from the registry and its manifest.
std::wstring runtimeLibrary(std::string& why) {
    wchar_t json[MAX_PATH * 2] = {};
    DWORD size = sizeof(json);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime", RRF_RT_REG_SZ, nullptr,
                     json, &size) != ERROR_SUCCESS) {
        why = "No VR runtime is set as active (OpenXR).";
        return {};
    }
    std::ifstream f(json);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    size_t k = text.find("\"library_path\"");
    size_t q0 = k == std::string::npos ? k : text.find('"', text.find(':', k) + 1);
    size_t q1 = q0 == std::string::npos ? q0 : text.find('"', q0 + 1);
    if (q1 == std::string::npos) {
        why = "The VR runtime's manifest has no library.";
        return {};
    }
    std::string lib = text.substr(q0 + 1, q1 - q0 - 1);
    std::string clean;  // JSON's "\\" -> "\"
    for (size_t i = 0; i < lib.size(); i++) {
        if (lib[i] == '\\' && i + 1 < lib.size() && lib[i + 1] == '\\') i++;
        clean += lib[i];
    }
    std::wstring w(clean.begin(), clean.end());
    const bool absolute = w.size() > 2 && (w[1] == L':' || (w[0] == L'\\' && w[1] == L'\\'));
    if (!absolute) {
        std::wstring dir(json);
        dir.resize(dir.find_last_of(L"\\/") + 1);
        w = dir + w;
    }
    return w;
}

// The scene: a resolution chart on a cylinder around you, fixed in the room, so you can look
// at any part of it through any part of the lens. The chart is a texture (see makeChart),
// sampled with mipmaps and the strongest anisotropic filtering, so it stays crisp at an angle.
const char* kScenePs = R"(
cbuffer P : register(b0) {
    float4 tan;       // the headset's own view: left, right, up, down
    float4 row0, row1, row2;  // the eye's orientation (view -> world)
    float4 view;      // width, height, the edge smear (degrees, 0: none), its blur (0..1)
    float4 edges;     // the edges DCS would get, as tangents: left, right, up, down
    float4 pointer;   // the pointer (tangents x, y), 1 if shown, 1 on the active eye
    float4 button;    // the Done button (tangents x, y), its radius (tangent), 1 when pointed at
    float4 label;     // the label's centre (tangents x, y), half its width and height (tangents)
    float4 blurs;     // the smear's blur: starts this many pixels inside the edge; strength there, at its end (0..1); 1: colour only
};
Texture2D<float> text : register(t0);  // this eye's label: its width and height in degrees
Texture2D<float4> chart : register(t1);  // one tile of the chart, in colour, repeated around the cylinder
SamplerState lin : register(s0);
SamplerState aniso : register(s1);
static const float3 kBlack = float3(0.008, 0.008, 0.008);
static const float3 kWhite = float3(0.50, 0.50, 0.50);
float segDist(float2 p, float2 a, float2 b) {
    float2 pa = p - a, ba = b - a;
    return length(pa - ba * saturate(dot(pa, ba) / dot(ba, ba)));
}
// The chart at cylinder position cu (tiles), el degrees up, with the given texture gradients.
float3 chartColour(float2 cu, float el, float2 gx, float2 gy) {
    float3 c = chart.SampleGrad(aniso, cu, gx, gy).rgb;  // its colours blur with it
    return lerp(c, float3(0.06, 0.06, 0.06), smoothstep(68, 72, abs(el)));
}
// The chart seen along tangent t, with the pixel's own texture gradients.
float3 chartAt(float2 t, float2 gx, float2 gy) {
    float3 d = normalize(float3(t, -1));
    float3 w = float3(dot(row0.xyz, d), dot(row1.xyz, d), dot(row2.xyz, d));
    float h = max(length(w.xz), 1e-4);
    float2 cu = float2(atan2(w.x, -w.z) / 6.2831853 * 12, -(w.y / h) / 0.5235988);
    return chartColour(cu, degrees(atan2(w.y, h)), gx, gy);
}
float4 main(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy / view.xy;
    float2 t = float2(lerp(tan.x, tan.y, uv.x), lerp(tan.z, tan.w, uv.y));
    float3 d = normalize(float3(t, -1));
    float3 w = float3(dot(row0.xyz, d), dot(row1.xyz, d), dot(row2.xyz, d));
    float h = max(length(w.xz), 1e-4);
    float el = degrees(atan2(w.y, h));
    // 12 square tiles around, each 30 degrees wide; upwards the cylinder's height over its radius.
    float turn = atan2(w.x, -w.z) / 6.2831853;
    float2 cu = float2(turn * 12, -(w.y / h) / 0.5235988);
    float2 gx = ddx(cu), gy = ddy(cu);
    float2 cu2 = float2(frac(turn + 0.5) * 12, cu.y);  // the same, its seam behind you
    float2 gx2 = ddx(cu2), gy2 = ddy(cu2);
    if (abs(gx2.x) < abs(gx.x)) gx.x = gx2.x;
    if (abs(gy2.x) < abs(gy.x)) gy.x = gy2.x;
    float3 c = chartColour(cu, el, gx, gy);
    float smear = view.z;
    // The smear's blur grows evenly from blurs.x pixels inside the edge to the smear's end.
    float2 ad = degrees(atan(t));
    float degPx = max(fwidth(ad.x), fwidth(ad.y));  // one pixel, in degrees
    float s0 = -blurs.x * degPx;                     // where the blur starts (degrees from the edge)
    float span = max(smear - s0, 1e-4);
    // Beyond the edges DCS would get: black. Just inside them: a thin yellow frame.
    float2 px = fwidth(t);
    float inX = min(t.x - edges.x, edges.y - t.x) / px.x, inY = min(edges.z - t.y, t.y - edges.w) / px.y;
    float inside = min(inX, inY);
    if (inside < 0) {
        if (smear <= 0) return float4(0, 0, 0, 1);
        // The edge smear: the picture mirrored across each edge (in degrees, side by side),
        // blurred (through the chart's smoother mipmaps, so the
        // fine lines can't shimmer), fading to black over the smear's degrees.
        float4 ed = degrees(atan(edges));  // left, right, up, down (left and down negative)
        float2 am = ad;
        if (ad.x > ed.y) am.x = 2 * ed.y - ad.x;
        if (ad.x < ed.x) am.x = 2 * ed.x - ad.x;
        if (ad.y > ed.z) am.y = 2 * ed.z - ad.y;
        if (ad.y < ed.w) am.y = 2 * ed.w - ad.y;
        float past = max(abs(am.x - ad.x), abs(am.y - ad.y)) * 0.5;  // degrees past the edge
        float k = past / smear;  // 0 at the edge, 1 at the end
        if (k >= 1) return float4(0, 0, 0, 1);
        float blur = 1 + 128 * lerp(blurs.y, blurs.z, saturate((past - s0) / span));
        if (blurs.w > 0.5) {
            // Colour only: the nearest point on the edge, ever more blurred over the first third
            // of the smear (from where the picture's own blur left off), so it joins without a seam.
            am = clamp(ad, float2(ed.x, ed.w), float2(ed.y, ed.z));
            blur = lerp(blur, max(blur, 48), saturate(past / (smear / 3)));
        }
        float2 rm = radians(am);
        float3 m = chartAt(sin(rm) / cos(rm), gx * blur, gy * blur);  // (the cbuffer's "tan" hides tan())
        return float4(m * (1 - smoothstep(0, 1, k)), 1);
    }
    if (smear <= 0) c = lerp(c, float3(0.62, 0.52, 0.10), 1 - smoothstep(2.5, 3.5, inside));
    else if (inside < blurs.x + 1) {
        // The blur starts blurs.x pixels inside the edge, so the picture runs into its mirror blurred.
        float blur = 1 + 128 * lerp(blurs.y, blurs.z, saturate((-inside * degPx - s0) / span));
        c = lerp(chartAt(t, gx * blur, gy * blur), c, smoothstep(blurs.x - 0.5, blurs.x + 0.5, inside));
    }
    // The label: this eye's width and height in degrees.
    {
        float2 q = (t - label.xy) / label.zw;
        if (all(abs(q) < 1)) {
            c = lerp(c, float3(0.01, 0.01, 0.01), 0.85);  // a dark backing, so it reads over the chart
            c = lerp(c, float3(0.70, 0.66, 0.45), text.SampleLevel(lin, q * float2(0.5, -0.5) + 0.5, 0));
        }
    }
    if (pointer.w > 0.5) {
        // The Done button: a green disc with a tick.
        float2 q = (t - button.xy) / button.z;
        float fw = max(fwidth(q.x), 1e-4);
        float disc = 1 - smoothstep(1 - fw, 1 + fw, length(q));
        float3 fill = button.w > 0.5 ? float3(0.08, 0.42, 0.18) : float3(0.04, 0.22, 0.10);
        c = lerp(c, fill, disc * 0.9);
        float tick = min(segDist(q, float2(-0.45, 0.0), float2(-0.12, -0.33)), segDist(q, float2(-0.12, -0.33), float2(0.48, 0.3)));
        c = lerp(c, float3(0.55, 0.62, 0.55), (1 - smoothstep(0.07 - fw, 0.07 + fw, tick)) * disc);
        // Where the controller points.
        if (pointer.z > 0.5) {
            float dist = length((t - pointer.xy) / px);
            c = lerp(c, float3(0.10, 0.55, 0.65), 1 - smoothstep(4, 5.5, dist));
        }
    }
    return float4(c, 1);
}
)";
// One square tile of the chart, n x n, as sRGB colour (4 bytes a pixel). Along with a mild
// checkerboard: a large star pattern in the middle, one in each corner, and line groups that
// close in on each other on the four sides; each of the nine blocks in its own colour. Each
// pixel averages 2 x 2 samples. The colours are in the texture, so its mipmaps blur them too.
void makeChart(int n, std::vector<uint32_t>& out) {
    auto at = [](float x, float y) -> float {
        auto star = [&](float cx, float cy, float r, int spokes) -> float {
            float dx = x - cx, dy = y - cy, d = std::sqrt(dx * dx + dy * dy);
            if (d > r) return -1;
            if (d > r - 0.004f) return 0;  // its rim
            return std::sin(std::atan2(dy, dx) * spokes) > 0 ? 1.0f : 0.0f;
        };
        // Lines that fan out from a point: x (or y) spacing shrinks from 0.03 to 0.003 of a tile.
        auto fan = [](float along, float across, float a0, float a1, bool fineAtEnd) -> float {
            float s = (along - a0) / (a1 - a0);
            if (!fineAtEnd) s = 1 - s;
            float p = 0.03f * (1 - s) + 0.003f * s;
            float f = (across - 0.5f) / p;
            return f - std::floor(f) < 0.5f ? 1.0f : 0.0f;
        };
        float v = star(0.5f, 0.5f, 0.2f, 72);
        if (v >= 0) return v;
        for (float cx : {0.145f, 0.855f})
            for (float cy : {0.145f, 0.855f})
                if ((v = star(cx, cy, 0.13f, 48)) >= 0) return v;
        if (x > 0.32f && x < 0.68f) {
            if (y > 0.02f && y < 0.27f) return fan(y, x, 0.02f, 0.27f, false);
            if (y > 0.73f && y < 0.98f) return fan(y, x, 0.73f, 0.98f, true);
        }
        if (y > 0.32f && y < 0.68f) {
            if (x > 0.02f && x < 0.27f) return fan(x, y, 0.02f, 0.27f, false);
            if (x > 0.73f && x < 0.98f) return fan(x, y, 0.73f, 0.98f, true);
        }
        if (x < 0.003f || y < 0.003f || x > 0.997f || y > 0.997f) return 0;  // the tile's edge
        int cx = int(std::floor(x * 64)), cy = int(std::floor(y * 64));
        return ((cx + cy) & 1) ? 0.62f : 0.38f;
    };
    static const float kTint[9][3] = {{1.00f, 0.55f, 0.55f}, {0.55f, 1.00f, 0.55f}, {0.60f, 0.70f, 1.00f},
                                      {1.00f, 0.90f, 0.50f}, {0.50f, 1.00f, 1.00f}, {1.00f, 0.60f, 1.00f},
                                      {1.00f, 0.75f, 0.50f}, {0.75f, 0.60f, 1.00f}, {0.85f, 0.85f, 0.85f}};
    const float kBlack = 0.008f, kWhite = 0.5f;  // linear
    auto srgb = [](float l) {
        l = std::clamp(l, 0.0f, 1.0f);
        float v = l <= 0.0031308f ? l * 12.92f : 1.055f * std::pow(l, 1 / 2.4f) - 0.055f;
        return (uint32_t)std::lround(v * 255);
    };
    out.resize(size_t(n) * n);
    for (int j = 0; j < n; j++)
        for (int i = 0; i < n; i++) {
            float sum = 0;
            for (int k = 0; k < 4; k++) sum += at((i + 0.25f + 0.5f * (k & 1)) / n, (j + 0.25f + 0.5f * (k >> 1)) / n);
            const float v = std::clamp(sum / 4, 0.0f, 1.0f);
            const float fx = (i + 0.5f) / n, fy = (j + 0.5f) / n;
            const int bx = fx < 0.29f ? 0 : fx > 0.71f ? 2 : 1, by = fy < 0.29f ? 0 : fy > 0.71f ? 2 : 1;
            const float* t = kTint[bx + by * 3];
            uint32_t c = 0xFF000000u;
            for (int ch = 0; ch < 3; ch++) c |= srgb(kBlack + (kWhite * t[ch] - kBlack) * v) << (8 * ch);
            out[size_t(j) * n + i] = c;
        }
}
constexpr int kChartN = 2048;

const char* kVs = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
)";

struct Params {
    float tan[4];
    float row[3][4];
    float view[4];
    float edges[4];
    float pointer[4];
    float button[4];
    float label[4];
    float blurs[4];
};
// Each eye's label and Done button sit off to its own side, so the two eyes' don't overlap.
constexpr float kSideX = 0.36f;  // tangent, outwards from straight ahead
constexpr float kButtonY = -0.16f, kButtonR = 0.085f;  // the Done button, below the label (tangents)
constexpr float kLabelY = 0.09f, kLabelW = 0.2f, kLabelH = 0.1f;  // the label (tangents)
constexpr int kTextW = 512, kTextH = 256;

// "92° × 88°" over "83% × 77%" in white on black, as one byte per pixel; lines split by '\n'.
void drawLabel(const char* line, std::vector<uint8_t>& out) {
    out.assign(size_t(kTextW) * kTextH, 0);
    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), kTextW, -kTextH, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!bmp) {
        if (dc) DeleteDC(dc);
        return;
    }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    HFONT font = CreateFontW(-96, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetBkColor(dc, RGB(0, 0, 0));
    SetTextColor(dc, RGB(255, 255, 255));
    RECT r{0, 0, kTextW, kTextH};
    wchar_t w[64];
    MultiByteToWideChar(CP_UTF8, 0, line, -1, w, 64);
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &r, nullptr, 0, nullptr);
    wchar_t* second = wcschr(w, L'\n');
    if (second) *second++ = 0;
    RECT top{0, 0, kTextW, kTextH / 2}, bottom{0, kTextH / 2, kTextW, kTextH};
    DrawTextW(dc, w, -1, second ? &top : &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (second) DrawTextW(dc, second, -1, &bottom, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    GdiFlush();
    const uint32_t* p = (const uint32_t*)bits;
    for (size_t i = 0; i < out.size(); i++) out[i] = uint8_t(p[i] & 0xff);
    SelectObject(dc, oldFont);
    DeleteObject(font);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}


#define XRF(name) PFN_##name name = nullptr
struct Xr {
    PFN_xrGetInstanceProcAddr gipa = nullptr;
    XRF(xrCreateInstance);
    XRF(xrDestroyInstance);
    XRF(xrGetSystem);
    XRF(xrGetD3D11GraphicsRequirementsKHR);
    XRF(xrCreateSession);
    XRF(xrDestroySession);
    XRF(xrBeginSession);
    XRF(xrEndSession);
    XRF(xrRequestExitSession);
    XRF(xrPollEvent);
    XRF(xrEnumerateViewConfigurationViews);
    XRF(xrEnumerateSwapchainFormats);
    XRF(xrCreateSwapchain);
    XRF(xrDestroySwapchain);
    XRF(xrEnumerateSwapchainImages);
    XRF(xrAcquireSwapchainImage);
    XRF(xrWaitSwapchainImage);
    XRF(xrReleaseSwapchainImage);
    XRF(xrCreateReferenceSpace);
    XRF(xrDestroySpace);
    XRF(xrWaitFrame);
    XRF(xrBeginFrame);
    XRF(xrEndFrame);
    XRF(xrLocateViews);
    XRF(xrStringToPath);
    XRF(xrCreateActionSet);
    XRF(xrCreateAction);
    XRF(xrSuggestInteractionProfileBindings);
    XRF(xrAttachSessionActionSets);
    XRF(xrSyncActions);
    XRF(xrGetActionStateFloat);
    XRF(xrGetActionStateBoolean);
    XRF(xrCreateActionSpace);
    XRF(xrLocateSpace);
    XRF(xrGetCurrentInteractionProfile);
    XRF(xrPathToString);
};

void run() {
    std::string why;
    const std::wstring lib = runtimeLibrary(why);
    if (lib.empty()) {
        setStatus(why);
        return;
    }
    HMODULE dll = LoadLibraryW(lib.c_str());
    auto negotiate = dll ? (PFN_xrNegotiateLoaderRuntimeInterface)GetProcAddress(dll, "xrNegotiateLoaderRuntimeInterface")
                         : nullptr;
    if (!negotiate) {
        setStatus("Couldn't load the VR runtime.");
        if (dll) FreeLibrary(dll);
        return;
    }
    XrNegotiateLoaderInfo li{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION,
                             sizeof(XrNegotiateLoaderInfo)};
    li.minInterfaceVersion = 1, li.maxInterfaceVersion = XR_CURRENT_LOADER_RUNTIME_VERSION;
    li.minApiVersion = XR_MAKE_VERSION(1, 0, 0), li.maxApiVersion = XR_MAKE_VERSION(1, 0x3ff, 0xfff);
    XrNegotiateRuntimeRequest rr{XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST, XR_RUNTIME_INFO_STRUCT_VERSION,
                                 sizeof(XrNegotiateRuntimeRequest)};
    Xr x;
    if (XR_FAILED(negotiate(&li, &rr)) || !rr.getInstanceProcAddr) {
        setStatus("The VR runtime refused to talk to BitXR.");
        FreeLibrary(dll);
        return;
    }
    x.gipa = rr.getInstanceProcAddr;
    XrInstance inst = XR_NULL_HANDLE;
#define GET(name) x.gipa(inst, #name, (PFN_xrVoidFunction*)&x.name)
    GET(xrCreateInstance);
    const char* exts[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy_s(ici.applicationInfo.applicationName, "BitXR setup");
    strcpy_s(ici.applicationInfo.engineName, "BitXR");
    ici.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    ici.enabledExtensionCount = 1;
    ici.enabledExtensionNames = exts;
    XrResult r = x.xrCreateInstance ? x.xrCreateInstance(&ici, &inst) : XR_ERROR_RUNTIME_FAILURE;
    if (XR_FAILED(r)) {
        setStatus("The VR runtime didn't start (" + std::to_string(r) + "). Is Virtual Desktop connected?");
        FreeLibrary(dll);
        return;
    }
    GET(xrDestroyInstance), GET(xrGetSystem), GET(xrGetD3D11GraphicsRequirementsKHR), GET(xrCreateSession);
    GET(xrDestroySession), GET(xrBeginSession), GET(xrEndSession), GET(xrRequestExitSession), GET(xrPollEvent);
    GET(xrEnumerateViewConfigurationViews), GET(xrEnumerateSwapchainFormats), GET(xrCreateSwapchain);
    GET(xrDestroySwapchain), GET(xrEnumerateSwapchainImages), GET(xrAcquireSwapchainImage);
    GET(xrWaitSwapchainImage), GET(xrReleaseSwapchainImage), GET(xrCreateReferenceSpace), GET(xrDestroySpace);
    GET(xrWaitFrame), GET(xrBeginFrame), GET(xrEndFrame), GET(xrLocateViews);
    GET(xrStringToPath), GET(xrCreateActionSet), GET(xrCreateAction), GET(xrSuggestInteractionProfileBindings);
    GET(xrAttachSessionActionSets), GET(xrSyncActions), GET(xrGetActionStateFloat), GET(xrGetActionStateBoolean);
    GET(xrCreateActionSpace), GET(xrLocateSpace), GET(xrGetCurrentInteractionProfile), GET(xrPathToString);
#undef GET

    XrSession session = XR_NULL_HANDLE;
    XrSpace space = XR_NULL_HANDLE;
    XrSwapchain chains[2] = {};
    XrSpace aimSpace[2] = {};
    std::vector<ComPtr<ID3D11RenderTargetView>> rtvs[2];
    uint32_t vw[2] = {}, vh[2] = {};
    ID3D11NvShadingRateResourceView* maskSrrv[2] = {};  // geometry foveation's masks (made later)
    auto cleanup = [&] {
        for (auto& v : maskSrrv)
            if (v) v->Release(), v = nullptr;
        for (auto& c : chains)
            if (c) x.xrDestroySwapchain(c);
        for (auto& a : aimSpace)
            if (a) x.xrDestroySpace(a);
        if (space) x.xrDestroySpace(space);
        if (session) x.xrDestroySession(session);
        x.xrDestroyInstance(inst);
        FreeLibrary(dll);
    };

    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId sys = XR_NULL_SYSTEM_ID;
    if (XR_FAILED(x.xrGetSystem(inst, &sgi, &sys))) {
        setStatus("No headset found. Is Virtual Desktop connected?");
        cleanup();
        return;
    }
    XrGraphicsRequirementsD3D11KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
    x.xrGetD3D11GraphicsRequirementsKHR(inst, sys, &req);
    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIAdapter1> adapter;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    for (UINT i = 0; factory && factory->EnumAdapters1(i, &adapter) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 d;
        adapter->GetDesc1(&d);
        if (!memcmp(&d.AdapterLuid, &req.adapterLuid, sizeof(LUID))) break;
        adapter.Reset();
    }
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (FAILED(D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        setStatus("Couldn't use the graphics card for VR.");
        cleanup();
        return;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> cb;
    {
        ComPtr<ID3DBlob> b, err;
        if (FAILED(D3DCompile(kVs, strlen(kVs), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &b, &err))) {
            setStatus("Shader error.");
            cleanup();
            return;
        }
        dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs);
        if (FAILED(D3DCompile(kScenePs, strlen(kScenePs), "ps", nullptr, nullptr, "main", "ps_5_0", 0, 0, &b, &err))) {
            slog("%s", err ? (const char*)err->GetBufferPointer() : "?");
            setStatus("Shader error.");
            cleanup();
            return;
        }
        dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &ps);
        D3D11_BUFFER_DESC bd{sizeof(Params), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
        dev->CreateBuffer(&bd, nullptr, &cb);
    }
    // Each eye's label, and the sampler that smooths it.
    ComPtr<ID3D11Texture2D> textTex[2];
    ComPtr<ID3D11ShaderResourceView> textSrv[2];
    std::string shown[2];
    ComPtr<ID3D11SamplerState> sampler;
    {
        D3D11_TEXTURE2D_DESC td{kTextW, kTextH, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE};
        for (int e = 0; e < 2; e++) {
            dev->CreateTexture2D(&td, nullptr, &textTex[e]);
            if (textTex[e]) dev->CreateShaderResourceView(textTex[e].Get(), nullptr, &textSrv[e]);
        }
        D3D11_SAMPLER_DESC sd{D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP,
                              D3D11_TEXTURE_ADDRESS_CLAMP};
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        dev->CreateSamplerState(&sd, &sampler);
    }
    // The chart: one tile with all its mipmaps, sampled with the strongest anisotropic filtering.
    ComPtr<ID3D11Texture2D> chartTex;
    ComPtr<ID3D11ShaderResourceView> chartSrv;
    ComPtr<ID3D11SamplerState> anisoSampler;
    {
        std::vector<uint32_t> px;
        makeChart(kChartN, px);
        D3D11_TEXTURE2D_DESC td{kChartN, kChartN, 0, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {1, 0}, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_GENERATE_MIPS};
        dev->CreateTexture2D(&td, nullptr, &chartTex);
        if (chartTex) {
            ctx->UpdateSubresource(chartTex.Get(), 0, nullptr, px.data(), kChartN * 4, 0);
            dev->CreateShaderResourceView(chartTex.Get(), nullptr, &chartSrv);
            if (chartSrv) ctx->GenerateMips(chartSrv.Get());
        }
        D3D11_SAMPLER_DESC sd{D3D11_FILTER_ANISOTROPIC, D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_WRAP,
                              D3D11_TEXTURE_ADDRESS_WRAP};
        sd.MaxAnisotropy = D3D11_MAX_MAXANISOTROPY;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        dev->CreateSamplerState(&sd, &anisoSampler);
    }
    // Geometry foveation, as the game layer does it: NVIDIA's variable rate shading with the
    // same mask (mask.cpp) from the page's settings, so the chart shows what it does.
    bool vrsOk = NvAPI_Initialize() == NVAPI_OK;
    if (vrsOk) {
        NV_D3D1x_GRAPHICS_CAPS caps = {};
        vrsOk = NvAPI_D3D1x_GetGraphicsCapabilities(dev.Get(), NV_D3D1x_GRAPHICS_CAPS_VER, &caps) == NVAPI_OK &&
                caps.bVariablePixelRateShadingSupported;
    }
    slog("geometry foveation %s", vrsOk ? "available" : "not available");
    ComPtr<ID3D11Texture2D> maskTex[2];
    std::vector<uint8_t> maskShown[2];

    XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    binding.device = dev.Get();
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    sci.systemId = sys;
    if (XR_FAILED(r = x.xrCreateSession(inst, &sci, &session))) {
        setStatus("The VR runtime wouldn't open a session (" + std::to_string(r) + ").");
        cleanup();
        return;
    }
    XrReferenceSpaceCreateInfo rci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rci.poseInReferenceSpace.orientation.w = 1;
    x.xrCreateReferenceSpace(session, &rci, &space);

    // The controllers: where each points, and its trigger.
    auto path = [&](const char* s) {
        XrPath p = XR_NULL_PATH;
        x.xrStringToPath(inst, s, &p);
        return p;
    };
    const XrPath hands[2] = {path("/user/hand/left"), path("/user/hand/right")};
    XrActionSet set = XR_NULL_HANDLE;
    XrAction aAim = XR_NULL_HANDLE, aTrigger = XR_NULL_HANDLE;
    {
        XrActionSetCreateInfo sci2{XR_TYPE_ACTION_SET_CREATE_INFO};
        strcpy_s(sci2.actionSetName, "setup");
        strcpy_s(sci2.localizedActionSetName, "Setup");
        x.xrCreateActionSet(inst, &sci2, &set);
        auto action = [&](const char* name, XrActionType type, XrAction& out) {
            XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
            ci.actionType = type;
            strcpy_s(ci.actionName, name);
            strcpy_s(ci.localizedActionName, name);
            ci.countSubactionPaths = 2;
            ci.subactionPaths = hands;
            x.xrCreateAction(set, &ci, &out);
        };
        action("aim", XR_ACTION_TYPE_POSE_INPUT, aAim);
        action("select", XR_ACTION_TYPE_FLOAT_INPUT, aTrigger);
        struct Profile {
            const char *name, *trigger;
        };
        const Profile profiles[] = {
            {"/interaction_profiles/oculus/touch_controller", "trigger/value"},
            {"/interaction_profiles/valve/index_controller", "trigger/value"},
            {"/interaction_profiles/microsoft/motion_controller", "trigger/value"},
            {"/interaction_profiles/htc/vive_controller", "trigger/value"},
            {"/interaction_profiles/khr/simple_controller", "select/click"},
        };
        for (const Profile& pr : profiles) {
            std::vector<XrActionSuggestedBinding> b;
            for (int h = 0; h < 2; h++) {
                const std::string hand = h ? "/user/hand/right/input/" : "/user/hand/left/input/";
                b.push_back({aAim, path((hand + "aim/pose").c_str())});
                b.push_back({aTrigger, path((hand + pr.trigger).c_str())});
            }
            XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
            sb.interactionProfile = path(pr.name);
            sb.countSuggestedBindings = (uint32_t)b.size();
            sb.suggestedBindings = b.data();
            const XrResult br = x.xrSuggestInteractionProfileBindings(inst, &sb);
            slog("bindings for %s: %d", pr.name, (int)br);
        }
        XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        ai.countActionSets = 1;
        ai.actionSets = &set;
        slog("attach action set: %d", (int)x.xrAttachSessionActionSets(session, &ai));
        for (int h = 0; h < 2; h++) {
            XrActionSpaceCreateInfo ci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
            ci.action = aAim;
            ci.subactionPath = hands[h];
            ci.poseInActionSpace.orientation.w = 1;
            x.xrCreateActionSpace(session, &ci, &aimSpace[h]);
        }
    }
    int eye = 0, hand = 1;  // setting this eye, pointing with this hand's controller
    bool triggerWas[2] = {};

    XrViewConfigurationView vcv[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t n = 0;
    x.xrEnumerateViewConfigurationViews(inst, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, vcv);
    uint32_t nf = 0;
    x.xrEnumerateSwapchainFormats(session, 0, &nf, nullptr);
    std::vector<int64_t> formats(nf);
    x.xrEnumerateSwapchainFormats(session, nf, &nf, formats.data());
    int64_t fmt = 0;
    for (int64_t want : {(int64_t)DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, (int64_t)DXGI_FORMAT_B8G8R8A8_UNORM_SRGB})
        for (int64_t f : formats)
            if (!fmt && f == want) fmt = f;
    if (!fmt && !formats.empty()) fmt = formats[0];
    for (int e = 0; e < 2; e++) {
        vw[e] = vcv[e].recommendedImageRectWidth, vh[e] = vcv[e].recommendedImageRectHeight;
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        ci.format = fmt, ci.sampleCount = 1, ci.width = vw[e], ci.height = vh[e], ci.faceCount = 1;
        ci.arraySize = 1, ci.mipCount = 1;
        if (XR_FAILED(x.xrCreateSwapchain(session, &ci, &chains[e]))) {
            setStatus("The VR runtime wouldn't make the eye images.");
            cleanup();
            return;
        }
        uint32_t ni = 0;
        x.xrEnumerateSwapchainImages(chains[e], 0, &ni, nullptr);
        std::vector<XrSwapchainImageD3D11KHR> imgs(ni, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        x.xrEnumerateSwapchainImages(chains[e], ni, &ni, (XrSwapchainImageBaseHeader*)imgs.data());
        for (auto& im : imgs) {
            D3D11_RENDER_TARGET_VIEW_DESC rd{(DXGI_FORMAT)fmt, D3D11_RTV_DIMENSION_TEXTURE2D};
            ComPtr<ID3D11RenderTargetView> rtv;
            dev->CreateRenderTargetView(im.texture, &rd, &rtv);
            rtvs[e].push_back(rtv);
        }
    }
    setStatus("Waiting for the headset...");

    bool begun = false, exiting = false, requested = false;
    bool pointerSeen = false, onButton = false, buttonWas = false, headsetSaved = false;
    float pointerX = 0, pointerY = 0;
    while (!exiting) {
        if (g_stop && !requested) {
            requested = true;
            if (begun) x.xrRequestExitSession(session);
            else exiting = true;
        }
        XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
        while (x.xrPollEvent(inst, &ev) == XR_SUCCESS) {
            if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                auto st = ((XrEventDataSessionStateChanged&)ev).state;
                if (st == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                    bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    begun = XR_SUCCEEDED(x.xrBeginSession(session, &bi));
                    setStatus(begun ? "Left eye: close your right eye." : "The session didn't start.");
                    if (!begun) exiting = true;
                } else if (st == XR_SESSION_STATE_STOPPING) {
                    x.xrEndSession(session);
                    begun = false;
                    exiting = true;
                } else if (st == XR_SESSION_STATE_EXITING || st == XR_SESSION_STATE_LOSS_PENDING) {
                    exiting = true;
                }
            } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                exiting = true;
            }
            ev = {XR_TYPE_EVENT_DATA_BUFFER};
        }
        if (!begun) {
            Sleep(50);
            continue;
        }
        XrFrameState fs{XR_TYPE_FRAME_STATE};
        if (XR_FAILED(x.xrWaitFrame(session, nullptr, &fs))) break;
        x.xrBeginFrame(session, nullptr);
        XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
        vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        vli.displayTime = fs.predictedDisplayTime;
        vli.space = space;
        XrViewState vs2{XR_TYPE_VIEW_STATE};
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t nv = 0;
        const bool located = XR_SUCCEEDED(x.xrLocateViews(session, &vli, &vs2, 2, &nv, views)) && nv == 2 &&
                             (vs2.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
        // The headset's own view, in degrees: saved for the page's sliders and for DCS's picture size.
        float headset[2][4] = {};
        for (int e = 0; e < 2; e++) {
            const XrFovf& f = views[e].fov;
            const float k = 180.0f / 3.14159265f;
            headset[e][0] = -f.angleLeft * k, headset[e][1] = f.angleRight * k, headset[e][2] = f.angleUp * k,
            headset[e][3] = -f.angleDown * k;
        }
        if (located && !headsetSaved) {
            headsetSaved = true;
            fov::writeHeadsetView(headset);
            slog("headset view: left eye %.1f/%.1f/%.1f/%.1f, right eye %.1f/%.1f/%.1f/%.1f degrees", headset[0][0],
                 headset[0][1], headset[0][2], headset[0][3], headset[1][0], headset[1][1], headset[1][2], headset[1][3]);
        }
        Config edges;
        {
            std::lock_guard lock(g_mutex);
            edges = g_edges;
        }
        // The controllers.
        if (located) {
            XrActiveActionSet as{set, XR_NULL_PATH};
            XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
            si.countActiveActionSets = 1;
            si.activeActionSets = &as;
            x.xrSyncActions(session, &si);
            bool trig[2] = {};
            for (int h = 0; h < 2; h++) {
                XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
                gi.subactionPath = hands[h];
                gi.action = aTrigger;
                XrActionStateFloat f{XR_TYPE_ACTION_STATE_FLOAT};
                if (XR_SUCCEEDED(x.xrGetActionStateFloat(session, &gi, &f)) && f.isActive) trig[h] = f.currentState > 0.5f;
                if (trig[h] && !triggerWas[h]) hand = h;  // point with the hand that last pulled its trigger
                triggerWas[h] = trig[h];
            }
            // Where the pointer meets the active eye's view, 2 m out.
            XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
            const bool ok = aimSpace[hand] &&
                            XR_SUCCEEDED(x.xrLocateSpace(aimSpace[hand], space, fs.predictedDisplayTime, &loc)) &&
                            (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) &&
                            (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
            pointerSeen = false;
            if (ok) {
                const XrQuaternionf& q = loc.pose.orientation;
                const float fx = -(2 * (q.x * q.z + q.w * q.y)), fy = -(2 * (q.y * q.z - q.w * q.x)),
                            fz = -(1 - 2 * (q.x * q.x + q.y * q.y));
                const XrVector3f& e = views[eye].pose.position;
                const float dx = loc.pose.position.x + 2 * fx - e.x, dy = loc.pose.position.y + 2 * fy - e.y,
                            dz = loc.pose.position.z + 2 * fz - e.z;
                // Into the eye's own frame: the inverse of its orientation.
                const XrQuaternionf& r = views[eye].pose.orientation;
                const float m[3][3] = {
                    {1 - 2 * (r.y * r.y + r.z * r.z), 2 * (r.x * r.y - r.w * r.z), 2 * (r.x * r.z + r.w * r.y)},
                    {2 * (r.x * r.y + r.w * r.z), 1 - 2 * (r.x * r.x + r.z * r.z), 2 * (r.y * r.z - r.w * r.x)},
                    {2 * (r.x * r.z - r.w * r.y), 2 * (r.y * r.z + r.w * r.x), 1 - 2 * (r.x * r.x + r.y * r.y)}};
                const float vx = m[0][0] * dx + m[1][0] * dy + m[2][0] * dz;
                const float vy = m[0][1] * dx + m[1][1] * dy + m[2][1] * dz;
                const float vz = m[0][2] * dx + m[1][2] * dy + m[2][2] * dz;
                if (vz < -0.05f) {
                    pointerX = vx / -vz, pointerY = vy / -vz;
                    pointerSeen = true;
                }
            }
            const float bx = eye ? kSideX : -kSideX;
            onButton = pointerSeen && std::hypot(pointerX - bx, pointerY - kButtonY) < kButtonR;
            if (onButton && trig[hand] && !buttonWas) {
                if (eye == 0) {
                    eye = 1;
                    setStatus("Left eye done. Right eye: close your left eye.");
                } else {
                    {
                        std::lock_guard lock(g_mutex);
                        g_finished = true;
                    }
                    setStatus("Both eyes done.");
                    if (!requested) {
                        requested = true;
                        x.xrRequestExitSession(session);
                    }
                }
            }
            buttonWas = trig[hand];
            // Each eye's label, redrawn when its size changes.
            for (int e = 0; e < 2; e++) {
                char line[64];
                // Degrees, and the share of the headset's own view as tangents (as Virtual Desktop gives it).
                auto tn = [&](int k, bool own) {
                    return std::tan((own ? headset[e][k] : fov::edge(edges, headset, e, k)) * 3.14159265f / 180.0f);
                };
                const float pw = 100 * (tn(0, false) + tn(1, false)) / (tn(0, true) + tn(1, true));
                const float ph = 100 * (tn(2, false) + tn(3, false)) / (tn(2, true) + tn(3, true));
                snprintf(line, sizeof(line), "%.1f\xC2\xB0 \xC3\x97 %.1f\xC2\xB0\n%.0f%% \xC3\x97 %.0f%%",
                         fov::edge(edges, headset, e, 0) + fov::edge(edges, headset, e, 1),
                         fov::edge(edges, headset, e, 2) + fov::edge(edges, headset, e, 3), pw, ph);
                if (shown[e] == line) continue;
                shown[e] = line;
                std::vector<uint8_t> pix;
                drawLabel(line, pix);
                if (textTex[e] && !pix.empty()) ctx->UpdateSubresource(textTex[e].Get(), 0, nullptr, pix.data(), kTextW, 0);
            }
        }
        XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                  {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
        XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        const XrCompositionLayerBaseHeader* layers[] = {(XrCompositionLayerBaseHeader*)&layer};
        XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
        fei.displayTime = fs.predictedDisplayTime;
        fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        if (fs.shouldRender && located) {
            for (int e = 0; e < 2; e++) {
                uint32_t idx = 0;
                x.xrAcquireSwapchainImage(chains[e], nullptr, &idx);
                XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                wi.timeout = XR_INFINITE_DURATION;
                x.xrWaitSwapchainImage(chains[e], &wi);
                const XrFovf& f = views[e].fov;
                const XrQuaternionf& q = views[e].pose.orientation;
                Params p{};
                p.tan[0] = std::tan(f.angleLeft), p.tan[1] = std::tan(f.angleRight);
                p.tan[2] = std::tan(f.angleUp), p.tan[3] = std::tan(f.angleDown);
                const float m[3][3] = {
                    {1 - 2 * (q.y * q.y + q.z * q.z), 2 * (q.x * q.y - q.w * q.z), 2 * (q.x * q.z + q.w * q.y)},
                    {2 * (q.x * q.y + q.w * q.z), 1 - 2 * (q.x * q.x + q.z * q.z), 2 * (q.y * q.z - q.w * q.x)},
                    {2 * (q.x * q.z - q.w * q.y), 2 * (q.y * q.z + q.w * q.x), 1 - 2 * (q.x * q.x + q.y * q.y)}};
                for (int i = 0; i < 3; i++)
                    for (int j = 0; j < 3; j++) p.row[i][j] = m[i][j];
                p.view[0] = (float)vw[e], p.view[1] = (float)vh[e], p.view[2] = edges.fovSmear;
                p.blurs[0] = edges.fovSmearInside, p.blurs[1] = edges.fovSmearBlur / 100, p.blurs[2] = edges.fovSmearBlurEnd / 100;
                p.blurs[3] = edges.fovSmearColour ? 1.0f : 0.0f;
                for (int k = 0; k < 4; k++)
                    p.edges[k] = std::tan(fov::edge(edges, headset, e, k) * 3.14159265f / 180.0f) * (k == 0 || k == 3 ? -1 : 1);
                p.pointer[0] = pointerX, p.pointer[1] = pointerY, p.pointer[2] = pointerSeen && e == eye ? 1.0f : 0.0f;
                p.pointer[3] = e == eye ? 1.0f : 0.0f;
                const float side = e ? kSideX : -kSideX;
                p.button[0] = side, p.button[1] = kButtonY, p.button[2] = kButtonR, p.button[3] = onButton ? 1.0f : 0.0f;
                p.label[0] = side, p.label[1] = kLabelY, p.label[2] = kLabelW, p.label[3] = kLabelH;
                ctx->UpdateSubresource(cb.Get(), 0, nullptr, &p, 0, 0);
                ID3D11RenderTargetView* rtv = rtvs[e][idx].Get();
                D3D11_VIEWPORT vp{0, 0, (float)vw[e], (float)vh[e], 0, 1};
                ctx->OMSetRenderTargets(1, &rtv, nullptr);
                ctx->RSSetViewports(1, &vp);
                ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                ctx->IASetInputLayout(nullptr);
                ctx->VSSetShader(vs.Get(), nullptr, 0);
                ctx->PSSetShader(ps.Get(), nullptr, 0);
                ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
                ID3D11ShaderResourceView* srvs[2] = {textSrv[e].Get(), chartSrv.Get()};
                ctx->PSSetShaderResources(0, 2, srvs);
                ID3D11SamplerState* samplers[2] = {sampler.Get(), anisoSampler.Get()};
                ctx->PSSetSamplers(0, 2, samplers);
                // Geometry foveation: the mask for this eye's whole view, rebuilt when it changes.
                bool fove = false;
                if (vrsOk && edges.vrs) {
                    const int T = NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH;
                    const int tw = int(vw[e] + T - 1) / T, th = int(vh[e] + T - 1) / T;
                    MaskGeometry geo;
                    for (int ee = 0; ee < 2; ee++) {
                        const XrFovf& ff = views[ee].fov;
                        geo.tan[ee][0] = std::tan(ff.angleLeft), geo.tan[ee][1] = std::tan(ff.angleRight);
                        geo.tan[ee][2] = std::tan(ff.angleUp), geo.tan[ee][3] = std::tan(ff.angleDown);
                    }
                    const XrVector3f &a0 = views[0].pose.position, &a1 = views[1].pose.position;
                    const float ipd = std::sqrt((a1.x - a0.x) * (a1.x - a0.x) + (a1.y - a0.y) * (a1.y - a0.y) +
                                                (a1.z - a0.z) * (a1.z - a0.z));
                    if (ipd > 0.04f && ipd < 0.09f) geo.ipd = ipd;
                    std::vector<uint8_t> px;
                    buildMask(edges, geo, px, tw, th, (int)vw[e], (int)vh[e], e);
                    if (!maskTex[e]) {
                        D3D11_TEXTURE2D_DESC td{(UINT)tw, (UINT)th, 1, 1, DXGI_FORMAT_R8_UINT, {1, 0}, D3D11_USAGE_DEFAULT,
                                                D3D11_BIND_SHADER_RESOURCE};
                        dev->CreateTexture2D(&td, nullptr, &maskTex[e]);
                        if (maskTex[e]) {
                            NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC d = {};
                            d.version = NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC_VER;
                            d.Format = DXGI_FORMAT_R8_UINT;
                            d.ViewDimension = NV_SRRV_DIMENSION_TEXTURE2D;
                            if (NvAPI_D3D11_CreateShadingRateResourceView(dev.Get(), maskTex[e].Get(), &d, &maskSrrv[e]) != NVAPI_OK)
                                maskSrrv[e] = nullptr;
                        }
                    }
                    if (maskSrrv[e] && px != maskShown[e]) {
                        ctx->UpdateSubresource(maskTex[e].Get(), 0, nullptr, px.data(), (UINT)tw, 0);
                        maskShown[e] = px;
                    }
                    fove = maskSrrv[e] != nullptr;
                }
                if (fove) {
                    static const NV_PIXEL_SHADING_RATE kNvRates[kRateCount] = {
                        NV_PIXEL_X1_PER_RASTER_PIXEL,      NV_PIXEL_X1_PER_2X1_RASTER_PIXELS, NV_PIXEL_X1_PER_1X2_RASTER_PIXELS,
                        NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_4X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X4_RASTER_PIXELS,
                        NV_PIXEL_X1_PER_4X4_RASTER_PIXELS};
                    NvAPI_D3D11_RSSetShadingRateResourceView(ctx.Get(), maskSrrv[e]);
                    NV_D3D11_VIEWPORT_SHADING_RATE_DESC vps[1] = {};
                    vps[0].enableVariablePixelShadingRate = true;
                    for (int i = 0; i < NV_MAX_PIXEL_SHADING_RATES; i++)
                        vps[0].shadingRateTable[i] = i < kRateCount ? kNvRates[i] : NV_PIXEL_X1_PER_RASTER_PIXEL;
                    NV_D3D11_VIEWPORTS_SHADING_RATE_DESC desc = {};
                    desc.version = NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_VER;
                    desc.numViewports = 1;
                    desc.pViewports = vps;
                    NvAPI_D3D11_RSSetViewportsPixelShadingRates(ctx.Get(), &desc);
                }
                ctx->Draw(3, 0);
                if (fove) {
                    NV_D3D11_VIEWPORTS_SHADING_RATE_DESC desc = {};
                    desc.version = NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_VER;
                    desc.numViewports = 0;  // off again
                    NvAPI_D3D11_RSSetViewportsPixelShadingRates(ctx.Get(), &desc);
                }
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
                x.xrReleaseSwapchainImage(chains[e], nullptr);
                // The headset gets only the part inside the edges plus the smear band, as it does
                // from DCS, with that part's own field of view; past it, it shows black.
                const float sm = edges.fovSmear * 3.14159265f / 180.0f;
                const float wantL = std::tan(std::max(std::atan(p.edges[0]) - sm, f.angleLeft));
                const float wantR = std::tan(std::min(std::atan(p.edges[1]) + sm, f.angleRight));
                const float wantU = std::tan(std::min(std::atan(p.edges[2]) + sm, f.angleUp));
                const float wantD = std::tan(std::max(std::atan(p.edges[3]) - sm, f.angleDown));
                const float pxX = vw[e] / (p.tan[1] - p.tan[0]), pxY = vh[e] / (p.tan[2] - p.tan[3]);  // per tangent
                const int x0 = std::clamp((int)std::floor((wantL - p.tan[0]) * pxX), 0, (int)vw[e] - 16);
                const int x1 = std::clamp((int)std::ceil((wantR - p.tan[0]) * pxX), x0 + 16, (int)vw[e]);
                const int y0 = std::clamp((int)std::floor((p.tan[2] - wantU) * pxY), 0, (int)vh[e] - 16);
                const int y1 = std::clamp((int)std::ceil((p.tan[2] - wantD) * pxY), y0 + 16, (int)vh[e]);
                pv[e].pose = views[e].pose;
                pv[e].fov = {std::atan(p.tan[0] + x0 / pxX), std::atan(p.tan[0] + x1 / pxX),
                             std::atan(p.tan[2] - y0 / pxY), std::atan(p.tan[2] - y1 / pxY)};
                pv[e].subImage.swapchain = chains[e];
                pv[e].subImage.imageRect = {{x0, y0}, {x1 - x0, y1 - y0}};
            }
            layer.space = space;
            layer.viewCount = 2;
            layer.views = pv;
            fei.layerCount = 1;
            fei.layers = layers;
        }
        x.xrEndFrame(session, &fei);
    }
    cleanup();
    setStatus("Closed.");
}

}  // namespace

bool start() {
    if (g_running.exchange(true)) return false;
    {
        std::lock_guard lock(g_mutex);
        g_finished = false;
    }
    if (!g_log) _wfopen_s(&g_log, (dataDir() + L"\\setup.log").c_str(), L"w");
    if (g_thread.joinable()) g_thread.join();
    g_stop = false;
    setStatus("Starting...");
    g_thread = std::thread([] {
        run();
        g_running = false;
    });
    return true;
}

void stop() { g_stop = true; }

void setEdges(const Config& c) {
    std::lock_guard lock(g_mutex);
    g_edges = c;
}

bool takeFinished() {
    std::lock_guard lock(g_mutex);
    const bool f = g_finished;
    g_finished = false;
    return f;
}

bool running() { return g_running; }

void shutdown() {
    g_stop = true;
    if (g_thread.joinable()) g_thread.join();
}

std::string status() {
    std::lock_guard lock(g_mutex);
    return g_status;
}

}  // namespace bitxr::vrsetup
