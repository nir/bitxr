#include "stats_panel.h"

#include <dxgiformat.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <openxr/openxr_platform.h>

#include "log.h"

namespace bitxr {
namespace {

constexpr size_t kFrames = 200;      // frame times and the frame rate: the last 200 frames
constexpr uint64_t kLoadMs = 3000;  // GPU load: the last 3 s
constexpr uint64_t kStatusMs = 250, kTextMs = 500;
constexpr float kDistance = 1.2f;     // metres
constexpr float kWidth = 0.328f;      // metres at kDistance (about 16 degrees)

double pct(std::vector<float>& v, double p) {
    if (v.empty()) return 0;
    const size_t k = std::min(v.size() - 1, (size_t)std::lround(p * double(v.size() - 1)));
    std::nth_element(v.begin(), v.begin() + k, v.end());
    return v[k];
}

}  // namespace

StatsPanel& StatsPanel::get() {
    static StatsPanel* p = new StatsPanel;  // never destroyed: its thread may outlive static destructors
    return *p;
}

void StatsPanel::setInstance(XrInstance instance, PFN_xrGetInstanceProcAddr gipa) {
    m_instance = instance;
    m_gipa = gipa;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    m_freq = f.QuadPart;
}

void StatsPanel::configure(const Config& c) {
    m_xDeg = c.panelXDeg;
    m_yDeg = c.panelYDeg;
    m_scale = c.panelScale;
    if (c.panelShow != m_on) {
        logf("panel: %s", c.panelShow ? "on" : "off");
        m_on = c.panelShow;
        m_failed = false;
        clear();
        if (!m_on) {
            destroy();
            shutdown();
        }
    }
}

void StatsPanel::clear() {
    m_frames.clear();
    m_load.clear();
    m_lastEnd = 0;
}

// ------------------------------------------------------------ measuring

bool StatsPanel::onEnd() {
    if (!m_on) return false;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    if (m_lastEnd) m_frames.push_back(float(double(q.QuadPart - m_lastEnd) * 1000.0 / double(m_freq)));
    m_lastEnd = q.QuadPart;
    while (m_frames.size() > kFrames) m_frames.pop_front();
    const uint64_t now = GetTickCount64();
    if (now - m_lastStatus < kStatusMs) return false;
    m_lastStatus = now;
    return true;
}

void StatsPanel::onStatus(const Status& st) {
    if (!m_on) return;
    const uint64_t now = GetTickCount64();
    if (st.gpuLoad >= 0) m_load.push_back({now, (float)st.gpuLoad});
    while (!m_load.empty() && now - m_load.front().at > kLoadMs) m_load.pop_front();
    if (now - m_lastText < kTextMs) return;
    m_lastText = now;

    Text t;
    t.st = st;
    std::vector<float> v(m_frames.begin(), m_frames.end());
    double sum = 0;
    for (float f : v) sum += f;
    t.warm = v.size() >= 20;
    t.fps = sum > 0 ? double(v.size()) * 1000.0 / sum : 0;
    t.frame[0] = pct(v, 0.50);
    t.frame[1] = pct(v, 0.95);
    t.frame[2] = pct(v, 1.00);
    t.haveLoad = !m_load.empty();
    if (t.haveLoad) {
        double s = 0;
        for (auto& p : m_load) s += p.v;
        t.load = s / double(m_load.size());
    }
    {
        std::lock_guard lock(m_wm);
        m_text = t;
        m_haveText = true;
        if (!m_thread.joinable()) {
            m_stop = false;
            m_thread = std::thread([this] { worker(); });
        }
    }
    m_cv.notify_one();
}

// ------------------------------------------------------------ drawing (worker)

void StatsPanel::worker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::vector<uint32_t> px;
    for (;;) {
        Text t;
        {
            std::unique_lock lock(m_wm);
            m_cv.wait(lock, [this] { return m_stop || m_haveText; });
            if (m_stop) return;
            t = m_text;
            m_haveText = false;
        }
        draw(t, px);
        std::lock_guard lock(m_wm);
        m_px.swap(px);
        m_havePx = true;
    }
}

