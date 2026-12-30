#pragma once
// How far ahead of the runtime's answer Auto lets the app go (wait_shift.h): the
// t-delta. More gives the app and the GPU more time for each frame, and costs as
// much latency. So it follows what the frames need: low while the GPU is done
// early, higher when it gets tight.
//   Each frame's work is the time from letting the app go to the GPU being done
// with it. That hardly depends on the t-delta, so what is needed can be worked out
// instead of tried: enough for a given share of the last second's frames to be done
// a given time before the deadline, one refresh after the runtime's answer.
//   That holds while the app has handed in one frame before it is let go for the next.
// If it hasn't, letting it go earlier only makes the new frame wait behind the last one,
// inside the app. That wait counts as work, so the t-delta would keep itself up. Then it
// doesn't go up, and comes down until the app has handed in its frames by then.
//   It goes up fast and comes down slowly. Single slow frames don't move it: the
// time before the deadline takes them.

#include <algorithm>
#include <cmath>

namespace bitxr {

class TDelta {
public:
    struct Params {
        double low = 7;           // ms; never less than this
        double spare = 5.5;       // ms before the deadline...
        double share = 0.75;      // ...for this share of the frames
        double up = 14, down = 1.4;  // ms per second
    };
    void set(const Params& p, double periodMs) {
        m_p = p;
        m_now = std::clamp(m_now, p.low, high(periodMs));
    }
    const Params& params() const { return m_p; }
    double now() const { return m_now; }
    double work() const { return m_work; }  // of that share of the frames, at the last look; 0 = none measured
    // What limits it in practice is how early the app calls (step's `more`).
    double high(double periodMs) const { return std::max(2 * periodMs, m_p.low); }

    void reset() {
        clear();
        m_now = m_p.low;
    }
    // After a pause (loading, a menu): the frames so far say nothing about the next.
    void clear() { m_n = m_at = 0, m_work = 0, m_behind = 0; }

    void add(double workMs, int hz) {
        if (!std::isfinite(workMs) || workMs <= 0) return;
        const int second = std::clamp(hz, 30, kMax);
        m_at %= second;
        m_ms[m_at++] = float(std::min(workMs, 1000.0));
        m_n = std::min(m_n + 1, second);
        if (m_n < second / 4 || m_at % 6) return;
        float v[kMax];
        std::copy(m_ms, m_ms + m_n, v);
        const int i = std::clamp(int(m_p.share * (m_n - 1)), 0, m_n - 1);
        std::nth_element(v, v + i, v + m_n);
        m_work = v[i];
    }
    // Each time the app is let go: does it still have the frame before?
    void let(bool behind) { m_behind += ((behind ? 1.0 : 0.0) - m_behind) / 16; }
    // Once a frame. more: may it go up? The app may have no time left to start earlier.
    void step(double periodMs, bool more) {
        const double want = m_work > 0 ? std::clamp(m_work + m_p.spare - periodMs, m_p.low, high(periodMs)) : m_p.low;
        const double second = 1000 / periodMs;
        if (m_behind > 0.5) {  // for most of the last frames
            m_now = std::max(m_p.low, m_now - m_p.down / second);
            return;
        }
        if (want > m_now) {
            if (more && m_behind < 0.1) m_now = std::min(want, m_now + m_p.up / second);
        } else {
            m_now = std::max(want, m_now - m_p.down / second);
        }
    }
    // The app can't keep up: at least one refresh. It comes down from there.
    void overload(double periodMs) {
        clear();
        m_now = std::max({m_now, periodMs, m_p.low});
    }

private:
    static constexpr int kMax = 240;
    Params m_p;
    float m_ms[kMax] = {};
    int m_n = 0, m_at = 0;
    double m_now = 7, m_work = 0, m_behind = 0;
};

}  // namespace bitxr
