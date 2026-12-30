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
constexpr uint64_t kMemLogMs = 10000, kMovingLogMs = 2000;
constexpr uint64_t kWarnFadeMs = 5000;  // how long it takes to fade once it is over, so a short burst isn't missed
constexpr double kSwapShowMB = 100;  // swapping shows once this much was moved out in 30 s
constexpr double kEvictShowMBs = 50;  // evicting: from this speed, where slow frames came with it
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
    m_memory = c.panelMemory;
    if (c.panelLatencyMinusHalf != m_minusHalf) m_latency.clear();
    m_minusHalf = c.panelLatencyMinusHalf;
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
    m_latency.clear();
    m_load.clear();
    m_lastEnd = 0;
}

// ------------------------------------------------------------ measuring

void StatsPanel::onWait(double msToDisplay, double periodMs) {
    if (!m_on || msToDisplay <= 0) return;  // due before a pause (loading): says nothing
    m_latency.push_back(float(msToDisplay - (m_minusHalf ? periodMs / 2 : 0)));
    while (m_latency.size() > kFrames) m_latency.pop_front();
}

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
    t.memory = m_memory;
    t.fps = sum > 0 ? double(v.size()) * 1000.0 / sum : 0;
    t.frame[0] = pct(v, 0.50);
    t.frame[1] = pct(v, 0.95);
    t.frame[2] = pct(v, 1.00);
    t.haveLatency = m_latency.size() >= 20;
    if (t.haveLatency) {
        double l = 0;
        for (float f : m_latency) l += f;
        t.latency = l / double(m_latency.size());
    }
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

void StatsPanel::Warning::update(bool counts, double speed, uint64_t now) {
    if (counts) at = now, mbs = speed;
    strength = at ? std::max(0.0, 1.0 - double(now - at) / double(kWarnFadeMs)) : 0;
}

void StatsPanel::worker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::vector<uint32_t> px;
    MemInfo info;
    Warning swap, evict;
    uint64_t lastLog = GetTickCount64();
    for (;;) {
        Text t;
        {
            std::unique_lock lock(m_wm);
            m_cv.wait(lock, [this] { return m_stop || m_haveText; });
            if (m_stop) return;
            t = m_text;
            m_haveText = false;
        }
        MemInfo::Reading mem;
        if (t.memory) {
            mem = info.read();
            const uint64_t now = GetTickCount64();
            swap.update(mem.swapMB >= kSwapShowMB && mem.swapMBs >= 1, mem.swapMBs, now);
            evict.update(mem.evictMBs >= kEvictShowMBs, mem.evictMBs, now);
            // More often while something moves, for comparing with the frame times.
            if (now - lastLog >= (swap.at == now || evict.at == now ? kMovingLogMs : kMemLogMs)) {
                lastLog = now;
                logf("memory: RAM %.1f of %.1f GB; DCS %.1f in RAM of %.1f GB; GPU %.1f of %.1f GB; swapping %.1f MB/s, %.0f MB in 30 s; DCS uses %.1f of a %.1f GB GPU budget; evicting %.0f MB/s, %.0f MB in 30 s; slowest frame %.1f ms",
                     mem.ramUsed, mem.ramTotal, mem.appInRam, mem.appTotal, mem.gpuUsed, mem.gpuTotal, mem.swapMBs, mem.swapMB,
                     mem.gpuUse, mem.gpuBudget, mem.evictMBs, mem.evictMB, t.frame[2]);
            }
        } else {
            info.restart();
            swap = evict = {};
        }
        draw(t, mem, swap, evict, px);
        std::lock_guard lock(m_wm);
        m_px.swap(px);
        m_pxH = t.memory ? kTallH : kH;
        m_havePx = true;
    }
}

