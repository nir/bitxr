#include "display_shift.h"

#include <algorithm>
#include <cmath>

#include "log.h"

namespace bitxr {

namespace {
constexpr size_t kWindow = 720;  // samples in the fit: 10 s at 72 Hz
constexpr size_t kMinFit = 360;  // samples before the clock counts
}  // namespace

DisplayShift& DisplayShift::get() {
    static DisplayShift s;
    return s;
}

void DisplayShift::setMs(float ms) {
    if (!std::isfinite(ms)) ms = 0;
    ms = std::clamp(ms, -10.0f, 10.0f);
    std::lock_guard lock(m_mutex);
    if (ms == m_ms) return;
    m_ms = ms + 0.0f;  // + 0: no "-0.0"
    m_prevTick = INT64_MIN;
    m_settle = 16;
    if (ms == 0)
        logf("pacing: display shift off; learning VD's clock again");
    else if (m_ready)
        logf("pacing: display shift %+.1f ms; clock period %.4f ms (VD says %.4f ms), from %zu display times", ms,
             m_period / 1e6, m_vdPeriod / 1e6, m_samples.size());
    else
        logf("pacing: display shift %+.1f ms, but the clock isn't learned yet (%zu of %zu display times at 0); VD's "
             "times + shift until it is",
             ms, m_samples.size(), kMinFit);
}

// Least squares d = base + n * period over the samples, centred for precision.
void DisplayShift::fit() {
    const size_t k = m_samples.size();
    if (k < kMinFit) return;
    double mn = 0, md = 0;
    const int64_t n0 = m_samples[0].n, d0 = m_samples[0].d;
    for (const Sample& s : m_samples) {
        mn += double(s.n - n0);
        md += double(s.d - d0);
    }
    mn /= double(k);
    md /= double(k);
    double sxy = 0, sxx = 0;
    for (const Sample& s : m_samples) {
        const double x = double(s.n - n0) - mn, y = double(s.d - d0) - md;
        sxy += x * y;
        sxx += x * x;
    }
    if (sxx <= 0) return;
    const double period = sxy / sxx;
    if (!(period > m_vdPeriod * 0.9 && period < m_vdPeriod * 1.1)) return;
    // base: the clock at refresh 0.
    m_base = d0 + int64_t(std::llround(md - period * (mn + double(n0))));
    m_period = period;
    m_ready = true;
}

// The time DCS gets: at least half a refresh after the last one. The next frame
// aims at its own refresh again, so one moved time doesn't shift the rest.
int64_t DisplayShift::forward(int64_t vd, int64_t given) {
    if (m_prevGiven && given < m_prevGiven + int64_t(m_vdPeriod / 2)) {
        given = m_prevGiven + int64_t(m_vdPeriod / 2);
        m_moved++;
    }
    m_prevGiven = given;
    m_pairs[m_pairNext] = {given, vd};
    m_pairNext = (m_pairNext + 1) % 8;
    return given;
}

void DisplayShift::reset() {
    std::lock_guard lock(m_mutex);
    m_prevGiven = 0;
    m_prevTick = INT64_MIN;
    m_settle = 0;
    for (Pair& p : m_pairs) p = {};
}

int64_t DisplayShift::onWait(int64_t vd, int64_t periodNs, bool guessed) {
    std::lock_guard lock(m_mutex);
    if (periodNs <= 0 || !vd) return vd;
    m_vdPeriod = double(periodNs);
    if (!m_origin) m_origin = vd;

    if (m_ms == 0) {
        // Learning: refresh number from the clock if there is one, else from VD.
        if (guessed) {
            m_settle = 16;
            return forward(vd, vd);
        }
        const double per = m_ready ? m_period : m_vdPeriod;
        const int64_t base = m_ready ? m_base : m_origin;
        const int64_t n = std::llround(double(vd - base) / per);
        // Keep VD's uneven times out of the fit once there is a clock.
        if (!m_ready || std::fabs(double(vd - base) - double(n) * per) < per * 0.25) {
            m_samples.push_back({n, vd});
            if (m_samples.size() > kWindow) m_samples.erase(m_samples.begin());
        }
        if (++m_sinceFit >= 72 || (!m_ready && m_samples.size() == kMinFit)) {
            m_sinceFit = 0;
            fit();
        }
        if (m_settle > 0) {
            m_settle--;
            return forward(vd, vd);
        }
        m_prevGiven = vd;  // VD's own times, untouched
        return vd;
    }

    // Shifted: the clock's refresh nearest VD's time, plus the shift.
    const int64_t shift = int64_t(double(m_ms) * 1e6);
    int64_t given;
    m_frames++;
    if (m_ready) {
        // The refresh after the last frame's, unless VD's time says clearly otherwise
        // (rounding alone flips between two refreshes when VD is halfway).
        int64_t n = m_prevTick + 1;
        if (m_prevTick == INT64_MIN || std::fabs(double(vd - m_base) - double(n) * m_period) > 0.75 * m_period)
            n = std::llround(double(vd - m_base) / m_period);
        m_prevTick = n;
        const int64_t tick = m_base + int64_t(std::llround(double(n) * m_period));
        const float off = float(double(vd - tick) / 1e6);  // VD vs the clock, ms
        m_offs.push_back(off);
        if (std::fabs(off) > 1) m_off1++;
        if (std::fabs(off) > 2) m_off2++;
        given = tick + shift;
    } else {
        m_notReady++;
        given = vd + shift;
    }
    given = forward(vd, given);

    if (!m_windowStart) m_windowStart = vd;
    if (vd - m_windowStart >= 10000000000LL) {
        float med = 0;
        if (!m_offs.empty()) {
            std::vector<float> a(m_offs);
            for (float& x : a) x = std::fabs(x);
            std::nth_element(a.begin(), a.begin() + a.size() / 2, a.end());
            med = a[a.size() / 2];
        }
        logf("pacing: display shift %+.1f ms these 10 s: %d frames; VD's own display time off the clock by more than "
             "1 ms in %d, more than 2 ms in %d (median %.2f ms off); %d moved to keep going forward%s",
             m_ms, m_frames, m_off1, m_off2, med, m_moved, m_notReady ? "; clock not learned for some frames" : "");
        m_windowStart = vd;
        m_frames = m_off1 = m_off2 = m_notReady = m_moved = 0;
        m_offs.clear();
    }
    return given;
}

int64_t DisplayShift::original(int64_t given) {
    std::lock_guard lock(m_mutex);
    for (int i = 1; i <= 8; i++) {  // newest first
        const Pair& p = m_pairs[(m_pairNext + 8 - i) % 8];
        if (p.given == given && p.vd) return p.vd;
    }
    return given;
}

}  // namespace bitxr
