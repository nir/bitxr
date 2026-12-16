#include "stats_panel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "log.h"

namespace bitxr {
namespace {

constexpr size_t kFrames = 200;      // frame times and the frame rate: the last 200 frames
constexpr uint64_t kLoadMs = 3000;  // GPU load: the last 3 s
constexpr uint64_t kStatusMs = 250, kTextMs = 500;
constexpr float kWidth = 0.328f;  // metres (about 16 degrees)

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
    m_quad.setInstance(instance, gipa);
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
        m_quad.retry();
        clear();
        if (!m_on) {
            m_quad.destroy();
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
    constexpr COLORREF kInk = Board::kInk, kSoft = RGB(160, 172, 180), kGood = RGB(120, 220, 150),
                       kWarn = RGB(255, 190, 90), kAlert = RGB(255, 120, 110);
    Board board(kW, kH);
    HDC dc = board.dc();
    if (!dc) return board.finish(0, kW, px);
    HFONT big = Board::font(58, FW_SEMIBOLD), mid = Board::font(27, FW_SEMIBOLD), soft = Board::font(23, FW_NORMAL);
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
        // Capped, so that a pause such as loading a mission can't run one column into the next.
        if (t.warm) snprintf(s, sizeof(s), "%.1f", std::min(t.frame[i], 199.9));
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
         : st.stepDown    ? (st.perfForce ? "Performance (forced)" : "Adaptive: Performance")
         : !st.effects    ? "Full detail"
         : st.adaptive    ? "Adaptive: Normal"
                          : "Foveated");
    if (st.pacingWait >= 0) snprintf(s, sizeof(s), "On, %.1f ms wait", st.pacingWait);
    else strcpy_s(s, "Off");
    line(268, "Pacing", st.pacingWait >= 0 ? kGood : kSoft, s);
    put(soft, kSoft, 28, 314, TA_LEFT, "BitXR " BITXR_VERSION);

    SelectObject(dc, oldFont);
    for (HFONT o : {big, mid, soft}) DeleteObject(o);
    board.finish(0, kW, px);
}

// ------------------------------------------------------------ OpenXR

const XrCompositionLayerBaseHeader* StatsPanel::layer(XrSession session, ID3D11DeviceContext* imm) {
    if (!m_on || !imm || !m_quad.create(session)) return nullptr;
    std::vector<uint32_t> px;
    {
        std::lock_guard lock(m_wm);
        if (m_havePx || m_quad.pending()) px = m_px;
        m_havePx = false;
    }
    if (!px.empty()) m_quad.upload(imm, px);
    return m_quad.at(m_xDeg, m_yDeg, kWidth * m_scale);
}

void StatsPanel::sessionOver() {
    m_quad.destroy();
    m_quad.retry();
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
