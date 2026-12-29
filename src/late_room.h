#pragma once
// How much of the wait in xrWaitFrame (wait_shift.h) to give up because the GPU
// finishes frames late. Near full GPU load frames still start evenly, but some
// finish several ms later than usual. If the wait has used up the time in hand,
// such a frame misses its refresh in the headset, and nothing else shows it: the
// frame rate and the display times stay the same.
//   Fed with each frame's slack, from when the GPU was done with it to when the
// runtime's answer for it was due. Only how much that varies counts, not its size, which depends on the runtime.
// The room is the gap between the usual (median) frame of the last 2 s and the
// slowest 10%, once that has been large for a second: a single hitch or a change of
// scene doesn't count. It grows in one step, and shrinks slowly after 2 quiet seconds.

#include <algorithm>
#include <cmath>

namespace bitxr {

class LateRoom {
public:
    void reset() {
        clear();
        m_room = m_late = 0;
        m_hold = m_ease = m_skip = 0;
    }
    // After a pause (loading, a menu): the frames so far say nothing about the next.
    void restart() { clear(); }
    double room() const { return m_room; }   // ms
    double late() const { return m_late; }   // the last measured gap, ms

    // most: the longest the wait may get. easeMs: how much room goes every 2 s.
    // True if the room changed.
    bool add(double slackMs, double periodMs, double most, double easeMs) {
        if (!std::isfinite(slackMs) || periodMs < 1) return false;
        const int second = std::clamp(int(std::lround(1000 / periodMs)), 30, kMax / 2);
        if (m_hold > 0) m_hold--;
        if (m_skip > 0) {  // the starts still move to make room: that isn't lateness
            m_skip--;
            return false;
        }
        m_slack[m_at] = float(slackMs);
        m_at = (m_at + 1) % (2 * second);
        m_n = std::min(m_n + 1, 2 * second);
        if (++m_since < second / 4 || m_n < second) return false;
        m_since = 0;
        float v[kMax];
        std::copy(m_slack, m_slack + m_n, v);
        std::sort(v, v + m_n);
        m_late = double(v[m_n / 2]) - double(v[m_n / 10]);
        m_last[m_checks++ % 4] = m_late;
        const double lasting = m_checks < 4 ? 0 : *std::min_element(m_last, m_last + 4);
        const double need = lasting < kUsual ? 0 : std::min(lasting, most);
        if (need > m_room + 0.5) {
            m_skip = int((need - m_room) / 0.2) + 5;  // beat() moves the starts by 0.2 ms a frame
            m_room = need;
            m_hold = 2 * second;
            m_ease = 0;
            clear();
            return true;
        }
        if (need > 0 && need > m_room - 0.5) {
            m_hold = 2 * second;
            return false;
        }
        if (m_room <= 0 || m_hold > 0 || ++m_ease < 8) return false;  // 8 checks: 2 s
        m_ease = 0;
        m_room = std::max(need, m_room - easeMs);
        return true;
    }

private:
    static constexpr int kMax = 480;        // 2 s at 240 Hz
    static constexpr double kUsual = 3.0;   // ms; frames vary that much at any load
    void clear() { m_n = m_at = m_since = m_checks = 0; }
    float m_slack[kMax] = {};
    int m_n = 0, m_at = 0, m_since = 0, m_hold = 0, m_ease = 0, m_skip = 0;
    int m_checks = 0;
    double m_last[4] = {};  // the gap at the last checks, a quarter of a second apart
    double m_room = 0, m_late = 0;
};

}  // namespace bitxr