void StatsPanel::draw(const Text& t, std::vector<uint32_t>& px) {
    constexpr float kAlpha = 0.80f;
    constexpr COLORREF kBack = RGB(16, 20, 24), kInk = RGB(240, 244, 246), kSoft = RGB(160, 172, 180),
                       kGood = RGB(120, 220, 150), kWarn = RGB(255, 190, 90), kAlert = RGB(255, 120, 110);
    px.assign((size_t)kW * kH, 0);

    HDC dc = CreateCompatibleDC(nullptr);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kW;
    bi.bmiHeader.biHeight = -kH;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!bmp) {
        if (dc) DeleteDC(dc);
        return;
    }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    auto font = [](int h, int weight) {
        return CreateFontW(-h, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    };
    HFONT big = font(58, FW_SEMIBOLD), mid = font(27, FW_SEMIBOLD), soft = font(23, FW_NORMAL);
    const RECT all = {0, 0, kW, kH};
    HBRUSH back = CreateSolidBrush(kBack);
    FillRect(dc, &all, back);
    DeleteObject(back);
    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ oldFont = SelectObject(dc, big);
    auto put = [&](HFONT f, COLORREF c, int x, int y, UINT align, const char* s) {
        SelectObject(dc, f);
        SetTextColor(dc, c);
        SetTextAlign(dc, align | TA_BASELINE);
        TextOutA(dc, x, y, s, (int)strlen(s));
    };
    auto widthOf = [&](HFONT f, const char* s) {
        SelectObject(dc, f);
        SIZE sz = {};
        GetTextExtentPoint32A(dc, s, (int)strlen(s), &sz);
        return (int)sz.cx;
    };
    char s[96];

    // The two numbers that matter, large.
    if (t.warm) snprintf(s, sizeof(s), "%.0f", t.fps);
    else strcpy_s(s, "...");
    put(big, kInk, 28, 70, TA_LEFT, s);
    put(mid, kSoft, 28 + widthOf(big, s) + 10, 70, TA_LEFT, "fps");
    if (t.haveLoad) snprintf(s, sizeof(s), "%.0f%%", t.load);
    else strcpy_s(s, "...");
    put(big, !t.haveLoad ? kInk : t.load >= 94 ? kAlert : t.load >= 85 ? kWarn : kGood, kW - 28, 70, TA_RIGHT, s);
    put(mid, kSoft, kW - 28 - widthOf(big, s) - 12, 70, TA_RIGHT, "GPU load");

    // Frame times: the middle one, the slowest 5%, and the slowest of all.
    const int col[3] = {308, 392, 472};
    const char* head[3] = {"p50", "p95", "max"};
    put(mid, kInk, 28, 122, TA_LEFT, "Frame Times");
    put(soft, kSoft, 28, 156, TA_LEFT, "last 200 frames (ms)");
    for (int i = 0; i < 3; i++) {
        put(soft, kSoft, col[i], 122, TA_RIGHT, head[i]);
        if (t.warm) snprintf(s, sizeof(s), "%.1f", t.frame[i]);
        else strcpy_s(s, "-");
        put(mid, kInk, col[i], 156, TA_RIGHT, s);
    }

    // What BitXR is doing.
    const Status& st = t.st;
    auto line = [&](int y, const char* name, COLORREF c, const char* value) {
        put(soft, kSoft, 28, y, TA_LEFT, name);
        put(soft, c, kW - 28, y, TA_RIGHT, value);
    };
    line(204, "Geometry", st.geometry ? kGood : kSoft, st.geometry ? "Foveated" : "Full detail");
    line(236, "SSAO and water",
         st.ssaoOff || st.ssaoSkipped ? kAlert : st.stepDown ? kWarn : st.effects ? kGood : kSoft,
         st.ssaoOff       ? "SSAO off"
         : st.ssaoSkipped ? "Adaptive: SSAO off"
         : st.stepDown    ? "Adaptive: Performance"
         : !st.effects    ? "Full detail"
         : st.adaptive    ? "Adaptive: Normal"
                          : "Foveated");
    if (st.pacingWait >= 0) snprintf(s, sizeof(s), "On, %.1f ms wait", st.pacingWait);
    else strcpy_s(s, "Off");
    line(268, "Pacing", st.pacingWait >= 0 ? kGood : kSoft, s);
    put(soft, kSoft, 28, 314, TA_LEFT, "BitXR " BITXR_VERSION);

    GdiFlush();

    // GDI leaves no alpha. The board is see-through and the text isn't: how far
    // a pixel is from the board's colour decides. Premultiplied in linear light,
    // since the swapchain is sRGB.
    float lin[256];
    for (int i = 0; i < 256; i++) lin[i] = std::pow(float(i) / 255.0f, 2.2f);
    auto srgb = [](float v) { return (uint32_t)std::lround(255.0f * std::pow(std::clamp(v, 0.0f, 1.0f), 1 / 2.2f)); };
    const int br = kBack & 255, bg = (kBack >> 8) & 255, bb = (kBack >> 16) & 255;
    const uint32_t backPx = uint32_t(br << 16 | bg << 8 | bb);
    auto pack = [&](uint32_t c, float a) {
        return srgb(lin[(c >> 16) & 255] * a) | (srgb(lin[(c >> 8) & 255] * a) << 8) | (srgb(lin[c & 255] * a) << 16) |
               ((uint32_t)std::lround(a * 255) << 24);
    };
    const uint32_t boardPx = pack(backPx, kAlpha);
    const auto* src = (const uint32_t*)bits;
    for (int y = 0; y < kH; y++)
        for (int x = 0; x < kW; x++) {
            // Rounded corners.
            const int dx = std::max({18 - x, x - (kW - 19), 0}), dy = std::max({18 - y, y - (kH - 19), 0});
            if (dx * dx + dy * dy > 18 * 18) continue;
            const uint32_t c = src[(size_t)y * kW + x] & 0xffffffu;
            uint32_t& out = px[(size_t)y * kW + x];
            if (c == backPx) {
                out = boardPx;
                continue;
            }
            const int diff = std::max({int((c >> 16) & 255) - br, int((c >> 8) & 255) - bg, int(c & 255) - bb, 0});
            out = pack(c, kAlpha + (1 - kAlpha) * std::min(1.0f, float(diff) / 120.0f));
        }
    SelectObject(dc, oldFont);
    SelectObject(dc, oldBmp);
    for (HGDIOBJ o : {(HGDIOBJ)big, (HGDIOBJ)mid, (HGDIOBJ)soft, (HGDIOBJ)bmp}) DeleteObject(o);
    DeleteDC(dc);
}

