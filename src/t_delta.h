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
//   In VR the load can change at once: a look back, or at the instruments. So once 3
// frames in a row would miss the time before the deadline, it goes up by all that is
// missing, in one step. It comes down slowly, so the next look finds it still up.
// Single slow frames don't move it: the time before the deadline takes them.

#include <algorithm>
#include <cmath>

namespace bitxr {

// What a given share of the last second's frames stay within.
class LastSecond {
public:
    void clear() { m_n = m_at = 0, m_value = 0; }
    double value() const { return m_value; }  // ms, at the last look; 0 = not known
    void add(double ms, double share, int hz) {
        if (!std::isfinite(ms) || ms <= 0) return;
        const int second = std::clamp(hz, 30, kMax);
        m_at %= second;
        m_ms[m_at++] = float(std::min(ms, 1000.0));
        m_n = std::min(m_n + 1, second);
        if (m_n < second / 4 || m_at % 6) return;
        float v[kMax];
        std::copy(m_ms, m_ms + m_n, v);
        const int i = std::clamp(int(share * (m_n - 1)), 0, m_n - 1);
        std::nth_element(v, v + i, v + m_n);
        m_value = v[i];
    }

private:
    static constexpr int kMax = 240;
    float m_ms[kMax] = {};
    int m_n = 0, m_at = 0;
    double m_value = 0;
};

class TDelta {
public:
    struct Params {
        double spare = 5.5;       // ms before the deadline...
        double share = 0.75;      // ...for this share of the frames
        double up = 14, down = 1.4;  // ms per second, when it isn't a step
    };
    void set(const Params& p, double periodMs) {
        m_p = p;
        m_now = std::clamp(m_now, 0.0, high(periodMs));
    }
    const Params& params() const { return m_p; }
    double now() const { return m_now; }
    double work() const { return m_work.value(); }  // of that share of the frames, at the last look; 0 = none measured
    // What limits it in practice is how early the app calls (step's `more`).
    double high(double periodMs) const { return 2 * periodMs; }

    void reset() {
        clear();
        m_now = 0;
    }
    // After a pause (loading, a menu): the frames so far say nothing about the next.
    void clear() { m_work.clear(), m_behind = 0, m_lastN = 0, m_more = 0; }

    void add(double workMs, int hz) {
        m_work.add(workMs, m_p.share, hz);
        if (!std::isfinite(workMs) || workMs <= 0) return;
        m_last[m_lastN++ % 3] = workMs;
    }
    // From now on each frame takes the GPU about this much longer: the effects are back to full.
    void expect(double ms) { m_more = ms; }
    // Each time the app is let go: does it still have the frame before?
    void let(bool behind) { m_behind += ((behind ? 1.0 : 0.0) - m_behind) / 16; }
    // Once a frame. more: may it go up? The app may have no time left to start earlier.
    // room: how much earlier it could start, ms. Returns what it went up by in one step.
    double step(double periodMs, bool more, double room) {
        auto need = [&](double workMs) { return std::clamp(workMs + m_p.spare - periodMs, 0.0, high(periodMs)); };
        const double want = work() > 0 ? need(work()) : 0;
        const double second = 1000 / periodMs;
        double once = m_lastN >= 3 ? need(std::min({m_last[0], m_last[1], m_last[2]})) : 0;
        if (m_more > 0 && work() > 0) once = std::max(once, need(work() + m_more));
        m_more = 0;
        if (m_behind > 0.5) {  // for most of the last frames
            m_now = std::max(0.0, m_now - m_p.down / second);
            return 0;
        }
        if (once > m_now && more && m_behind < 0.1 && room > 0) {
            const double by = std::min(once - m_now, room);
            m_now += by;
            return by;
        }
        if (want > m_now) {
            if (more && m_behind < 0.1) m_now = std::min(want, m_now + m_p.up / second);
        } else {
            m_now = std::max(want, m_now - m_p.down / second);
        }
        return 0;
    }
    // The app can't keep up: at least one refresh. It comes down from there.
    void overload(double periodMs) {
        clear();
        m_now = std::max(m_now, periodMs);
    }

private:
    Params m_p;
    LastSecond m_work;
    double m_last[3] = {};
    unsigned m_lastN = 0;
    double m_now = 0, m_behind = 0, m_more = 0;
};

}  // namespace bitxr