void StatsPanel::draw(const Text& t, const MemInfo::Reading& mem, const Warning& swap, const Warning& evict,
                      std::vector<uint32_t>& px) {
    constexpr COLORREF kInk = Board::kInk, kSoft = RGB(160, 172, 180), kGood = RGB(120, 220, 150),
                       kWarn = RGB(255, 190, 90), kAlert = RGB(255, 120, 110);
    const int height = t.memory ? kTallH : kH;
    Board board(kW, height);
    auto finish = [&] {
        board.finish(0, kW, px);
        px.resize((size_t)kW * kTallH, 0);  // the swapchain's size; HeadQuad shows only the board
    };
    HDC dc = board.dc();
    if (!dc) return finish();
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

    // From xrWaitFrame's return to the predicted display time, on average. "-" when the runtime can't convert its times.
    if (t.haveLatency) snprintf(s, sizeof(s), "%.1f ms", std::clamp(t.latency, -999.9, 999.9));
    else strcpy_s(s, "-");
    put(soft, kSoft, 28, 110, TA_LEFT, "Latency (200 frames)");
    put(mid, kInk, kW - 28, 110, TA_RIGHT, s);

    // Frame times: the middle one, the slowest 5%, and the slowest of all.
    const int col[3] = {308, 392, 472};
    const char* head[3] = {"p50", "p95", "max"};
    put(mid, kInk, 28, 158, TA_LEFT, "Frame Times");
    put(soft, kSoft, 28, 192, TA_LEFT, "last 200 frames (ms)");
    for (int i = 0; i < 3; i++) {
        put(soft, kSoft, col[i], 158, TA_RIGHT, head[i]);
        // Capped, so that a pause such as loading a mission can't run one column into the next.
        if (t.warm) snprintf(s, sizeof(s), "%.1f", std::min(t.frame[i], 199.9));
        else strcpy_s(s, "-");
        put(mid, kInk, col[i], 192, TA_RIGHT, s);
    }

    // What the lights of the aircraft and of others near it cost, between two thin lines. All dark gray at 0%, and when
    // DCS's step wasn't recognised. Blue, not green: easier to tell from the red.
    const Status& st = t.st;
    {
        constexpr COLORREF kDim = RGB(88, 95, 101), kBlue = RGB(110, 185, 255), kYellow = RGB(255, 220, 80),
                           kRed = RGB(255, 105, 70);
        const int pct = std::max(0, (int)std::lround(st.floodLights));
        snprintf(s, sizeof(s), "%d%%", pct);
        put(soft, pct == 0 ? kDim : kSoft, 28, 238, TA_LEFT, "Aircraft lights GPU load");
        put(soft, pct == 0 ? kDim : pct < 2 ? kBlue : pct < 4 ? kYellow : kRed, kW - 28, 238, TA_RIGHT, s);
        HBRUSH thin = CreateSolidBrush(RGB(62, 69, 75));
        for (int y : {210, 253}) {
            const RECT r = {28, y, kW - 28, y + 1};
            FillRect(dc, &r, thin);
        }
        DeleteObject(thin);
    }

    // What BitXR is doing.
    auto line = [&](int y, const char* name, COLORREF c, const char* value) {
        put(soft, kSoft, 28, y, TA_LEFT, name);
        put(soft, c, kW - 28, y, TA_RIGHT, value);
    };
    if (st.smearMs >= 0) snprintf(s, sizeof(s), "On, %.2f ms p50", st.smearMs);
    else strcpy_s(s, "Off");
    line(284, "Soft edges", st.smearMs >= 0 ? kGood : kSoft, s);
    line(316, "Geometry", st.geometry ? kGood : kSoft, st.geometry ? "Foveated" : "Full detail");
    line(348, "Effects",
         st.ssaoOff || st.ssaoSkipped ? kAlert : st.stepDown ? kWarn : st.effects ? kGood : kSoft,
         st.ssaoOff       ? "SSAO off"
         : st.ssaoSkipped ? "Adaptive: SSAO off"
         : st.stepDown    ? (st.perfForce ? "Performance (forced)" : "Adaptive: Performance")
         : !st.effects    ? "Full detail"
         : st.adaptive    ? "Adaptive: Normal"
                          : "Foveated");
    if (st.pacingAhead >= 0 && !std::isnan(st.pacingMargin))
        snprintf(s, sizeof(s), "On, %.1f ms / %.1f ms", st.pacingAhead, st.pacingMargin);
    else if (st.pacingAhead >= 0) snprintf(s, sizeof(s), "On, %.1f ms ahead", st.pacingAhead);
    else if (st.pacingWait >= 0) snprintf(s, sizeof(s), "On, %.1f ms wait", st.pacingWait);
    else strcpy_s(s, "Off");
    line(380, "Pacing", st.pacingWait >= 0 ? kGood : kSoft, s);
    put(soft, kSoft, kW - 28, height - 22, TA_RIGHT, "BitXR " BITXR_VERSION);
    if (t.memory) {
        constexpr int kX = 100;
        auto pair = [&](int y, const char* name, double used, double total, bool full) {
            put(soft, kSoft, 28, y, TA_LEFT, name);
            if (total > 0 && used >= 0) snprintf(s, sizeof(s), "%.1f / %.1f GB", used, total);
            else if (total > 0) snprintf(s, sizeof(s), "- / %.1f GB", total);  // older Windows: DCS's RAM unknown
            else strcpy_s(s, "-");
            const double share = total > 0 ? used / total : 0;
            put(soft, !full ? kInk : total <= 0 ? kSoft : share >= 0.97 ? kAlert : share >= 0.90 ? kWarn : kGood, kX, y,
                TA_LEFT, s);
            return kX + widthOf(soft, s);
        };
        auto warn = [&](int x, int y, const char* what, const Warning& w) {
            if (w.strength <= 0) return;
            auto faded = [&](COLORREF c) {  // toward the board's colour, which is see-through
                auto mix = [&](int from, int to) { return (int)std::lround(from + (to - from) * w.strength); };
                return RGB(mix(Board::kBack & 255, c & 255), mix(Board::kBack >> 8 & 255, c >> 8 & 255),
                           mix(Board::kBack >> 16 & 255, c >> 16 & 255));
            };
            put(soft, faded(kSoft), x, y, TA_LEFT, " - ");
            snprintf(s, sizeof(s), "%s %.0f MB/s", what, std::min(w.mbs, 999.0));
            put(soft, faded(kWarn), x + widthOf(soft, " - "), y, TA_LEFT, s);
        };
        put(mid, kInk, 28, 428, TA_LEFT, "DCS Memory Use");
        // In RAM / everything it asked for. A gap is normal: no colour.
        warn(pair(460, "RAM", mem.appInRam, mem.appTotal, false), 460, "Swapping", swap);
        // In use / what Windows wants it to stay under.
        warn(pair(492, "GPU", mem.gpuUse, mem.gpuBudget, true), 492, "Evicting", evict);
        put(mid, kInk, 28, 540, TA_LEFT, "System Physical Memory");
        pair(572, "RAM", mem.ramUsed, mem.ramTotal, true);
        // The card is nearly always almost full, as unused memory stays on it: no colour.
        pair(604, "GPU", mem.gpuUsed, mem.gpuTotal, false);
    }
    SelectObject(dc, oldFont);
    for (HFONT o : {big, mid, soft}) DeleteObject(o);
    finish();
}

// ------------------------------------------------------------ OpenXR

const XrCompositionLayerBaseHeader* StatsPanel::layer(XrSession session, ID3D11DeviceContext* imm) {
    if (!m_on || !imm || !m_quad.create(session)) return nullptr;
    std::vector<uint32_t> px;
    int pxH = kH;
    {
        std::lock_guard lock(m_wm);
        if (m_havePx || m_quad.pending()) px = m_px, pxH = m_pxH;
        m_havePx = false;
    }
    if (!px.empty() && m_quad.upload(imm, px)) m_quad.setShown(pxH, kH);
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
