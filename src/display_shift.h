#pragma once
// Frame pacing experiment ([pacing] display_shift_ms, live): the display time
// DCS gets from xrWaitFrame, taken from a clock instead of from VD.
//
// While the shift is 0, VD's display times pass through unchanged, and BitXR
// learns VD's refresh clock from them: a fixed start and period, fitted over
// the last 10 seconds, so single uneven display times don't move it. It then
// knows every future refresh, like clockwork.
//
// While the shift is D (not 0), the clock stops learning (so the shift can't
// feed back into it), and each frame gets the clock's refresh nearest to VD's
// display time, plus D. At xrEndFrame VD gets its own display time back for
// that frame. So DCS draws for clockwork + D, and VD is told its own time.
//
// The times DCS gets always move forward, by at least half a refresh: never the
// same one twice and never back, also when VD's time falls halfway between two
// refreshes of the clock or a slider moves.
//
// A summary goes to the log every 10 seconds while the shift isn't 0: how far
// VD's own display times were from the clock.

#include <cstdint>
#include <mutex>
#include <vector>

namespace bitxr {

class DisplayShift {
public:
    static DisplayShift& get();
    void setMs(float ms);  // clamped to -10..10

    // After xrWaitFrame: VD's display time (or BitXR's guess of it) in,
    // the one to give DCS out. guessed: the time in is BitXR's guess
    // (wait_shift.h), which the clock doesn't learn from.
    int64_t onWait(int64_t vdDisplay, int64_t periodNs, bool guessed);
    // At xrEndFrame: the display time DCS handed in -> the one VD gave.
    int64_t original(int64_t given);

    // A new session: times may start over.
    void reset();

private:
    DisplayShift() = default;
    int64_t forward(int64_t vd, int64_t given);  // m_mutex held
    void fit();  // m_mutex held

    std::mutex m_mutex;
    float m_ms = 0;

    // The clock: refresh n is at m_base + n * m_period (ns).
    bool m_ready = false;
    int64_t m_base = 0;
    double m_period = 0;
    // Samples while the shift is 0: (refresh number, VD's display time).
    struct Sample {
        int64_t n, d;
    };
    std::vector<Sample> m_samples;
    int64_t m_origin = 0;  // the first display time seen: refresh 0
    double m_vdPeriod = 0;
    int m_sinceFit = 0;

    struct Pair {
        int64_t given = 0, vd = 0;
    };
    Pair m_pairs[8];
    int m_pairNext = 0;
    int64_t m_prevGiven = 0;
    int64_t m_prevTick = INT64_MIN;  // the last frame's refresh number while shifted
    int m_settle = 0;                // frames left to keep moving forward after the last change
    int m_moved = 0;                 // of these 10 s: times moved to keep going forward

    // 10 s window while shifted.
    int64_t m_windowStart = 0;
    int m_frames = 0, m_off1 = 0, m_off2 = 0, m_notReady = 0;
    std::vector<float> m_offs;
};

}  // namespace bitxr