// ------------------------------------------------------------ OpenXR

#define PANEL_XR(fn)         \
    PFN_xr##fn fn = nullptr; \
    if (m_gipa) m_gipa(m_instance, "xr" #fn, reinterpret_cast<PFN_xrVoidFunction*>(&fn))

bool StatsPanel::create(XrSession session) {
    if (m_failed) return false;
    if (m_chain != XR_NULL_HANDLE && m_session == session) return true;
    destroy();
    m_failed = true;  // until everything below worked
    PANEL_XR(EnumerateSwapchainFormats);
    PANEL_XR(CreateSwapchain);
    PANEL_XR(EnumerateSwapchainImages);
    PANEL_XR(CreateReferenceSpace);
    if (!EnumerateSwapchainFormats || !CreateSwapchain || !EnumerateSwapchainImages || !CreateReferenceSpace) {
        logf("panel: the runtime is missing a call it needs; no panel");
        return false;
    }
    uint32_t n = 0;
    EnumerateSwapchainFormats(session, 0, &n, nullptr);
    std::vector<int64_t> formats(n);
    if (n) EnumerateSwapchainFormats(session, n, &n, formats.data());
    int64_t format = 0;
    for (int64_t want : {(int64_t)DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, (int64_t)DXGI_FORMAT_B8G8R8A8_UNORM_SRGB})
        if (!format && std::find(formats.begin(), formats.end(), want) != formats.end()) format = want;
    if (!format) {
        logf("panel: no 8-bit sRGB swapchain format; no panel");
        return false;
    }
    m_bgra = format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;

    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                    XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = format;
    ci.sampleCount = ci.faceCount = ci.arraySize = ci.mipCount = 1;
    ci.width = kW;
    ci.height = kH;
    XrResult res = CreateSwapchain(session, &ci, &m_chain);
    if (XR_FAILED(res)) {
        logf("panel: xrCreateSwapchain failed (%d); no panel", res);
        m_chain = XR_NULL_HANDLE;
        return false;
    }
    m_session = session;
    XrReferenceSpaceCreateInfo si{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    si.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    si.poseInReferenceSpace.orientation.w = 1;
    res = CreateReferenceSpace(session, &si, &m_space);
    if (XR_FAILED(res)) {
        logf("panel: xrCreateReferenceSpace failed (%d); no panel", res);
        m_space = XR_NULL_HANDLE;
        destroy();
        return false;
    }
    n = 0;
    EnumerateSwapchainImages(m_chain, 0, &n, nullptr);
    std::vector<XrSwapchainImageD3D11KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (n) EnumerateSwapchainImages(m_chain, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
    for (auto& i : imgs) m_images.push_back(i.texture);
    if (m_images.empty()) {
        logf("panel: its swapchain has no images; no panel");
        destroy();
        return false;
    }
    m_failed = false;
    logf("panel: %dx%d, %u images, format %lld", kW, kH, n, (long long)format);
    return true;
}

void StatsPanel::destroy() {
    if (m_chain != XR_NULL_HANDLE) {
        PANEL_XR(DestroySwapchain);
        if (DestroySwapchain) DestroySwapchain(m_chain);
    }
    if (m_space != XR_NULL_HANDLE) {
        PANEL_XR(DestroySpace);
        if (DestroySpace) DestroySpace(m_space);
    }
    m_chain = XR_NULL_HANDLE;
    m_space = XR_NULL_HANDLE;
    m_session = XR_NULL_HANDLE;
    m_images.clear();
    m_acquired = -1;
    m_haveImage = false;
}

const XrCompositionLayerBaseHeader* StatsPanel::layer(XrSession session, ID3D11DeviceContext* imm) {
    if (!m_on || !imm || !create(session)) return nullptr;
    std::vector<uint32_t> px;
    {
        std::lock_guard lock(m_wm);
        if (m_havePx || m_acquired >= 0) px = m_px;
        m_havePx = false;
    }
    if (px.size() == (size_t)kW * kH) {
        PANEL_XR(AcquireSwapchainImage);
        PANEL_XR(WaitSwapchainImage);
        PANEL_XR(ReleaseSwapchainImage);
        if (!AcquireSwapchainImage || !WaitSwapchainImage || !ReleaseSwapchainImage) return nullptr;
        if (m_acquired < 0) {
            uint32_t i = 0;
            if (XR_SUCCEEDED(AcquireSwapchainImage(m_chain, nullptr, &i)) && i < m_images.size()) m_acquired = (int)i;
        }
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};  // timeout 0: never holds up the frame
        if (m_acquired >= 0 && WaitSwapchainImage(m_chain, &wi) == XR_SUCCESS) {
            if (m_bgra)
                for (auto& p : px) p = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
            imm->UpdateSubresource(m_images[m_acquired], 0, nullptr, px.data(), kW * 4, 0);
            if (XR_SUCCEEDED(ReleaseSwapchainImage(m_chain, nullptr))) m_haveImage = true;
            m_acquired = -1;
        }
    }
    if (!m_haveImage) return nullptr;

    // On a sphere around the head, turned to face it.
    const float rad = 3.14159265f / 180.0f;
    const float yaw = -m_xDeg * rad, pitch = m_yDeg * rad;
    const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    m_quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    m_quad.space = m_space;
    m_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    m_quad.subImage.swapchain = m_chain;
    m_quad.subImage.imageRect = {{0, 0}, {kW, kH}};
    m_quad.subImage.imageArrayIndex = 0;
    m_quad.pose.orientation = {cy * sp, sy * cp, -sy * sp, cy * cp};
    m_quad.pose.position = {-std::sin(yaw) * std::cos(pitch) * kDistance, std::sin(pitch) * kDistance,
                            -std::cos(yaw) * std::cos(pitch) * kDistance};
    m_quad.size = {kWidth * m_scale, kWidth * m_scale * float(kH) / float(kW)};
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&m_quad);
}

void StatsPanel::refused(XrResult res) {
    logf("panel: the runtime refused a frame with the panel (%d); no panel in this session", res);
    destroy();
    m_failed = true;
}

void StatsPanel::sessionOver() {
    destroy();
    m_failed = false;
    clear();
}

void StatsPanel::shutdown() {
    {
        std::lock_guard lock(m_wm);
        m_stop = true;
    }
    m_cv.notify_one();
    if (m_thread.joinable()) m_thread.join();
    std::lock_guard lock(m_wm);
    m_haveText = m_havePx = false;
}

}  // namespace bitxr
