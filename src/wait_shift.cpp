#include "wait_shift.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

#include "gpu_done.h"
#include "log.h"
#include "pacing_shared.h"

namespace bitxr {

namespace {
int64_t qpcNow() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
}  // namespace

WaitShift& WaitShift::get() {
    static WaitShift& s = *new WaitShift;  // never destroyed: the worker may outlive everything
    return s;
}

void WaitShift::setMs(float ms) {
    if (!std::isfinite(ms)) ms = 0;
    ms = std::clamp(ms, -10.0f, 10.0f) + 0.0f;  // + 0: no "-0.0"
    float old = m_ms.exchange(ms);
    if (old != ms) logf("pacing: wait shift %+.1f ms%s", ms, ms == 0 ? " (off)" : "");
}

void WaitShift::setImmediate(bool on) {
    if (m_immediate.exchange(on) != on) logf("pacing: return from xrWaitFrame immediately: %s", on ? "on" : "off");
}

void WaitShift::setMaxWait(float ms, bool automatic) {
    if (!std::isfinite(ms)) ms = 0;
    ms = std::clamp(ms, 0.0f, 10.0f);
    const bool changed = m_maxWait.exchange(ms) != ms, autoChanged = m_auto.exchange(automatic) != automatic;
    if (autoChanged && automatic) {  // start over
        std::lock_guard lock(m_mutex);
        autoReset();
        if (!m_shm)  // kept until the process ends
            if (HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(AutoWaitShared),
                                              kAutoWaitShmName))
                m_shm = static_cast<AutoWaitShared*>(MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, sizeof(AutoWaitShared)));
    }
    if (autoChanged || (changed && !automatic))
        logf("pacing: longest wait in xrWaitFrame: %s", automatic ? "auto" : (std::to_string(ms).substr(0, 4) + " ms").c_str());
}

void WaitShift::setSteady(bool on) {
    if (m_steady.exchange(on) != on)
        logf("pacing: steady display times for the app: %s", on ? "on" : "off");
}

void WaitShift::setAuto(float fall, float climbMs, float retrySec, float maxMs, float tDeltaMs) {
    const bool a = m_fall.exchange(fall) != fall, b = m_climb.exchange(climbMs) != climbMs,
               c = m_retrySec.exchange(retrySec) != retrySec, d = m_autoMax.exchange(maxMs) != maxMs,
               e = m_tDelta.exchange(tDeltaMs) != tDeltaMs;
    if (a || b || c || d || e)
        logf("pacing: auto wait falls to %.0f%%, climbs %.2f ms every 2 s, tries more after %.0f s, at most %.1f ms; t-delta at least %.1f ms",
             fall * 100, climbMs, retrySec, maxMs, tDeltaMs);
    if (!d && !e) return;
    maxMs = top();
    // Counts at once, not from the next check on. What was learned about longer
    // waits goes, so that raising it again climbs right away.
    std::lock_guard lock(m_mutex);
    m_autoWait = std::min(m_autoWait.load(), maxMs);
    m_settled = std::min<double>(m_settled, maxMs);
    m_settledBefore = std::min<double>(m_settledBefore, maxMs);
    if (m_autoWait >= m_settled) m_dip = false;
    if (m_limit > maxMs) {
        m_limit = 0;
        m_probing = false;
        m_retryTimes = 1;
    }
    if (m_limitBefore > maxMs) m_limitBefore = 0;
    m_badRow = m_goodRow = 0;
    m_spareN = m_lateEnds = m_missed = m_uneven = m_led = m_short = 0;  // the check under way starts over
}

void WaitShift::autoReset() {
    m_autoWait = top();
    m_settled = m_settledBefore = m_autoWait;
    m_limit = m_limitBefore = 0;
    m_badRow = m_goodRow = 0;
    m_dip = m_probing = false;
    m_retryTimes = 1;
    m_autoLastEnd = 0;
    m_lateRoom.reset();
    m_room = 0;
}

float WaitShift::maxWaitNow() const {
    if (!immediate()) return -1;
    if (!m_auto.load(std::memory_order_relaxed)) return m_maxWait.load(std::memory_order_relaxed);
    const float room = std::max(top() - m_room.load(std::memory_order_relaxed), 0.0f);
    return std::min(m_autoWait.load(std::memory_order_relaxed), room);
}

// The headset's refresh rate, from the runtime's last answer.
void WaitShift::setPeriod() {
    if (m_last.predictedDisplayPeriod <= 0) return;
    const double hz = 1e9 / double(m_last.predictedDisplayPeriod);
    const int rounded = std::clamp(int(std::lround(hz)), 36, kSlips);
    if (rounded == m_hz) return;
    m_hz = rounded;
    m_scale = float(std::min(72.0 / rounded, 1.0));
    m_periodMs = 1000.0f / float(rounded);
    m_gridN = 0;
    m_aim = 0;
    std::fill(m_slips, m_slips + kSlips, 0.0f);
    m_slipAt = 0;
    autoReset();
    logf("pacing: the headset runs at %d Hz: auto wait at most %.1f ms", m_hz, top());
}

void WaitShift::markGpu(ID3D11DeviceContext* context) {
    uint64_t k;
    {
        std::lock_guard lock(m_mutex);
        k = m_beginSeq;
        if (!immediate() || !m_auto || k <= m_endSeq || !isEarly(k)) return;
        m_done[k % 16] = {k, 0, 0};
    }
    GpuDone::get().mark(context, k, [](uint64_t frame, int64_t qpc) { get().gpuDone(frame, qpc); });
}

void WaitShift::gpuDone(uint64_t frame, int64_t qpc) {
    std::lock_guard lock(m_mutex);
    Done& d = m_done[frame % 16];
    if (d.frame != frame) return;
    d.qpc = qpc;
    addSlack(frame);
}

// Once both the runtime's answer and the GPU's end of a frame are known.
void WaitShift::addSlack(uint64_t frame) {
    Done& d = m_done[frame % 16];
    if (d.frame != frame || !d.qpc || !d.due) return;
    // Back up at twice the usual climb: 5 ms in 10 s with auto_climb_ms=0.5.
    const double slack = double(d.due - d.qpc) * 1000.0 / double(m_freq);
    d = {};
    m_gpuN++;
    if (m_overload) return;  // no wait then anyway
    const double before = m_lateRoom.room();
    const bool changed = m_lateRoom.add(slack, double(m_last.predictedDisplayPeriod) / 1e6, top(), 2 * m_climb);
    m_gpuLate = std::max(m_gpuLate, m_lateRoom.late());
    if (!changed) return;
    m_room = float(m_lateRoom.room());
    if (m_room > before)
        logf("pacing: the GPU finishes frames up to %.1f ms late: auto wait at most %.1f ms for now", m_lateRoom.late(),
             std::max(top() - m_room.load(), 0.0f));
    else if (m_room <= 0)
        logf("pacing: the GPU finishes frames in time again: auto wait up to %.1f ms", top());
}

// One frame handed in. spareMs: how long its xrEndFrame waited for the runtime,
// or minus how much later than the runtime it came.
void WaitShift::autoFrame(uint64_t k, double spareMs, int64_t display, int64_t now) {
    const int64_t lastEnd = m_autoLastEnd, lastDisplay = m_autoLastDisplay;
    m_autoLastEnd = now;
    m_autoLastDisplay = display;
    if (m_shm && immediate() && m_auto) {
        m_shm->waitMs = m_aim ? std::clamp(float(m_aimWait), 0.0f, 20.0f) : 0.0f;  // what DCS really waits
        m_shm->updatedMs = GetTickCount64();
    }
    if (!immediate() || !m_auto || !lastEnd || double(now - lastEnd) > 0.1 * double(m_freq)) {
        // Off, or the app stopped for a while (loading, a menu): that says nothing about the wait.
        m_spareN = m_lateEnds = m_missed = m_uneven = m_led = m_short = m_drop = 0;
        m_lateRoom.restart();
        return;
    }
    const double period = double(m_last.predictedDisplayPeriod);
    if (double(display - lastDisplay) > 1.75 * period) m_missed++;
    if (spareMs < 0) m_lateEnds++;
    const int64_t r1 = m_releaseQpc[k % 16], r0 = m_releaseQpc[(k - 1) % 16];
    if (r0 && r1 && std::fabs(double(r1 - r0) * 1000.0 / double(m_freq) - period / 1e6) > 1.0) m_uneven++;
    if (m_runtimeLed[k % 16]) m_led++;
    if (m_overload) m_short++;
    m_spare[m_spareN++] = float(spareMs);
    if (m_spareN >= 2 * m_hz) autoStep(now);
}

// One check, about every 2 s. What counts is how evenly the frames start and
// whether a refresh is missed. An xrEndFrame a few ms after the runtime was
// ready does no harm by itself: the frame is still shown some 40 ms later (seen
// in DCS with VD).
//   One bad check can be chance: in DCS about 8 in 100 are bad with no wait at
// all. Two in a row mean trouble. The first two falls are small and are
// remembered as the limit. If the trouble goes on, the wait is halved until it
// stops, and comes straight back afterwards. If it goes on with next to no wait,
// the wait wasn't the cause, and the limit is the one from before.
void WaitShift::autoStep(int64_t now) {
    const int n = m_spareN;
    std::sort(m_spare, m_spare + n);
    const float old = m_autoWait;
    const double fall = m_fall, climb = m_climb, most = top(), usual = m_aim ? m_aimWait : 0;
    double w = old;
    const char* what = "steady";
    const char* why = nullptr;
    if (m_missed) why = "missed refresh";
    else if (m_drop) why = "a refresh of slack gone at once";
    else if (m_uneven * 100 > 3 * n) why = "uneven start rhythm";
    else if (m_led * 20 > n) why = "the runtime was ready before the wait was over";
    if (m_short > 0) {
        // Overload: beat() has taken the wait away already, so this says nothing
        // about the wait.
        what = "overload, no wait for now";
        m_badRow = m_goodRow = 0;
        if (m_dip) w = m_settled;
        m_dip = false;
    } else if (why && maxWaitNow() < old - 0.05f) {
        // The wait is shorter already, for late GPU frames: that says nothing
        // about the one to go back to.
        what = "shorter for frames the GPU finishes late, not counted";
        m_badRow = m_goodRow = 0;
    } else if (why) {
        m_goodRow = 0;
        m_badRow++;
        what = "bad check";
        if (m_badRow == 2 && !m_dip) {
            m_settledBefore = m_settled;
            m_limitBefore = m_limit;
        }
        if (m_dip || m_badRow >= 4) {
            if (old < 1) {
                m_settled = m_settledBefore;
                m_limit = m_limitBefore;
                w = 0;
                what = "trouble without a wait too";
            } else {
                w = old / 2;
                what = "trouble goes on";
            }
            m_dip = true;
        } else if (m_badRow >= 2) {
            m_limit = old;
            // Trying more failed: back to what worked. Else a little less.
            w = m_probing && m_badRow == 2 ? std::min(m_settled, old * fall) : old * fall;
            m_retryTimes = m_probing ? std::min(m_retryTimes * 2, 8.0) : m_retryTimes;
            m_settled = w;
            m_limitAt = now;
            m_probing = false;
            what = "fell";
        }
    } else {
        m_badRow = 0;
        m_goodRow++;
        if (m_dip) {
            if (m_goodRow >= 2) {
                w = m_settled;
                m_dip = false;
                what = "back after trouble";
            }
        } else if (m_limit > 0 && !m_probing &&
                   double(now - m_limitAt) < m_retrySec * m_retryTimes * double(m_freq)) {
            what = "settled";
        } else if (maxWaitNow() < old) {
            what = "shorter for frames the GPU finishes late";
        } else if (now < m_freezeUntil) {
            what = "settling after a jump";
        } else if (old < most) {
            m_probing = m_limit > 0;
            w = old + climb;
            what = "climbs";
            if (m_probing && old > m_limit) {  // more than the old limit, and fine
                m_limit = 0;
                m_probing = false;
                m_retryTimes = 1;
            }
            if (!m_probing) m_settled = std::min(w, most);
        } else {
            m_settled = old;
            m_limit = 0;
            m_probing = false;
        }
    }
    w = std::clamp(w, 0.0, most);
    m_autoWait = float(w);
    // Every bad check and fall, else every 10 s.
    if (why || w < old || now - m_autoLogged > 10 * m_freq) {
        logf("pacing: aims at %.1f ms ahead: auto wait %.1f ms (was %.1f, really %.1f; %s%s%s; limit %.1f); over %d frames: %d uneven starts, %d "
             "missed refreshes, the runtime ready first %d times; time in hand at xrEndFrame %.1f ms median, %.1f ms for "
             "the slowest 5%%, %d too late",
             aheadWith(w, m_periodMs), w, old, usual, what, why ? ": " : "", why ? why : "", m_limit, n, m_uneven, m_missed, m_led, m_spare[n / 2],
             m_spare[n / 20], m_lateEnds);
        m_autoLogged = now;
    }
    m_spareN = m_lateEnds = m_missed = m_uneven = m_led = m_short = m_drop = 0;
}

double WaitShift::level() const {
    if (!m_levelN) return 0;
    float v[kLevels];
    std::copy(m_levels, m_levels + m_levelN, v);
    std::nth_element(v, v + m_levelN / 2, v + m_levelN);
    return v[m_levelN / 2];
}

// The app called xrWaitFrame. If it has fallen 1.5 refreshes behind within the
// last second it can't keep up: the GPU needs 14.6 ms for frames of 13.9, say.
// Then a wait would run empty and fill again several times a second. VD's display
// times don't show that: they stretch a little instead of skipping a refresh.
void WaitShift::watchOverload(int64_t called) {
    const double period = double(m_last.predictedDisplayPeriod) * double(m_freq) / 1e9;
    const int64_t gap = called - m_lastCall;
    const bool first = !m_lastCall || double(gap) > 0.1 * double(m_freq);  // loading, or a menu
    m_lastCall = called;
    if (first || period <= 0) {
        std::fill(m_slips, m_slips + kSlips, 0.0f);
        return;
    }
    // One long frame counts as one refresh: a single hitch is no overload.
    m_slips[m_slipAt] = float(std::clamp(double(gap) / period - 1, -1.0, 1.0));
    m_slipAt = (m_slipAt + 1) % m_hz;
    double behind = 0;
    for (float f : m_slips) behind += f;
    if (!m_overload) {
        if (behind < 1.5) return;
        m_overload = true;
        m_calm = 0;
        m_calmSec = m_overloadEnd && called - m_overloadEnd < 10 * m_freq ? std::min(m_calmSec * 2, 16.0) : 2.0;
        logf("pacing: overload, %.1f refreshes behind within a second: no wait until DCS keeps up for %.0f s", behind,
             m_calmSec);
        return;
    }
    m_calm = behind < 0.5 ? m_calm + 1 : 0;
    // The sum covers the last second already.
    if (double(m_calm) * period >= (m_calmSec - 1) * double(m_freq)) {
        m_overload = false;
        m_overloadEnd = called;
        logf("pacing: overload over");
    }
}

// The app called xrWaitFrame: when to let it go. Frames start one refresh apart,
// on the beat. The time from the call to the beat is a buffer: late calls use it
// up, and it is full again as soon as calls are back on time.
//   The beat is moved by at most 0.1 ms a frame (0.2 ms earlier), too little to
// see, until the usual (median) wait is the one asked for. That also keeps it in
// step with the headset, whose rhythm the app's calls follow. If the app's work
// fills the frame, its calls follow the beat instead, and moving the beat later
// gains no wait: then it goes back, and tries again only after 10 s.
//   In an overload there is no wait (watchOverload). The time in hand at
// xrEndFrame doesn't decide that: in DCS it is often a few ms short with nothing
// missed, and more so without a wait than with one.
int64_t WaitShift::beat(int64_t called) {
    const double perMs = double(m_freq) / 1000.0, want = maxWaitNow();
    const int64_t period = int64_t(double(m_last.predictedDisplayPeriod) * double(m_freq) / 1e9);
    auto shiftLevels = [&](double ms) {
        for (int i = 0; i < m_levelN; i++) m_levels[i] += float(ms);
    };
    auto add = [&](double ms) {
        m_levels[m_levelAt] = float(ms);
        m_levelAt = (m_levelAt + 1) % kLevels;
        m_levelN = std::min(m_levelN + 1, kLevels);
        m_beats++;
        m_levelSum += ms;
    };
    if (!m_beat || called - m_beat > 3 * period || m_beat - called > period) {
        // Start with no wait, and build it up from here.
        m_levelN = m_levelAt = m_lateRow = 0;
        m_tryMs = m_tryUndo = 0;
        m_tryHold = m_tryLater = 0;
        m_beat = 0;
        if (want <= 0 || m_overload || period <= 0) return called;
        m_beat = called;
        add(0);
        return called;
    }
    const double target = m_overload ? 0 : want;
    double usual = level();
    if (target <= 0 && usual <= 0.1) {
        m_beat = 0;
        return called;
    }
    int64_t next = m_beat + period;
    double slide = 0;
    if (usual > target - 0.5) {  // there, or nearly
        m_tryMs = m_tryUndo = 0;
        m_tryHold = 0;
    }
    if (m_tryLater > 0) m_tryLater--;
    if (usual > target + 0.05) {
        slide = -std::min(0.2, usual - target);
    } else if (m_tryUndo > 0) {
        slide = -std::min(0.1, m_tryUndo);
        m_tryUndo += slide;
    } else if (m_tryHold > 0) {
        if (--m_tryHold == 0) {
            if (usual - m_tryFrom < m_tryMs / 2) {
                m_tryUndo = m_tryMs;
                m_tryLater = 10 * m_hz;
            }
            m_tryMs = 0;
        }
    } else if (usual < target - 0.5 && m_spareAvg < -9 * m_scale) {
        slide = -0.1;  // nearly a whole refresh late
    } else if (usual < target - 0.05 && !m_tryLater) {
        slide = std::min(0.1, target - usual);
        if (usual <= target - 0.5) {
            if (m_tryMs == 0) m_tryFrom = usual;
            m_tryMs += slide;
            if (m_tryMs >= std::min(5.0, target - m_tryFrom)) m_tryHold = kLevels;
        }
    }
    next += int64_t(slide * perMs);
    shiftLevels(slide);
    usual += slide;

    double left = double(next - called) / perMs;  // until the beat
    const double late = usual - left;
    if (late > 1) {
        m_lateCalls++;
        m_lateRow++;
        m_lateSum += late;
        m_lateMax = std::max(m_lateMax, late);
    } else if (m_lateRow) {
        m_lateRuns++;
        m_lateRunFrames += m_lateRow;
        m_lateRow = 0;
    }
    if (left < 0) {
        m_broken++;
        // Later than the beat. If the next beat is no further off than usual, the
        // app has skipped a whole refresh: wait for that one. Else start now, and
        // the beat goes on from here.
        double toNext = left;
        int64_t at = next;
        while (toNext < 0) {
            toNext += double(period) / perMs;
            at += period;
        }
        if (m_overload) {
            // Can't keep up: no wait, and the buffer empties.
            next = called;
            left = 0;
        } else if (toNext <= usual + 1) {
            next = at;
            left = toNext;
        } else {
            shiftLevels(-left);
            next = called;
            left = 0;
        }
    }
    const double most = std::max(want, usual) + 3;  // a call far too early
    if (left > most) {
        shiftLevels(most - left);
        left = most;
        next = called + int64_t(most * perMs);
    }
    m_beat = next;
    add(left);
    return next;
}

// The runtime let a frame go. Its answers come one refresh apart, give or take a
// few ms: m_grid follows them slowly. When they move by a whole refresh, that is
// taken over as it is:
//   - earlier: at once, or the app would start too late. It has lost a refresh of
//     slack, like in a stutter, and counts as trouble in autoStep;
//   - later: from the second answer on, as one alone may just be late.
// After either the gap isn't closed for a second (m_freezeUntil), so that nothing
// chases a rhythm that is still settling. If jumps keep coming, for 5 s at most.
void WaitShift::answered(uint64_t frame, int64_t t) {
    const double period = double(m_last.predictedDisplayPeriod) * double(m_freq) / 1e9;
    if (period <= 0 || !m_freq) return;
    const bool pause = double(t - m_gridSeen) > 0.1 * double(m_freq);  // loading, or a menu
    m_gridSeen = t;
    if (!m_gridN || pause || frame <= m_gridFrame) {
        m_grid = t;
        m_gridFrame = frame;
        m_gridN = 1;
        m_rise = 0;
        return;
    }
    int64_t due = m_grid + int64_t(double(frame - m_gridFrame) * period);
    double off = double(t - due) / period;  // in refreshes
    m_rise = off > 0.6 ? m_rise + 1 : 0;
    m_gridFrame = frame;
    m_gridN = std::min(m_gridN + 1, 16);
    if (m_rise == 1) {
        m_grid = due;
        return;
    }
    if (std::fabs(off) > 0.6) {
        const int n = int(std::lround(off));
        due += int64_t(n * period);
        off -= n;
        m_rise = 0;
        if (m_gridN >= 8) {
            (n < 0 ? m_downs : m_ups)++;
            if (n < 0) m_drop++;
            if (!m_lastJump || t - m_lastJump > m_freq) m_freezeFrom = t;
            m_lastJump = t;
            m_freezeUntil = std::min(t + m_freq, m_freezeFrom + 5 * m_freq);
        }
    }
    const double most = 3.0 * double(m_freq) / 1000.0;
    m_grid = due + int64_t(std::clamp(off * period, -most, most) / m_gridN);
}

// Auto: the app called xrWaitFrame. When to let it go: as far ahead of the
// runtime's next answer as BitXR now aims for (aheadWith). If the app calls later
// than that, it goes at once. Worked out anew for each frame, so no wait can
// build up that is wrong after a jump.
//   Starts stay one refresh apart and move by at most 0.2 ms a frame towards that,
// too little to see; only if they would come more than half a refresh too late
// they move at once.
int64_t WaitShift::aim(uint64_t k, int64_t called) {
    const double perMs = double(m_freq) / 1000.0, periodMs = double(m_last.predictedDisplayPeriod) / 1e6;
    const int64_t period = int64_t(periodMs * perMs);
    if (m_gridN < 8 || period <= 0) {
        m_aim = 0;
        return called;
    }
    if (k <= m_gridFrame) {  // the runtime has let this very frame go already
        if (m_aim) m_aim += period;
        return called;
    }
    const double ahead = aheadWith(m_overload ? 0.0 : double(maxWaitNow()), periodMs);
    const int64_t target = m_grid + int64_t(k - m_gridFrame) * period - int64_t(ahead * perMs);
    int64_t next;
    if (!m_aim || called - m_aim > 3 * period) {
        next = std::max(called, target);
        m_aimWait = 0;
        m_lateRoom.restart();
    } else {
        next = m_aim + period;
        const double gap = double(target - next) / perMs;  // > 0: too far ahead
        if (gap < -periodMs / 2) {
            next = target;
            m_lateRoom.restart();
        } else if (gap < 0) {
            next += int64_t(std::max(gap, -0.2) * perMs);
        } else if (m_spareAvg < -9 * m_scale) {
            next -= int64_t(0.1 * perMs);  // frames come nearly a whole refresh late: the answers would, too
        } else if (called >= m_freezeUntil) {
            next += int64_t(std::min(gap, 0.2) * perMs);
            if (gap > 1) m_lateRoom.restart();  // the starts move: that isn't the GPU being late
        }
        // The app is late itself, with an extra frame to lose: no catching up with that.
        if (called > next && target > next) next = std::min(called, target);
    }
    next = std::min(next, called + 2 * period);
    m_aim = next;
    const double left = double(next - called) / perMs;
    m_aimWait += (std::max(left, 0.0) - m_aimWait) / 32;
    m_beats++;
    m_levelSum += std::max(left, 0.0);
    if (left < -1) {
        m_lateCalls++;
        m_lateSum -= left;
        m_lateMax = std::max(m_lateMax, -left);
    }
    return next;
}

// VD corrects its display times once a second, now and then by several ms. The
// headset's refreshes don't move like that, so with setSteady the app gets one refresh
// after its last time, moved a little towards `display`. More than half a refresh
// off is a real change (a missed refresh): taken over at once.
int64_t WaitShift::shown(uint64_t k, int64_t display, int64_t periodNs) {
    if (m_steady && m_shown && k == m_shownFrame + 1 && periodNs > 0) {
        const int64_t next = m_shown + periodNs, off = display - next;
        if (std::llabs(off) < periodNs / 2) display = next + std::clamp<int64_t>(off, -100000, 100000);
    }
    m_shownFrame = k;
    m_shown = display;
    return display;
}

std::string WaitShift::mode() const {
    char b[48];
    if (immediate()) {
        const float w = maxWaitNow();
        if (w <= 0 && !m_auto) return "return immediately";
        snprintf(b, sizeof(b), "wait %.1f ms%s", w, m_auto ? " (auto)" : "");
        return b;
    }
    snprintf(b, sizeof(b), "wait shift %+.1f ms", ms());
    return b;
}

// Sleeps until `deadline` (QPC) or until the runtime has let `untilFrame` go,
// whichever comes first: short high-resolution naps, then a spin for the last
// half millisecond.
void WaitShift::napUntil(int64_t deadline, uint64_t untilFrame) {
    thread_local HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const int64_t half = m_freq / 2000;  // 0.5 ms
    for (;;) {
        int64_t now = qpcNow();
        if (now >= deadline || (untilFrame && m_doneFrame.load(std::memory_order_acquire) >= untilFrame)) return;
        int64_t left = deadline - now;
        if (left > 2 * half) {
            int64_t nap = std::min(left - half, half);
            if (timer) {
                LARGE_INTEGER due;
                due.QuadPart = -(nap * 10000000 / m_freq);  // 100 ns units, relative
                if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
                    WaitForSingleObject(timer, 5);
                    continue;
                }
            }
            Sleep(0);
        } else {
            YieldProcessor();
        }
    }
}

void WaitShift::startWait(uint64_t frame) {
    if (!m_started) {  // detached: a joinable thread would end the process at exit
        std::thread([this] { worker(); }).detach();
        m_started = true;
    }
    m_tok = kRunning;
    m_tokFrame = frame;
    m_tokBegun = false;
    m_job = true;
    m_cv.notify_all();
}

void WaitShift::worker() {
    std::unique_lock lock(m_mutex);
    for (;;) {
        m_cv.wait(lock, [&] { return m_job; });
        m_job = false;
        WaitFn next = m_next;
        XrSession session = m_session;
        lock.unlock();
        XrFrameWaitInfo info{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState st{XR_TYPE_FRAME_STATE};
        XrResult res = next(session, &info, &st);
        int64_t t = qpcNow();
        lock.lock();
        m_tokState = st;
        m_tokRes = res;
        m_tok = kDone;
        m_doneQpc = t;
        if (XR_SUCCEEDED(res)) {
            m_last = st;
            setPeriod();
            m_lastRelease = t;
            m_lastFrame = m_tokFrame;
            m_haveLast = true;
            m_direct = false;
            answered(m_tokFrame, t);
            const Given& g = m_given[m_tokFrame % 16];
            if (isEarly(m_tokFrame) && g.qpc) m_headMs += double(t - g.qpc) * 1000.0 / double(m_freq);
        } else {
            logf("pacing: the runtime's xrWaitFrame failed on the worker (%d)", res);
            m_direct = true;
        }
        m_doneFrame.store(m_tokFrame, std::memory_order_release);
        m_cv.notify_all();
    }
}

XrResult WaitShift::wait(WaitFn next, XrSession session, const XrFrameWaitInfo* info, XrFrameState* state,
                         int64_t* releaseQpc, bool* guessed) {
    *guessed = false;
    if (!state) {
        XrResult res = next(session, info, state);
        *releaseQpc = qpcNow();
        return res;
    }
    const int64_t called = qpcNow();
    const bool now0 = immediate(), earlier = earlyMode();
    const float shift = now0 ? 0 : ms();
    std::unique_lock lock(m_mutex);
    if (!m_freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        m_freq = f.QuadPart;
    }
    m_next = next;
    m_session = session;
    const uint64_t k = ++m_waitSeq;
    m_early[k % 16] = 0;
    m_given[k % 16] = {};
    m_releaseQpc[k % 16] = 0;
    m_runtimeLed[k % 16] = false;
    m_callQpc[k % 16] = called;
    if (!now0) {
        m_beat = m_aim = m_lastCall = 0;
        m_overload = false;
    }

    if (!earlier && k > m_endSent + 2 && isEarly(k - 1)) {
        // Back to normal with the app two or more frames ahead: let it hand them
        // in, so this frame can go straight to the runtime. Not for long: handing
        // them in may need this thread.
        m_cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return m_endSent + 1 >= k; });
    }
    const bool handedIn = m_endSent + 1 >= k;  // every frame before this one
    if (handedIn && m_tok == kDone && XR_FAILED(m_tokRes)) m_tok = kNone;  // ask the runtime again, directly
    bool openEarly = false;  // a frame through the worker isn't handed in yet
    for (uint64_t j = std::max(m_endSent + 1, k > 15 ? k - 15 : 1); j < k; j++) openEarly |= isEarly(j);

    bool direct;
    if (earlier && m_haveLast && !m_direct)
        direct = false;
    else if (handedIn)
        direct = m_tok == kNone;  // else the worker already waits for this very frame
    else
        // The runtime's xrWaitFrame returns once it has the xrBeginFrame before
        // it: only when that is sure to come without this thread.
        direct = !openEarly || (m_endSent + 2 == k && m_tok == kDone && XR_SUCCEEDED(m_tokRes) && !m_held);

    if (direct) {
        lock.unlock();
        XrResult res = next(session, info, state);
        int64_t t = qpcNow(), release = t;
        if (XR_SUCCEEDED(res) && shift > 0) {
            napUntil(t + int64_t(double(shift) * double(m_freq) / 1000.0), 0);
            release = qpcNow();
        }
        lock.lock();
        if (XR_SUCCEEDED(res)) {
            m_last = *state;
            m_last.next = nullptr;
            setPeriod();
            m_lastRelease = t;
            m_lastFrame = k;
            m_haveLast = true;
            m_direct = false;
            if (k > 1 && isEarly(k - 1)) logf("pacing: xrWaitFrame goes straight to the runtime again");
            if (shift > 0) {
                m_frames++;
                m_late++;
                m_lateMs += double(release - t) * 1000.0 / double(m_freq);
                maybeLog(release);
            }
        } else if (m_waitSeq == k) {
            m_waitSeq--;  // no frame for the app
        }
        *releaseQpc = release;
        return res;
    }

    // Through the worker.
    m_early[k % 16] = k;
    if (m_tok == kNone && handedIn) startWait(k);
    const bool mine = m_tok != kNone && m_tokFrame == k;  // this frame's own wait is open already
    if (now0 && m_haveLast) {
        // At once. With two frames open already: once the runtime has let the first go,
        // or it is handed in. By then the worker may be waiting for the next one already,
        // which this frame needn't wait for. It can't lock up: the runtime has all it needs.
        if (k > m_endSent + 2)
            m_cv.wait_for(lock, std::chrono::seconds(1), [&] { return k <= m_endSent + 2 || m_tok != kRunning; });
        watchOverload(called);
        const bool automatic = m_auto;
        (automatic ? m_beat : m_aim) = 0;
        const int64_t until = automatic ? aim(k, called) : beat(called);
        if (until > called) {  // or until the runtime lets this very frame go
            lock.unlock();
            napUntil(until, k);
            lock.lock();
        }
    } else if (!earlier && mine) {
        // Leaving a minus shift, with nothing left that the runtime could need.
        m_cv.wait(lock, [&] { return m_tok != kRunning; });
        if (shift > 0) {
            const int64_t until = qpcNow() + int64_t(double(shift) * double(m_freq) / 1000.0);
            lock.unlock();
            napUntil(until, 0);
            lock.lock();
        }
    } else if (m_haveLast) {
        // When leaving a minus shift: a little after the runtime's release, so
        // that this frame's xrBeginFrame can go straight on.
        const double at = shift < 0 ? double(shift) : std::max(1.0, double(shift));
        const int64_t now = qpcNow();
        const int64_t period = int64_t(double(m_last.predictedDisplayPeriod) * double(m_freq) / 1e9);
        const int64_t since = k > m_lastFrame ? int64_t(k - m_lastFrame) : 1;
        int64_t deadline = m_lastRelease + since * period + int64_t(at * double(m_freq) / 1000.0);
        deadline = std::min(deadline, now + 2 * period);  // never long, whatever the runtime said
        lock.unlock();
        napUntil(deadline, mine ? k : 0);
        lock.lock();
    } else {
        // Only if the last session's xrWaitFrame never came back.
        m_cv.wait_for(lock, std::chrono::seconds(2), [&] { return m_tok != kRunning; });
        if (!m_haveLast) {
            m_early[k % 16] = 0;
            if (m_waitSeq == k) m_waitSeq--;
            *releaseQpc = qpcNow();
            return XR_ERROR_RUNTIME_FAILURE;
        }
    }

    const int64_t t = qpcNow();
    *releaseQpc = t;
    m_releaseQpc[k % 16] = t;
    m_runtimeLed[k % 16] = m_tok == kDone && m_tokFrame == k;
    if (m_tok == kDone && m_tokFrame == k) {  // the runtime has answered for this frame
        if (XR_FAILED(m_tokRes)) {
            const XrResult res = m_tokRes;
            m_tok = kNone;
            m_early[k % 16] = 0;
            if (m_waitSeq == k) m_waitSeq--;
            return res;
        }
        state->predictedDisplayTime = m_tokState.predictedDisplayTime;
        state->predictedDisplayPeriod = m_tokState.predictedDisplayPeriod;
        state->shouldRender = m_tokState.shouldRender;
        if (now0) state->predictedDisplayTime = shown(k, state->predictedDisplayTime, state->predictedDisplayPeriod);
    } else {
        // The runtime's last display time + the time between the starts of that
        // frame and this one (one interval, or two if the app is further ahead).
        // Not between the app's calls: the beat takes their lateness away, and the
        // display times must be as even as the starts.
        const bool known = k > m_lastFrame && k - m_lastFrame < 16;
        const int64_t fromStart = known && now0 ? m_releaseQpc[m_lastFrame % 16] : 0;
        const int64_t fromCall = known ? m_callQpc[m_lastFrame % 16] : 0;
        const int64_t interval = fromStart  ? int64_t(double(t - fromStart) * 1e9 / double(m_freq))
                                 : fromCall ? int64_t(double(called - fromCall) * 1e9 / double(m_freq))
                                            : m_last.predictedDisplayPeriod;
        state->predictedDisplayTime = m_last.predictedDisplayTime + interval;
        state->predictedDisplayPeriod = m_last.predictedDisplayPeriod;
        state->shouldRender = m_last.shouldRender;
        if (now0) state->predictedDisplayTime = shown(k, state->predictedDisplayTime, state->predictedDisplayPeriod);
        *guessed = true;
        m_given[k % 16] = {t, state->predictedDisplayTime};
    }
    m_frames++;
    m_earlyN++;
    maybeLog(t);
    return XR_SUCCESS;
}

XrResult WaitShift::begin(BeginFn next, XrSession session, const XrFrameBeginInfo* info) {
    {
        std::lock_guard lock(m_mutex);
        if (m_beginSeq < m_waitSeq) {
            const uint64_t k = ++m_beginSeq;
            if (isEarly(k)) {
                if (m_tok != kDone || XR_FAILED(m_tokRes)) {
                    m_held = true;  // the runtime hasn't let this frame go: at xrEndFrame
                    m_heldN++;
                    return XR_SUCCESS;
                }
                if (m_tokBegun) return XR_SUCCESS;  // the app skipped a frame: its runtime frame serves this one
                m_tokBegun = true;
            }
        }
    }
    return next(session, info);
}

bool WaitShift::endingEarlyFrame() {
    std::lock_guard lock(m_mutex);
    return m_beginSeq > m_endSeq && isEarly(m_beginSeq);
}

WaitShift::End WaitShift::beforeEnd(BeginFn next, const std::function<void()>& beforeBlocking) {
    End e;
    std::unique_lock lock(m_mutex);
    if (m_beginSeq <= m_endSeq) return e;  // a frame this class never saw waited for
    const uint64_t k = m_beginSeq;
    if (!isEarly(k)) {
        m_endSeq = k;
        return e;
    }
    e.early = true;
    if (m_tok == kNone) startWait(k);
    const int64_t t0 = qpcNow();
    if (m_tok == kRunning) {
        lock.unlock();
        if (beforeBlocking) beforeBlocking();
        lock.lock();
        const bool done = m_cv.wait_for(lock, std::chrono::seconds(1), [&] { return m_tok != kRunning; });
        m_endWaitMs += double(qpcNow() - t0) * 1000.0 / double(m_freq);
        m_endWaits++;
        if (!done) {
            // The runtime's frame stays open, for the app's next one.
            logf("pacing: the runtime's xrWaitFrame hasn't returned for 1 s; frame %llu is not handed in",
                 (unsigned long long)k);
            m_drops++;
            m_held = false;
            m_endSeq = k;
            e.drop = true;
            return e;
        }
    }
    m_held = false;
    if (XR_FAILED(m_tokRes)) {
        e.res = m_tokRes;
        m_tok = kNone;
        m_endSeq = k;
        return e;
    }
    if (!m_tokBegun) {
        m_tokBegun = true;
        const XrSession session = m_session;
        lock.unlock();
        XrFrameBeginInfo info{XR_TYPE_FRAME_BEGIN_INFO};
        const XrResult res = next(session, &info);
        lock.lock();
        if (XR_FAILED(res)) e.res = res;
    }
    e.display = m_tokState.predictedDisplayTime;
    const double spare = double(m_doneQpc - t0) * 1000.0 / double(m_freq);
    m_spareAvg += (std::clamp(spare, -10.0, 10.0) - m_spareAvg) / 8;  // one very late frame counts no more than 10 ms
    autoFrame(k, spare, e.display, qpcNow());
    if (m_done[k % 16].frame == k) {
        m_done[k % 16].due = m_gridFrame == k ? m_grid : 0;
        addSlack(k);
    }
    const Given& g = m_given[k % 16];
    m_handed++;
    if (g.display && std::llabs(g.display - e.display) > 1000000) m_off++;
    m_tok = kNone;
    m_endSeq = k;
    return e;
}

void WaitShift::afterEnd() {
    std::lock_guard lock(m_mutex);
    m_endSent = m_endSeq;
    m_cv.notify_all();
    if (m_tok != kNone || !m_next) return;
    const uint64_t k = m_endSent + 1;
    // The next frame's wait at once: if the app was already let go for it, or
    // will be without waiting for the runtime.
    if (m_waitSeq >= k ? isEarly(k) : earlyMode() && m_haveLast && !m_direct) startWait(k);
}

void WaitShift::drain() {
    std::unique_lock lock(m_mutex);
    if (!m_cv.wait_for(lock, std::chrono::seconds(2), [&] { return m_tok != kRunning; }))
        logf("pacing: the runtime's xrWaitFrame still runs at the end of the session");
    else
        m_tok = kNone;
    m_held = false;
    m_direct = false;
    m_haveLast = false;
    m_autoLastEnd = 0;
    m_beat = m_aim = 0;
    m_gridN = m_rise = 0;
    m_freezeUntil = m_lastJump = 0;
    m_shown = 0;
    m_spareAvg = 5;
    m_overload = false;
    m_lastCall = m_overloadEnd = 0;
    std::fill(std::begin(m_done), std::end(m_done), Done{});
    m_lateRoom.restart();
    GpuDone::get().reset();
    m_beginSeq = m_endSeq = m_endSent = m_waitSeq;
}

std::string WaitShift::describe() {
    std::unique_lock lock(m_mutex, std::try_to_lock);
    if (!lock) return "wait shift: busy";
    char b[256];
    snprintf(b, sizeof(b),
             "%s; frames: let go %llu%s, begun %llu%s, ended %llu, handed in %llu; worker: %s (frame %llu)",
             mode().c_str(), (unsigned long long)m_waitSeq, isEarly(m_waitSeq) && m_waitSeq ? " (early)" : "",
             (unsigned long long)m_beginSeq, m_held ? " (held)" : "", (unsigned long long)m_endSeq,
             (unsigned long long)m_endSent,
             m_tok == kNone ? "idle" : m_tok == kRunning ? "waiting for the runtime" : "done waiting",
             (unsigned long long)m_tokFrame);
    return b;
}

void WaitShift::maybeLog(int64_t now) {
    if (!m_windowStart) m_windowStart = now;
    if (now - m_windowStart < 10 * m_freq) return;
    if (now - m_windowStart < 20 * m_freq) {
        if (m_late)
            logf("pacing: %s these 10 s: %d frames held back, %.1f ms on average", mode().c_str(), m_late,
                 m_lateMs / m_late);
        if (m_earlyN)
            logf("pacing: %s these 10 s: %d frames let go without waiting for the runtime (%.1f ms "
                 "before it on average); %d of %d had a display time more than 1 ms from the runtime's; xrBeginFrame "
                 "held %d times; xrEndFrame waited for the runtime %d times, %.1f ms on average; %d not handed in",
                 mode().c_str(), m_earlyN, m_headMs / m_earlyN, m_off, m_handed, m_heldN, m_endWaits,
                 m_endWaits ? m_endWaitMs / m_endWaits : 0.0, m_drops);
        if (m_beats && m_auto)
            logf("pacing: aimed at %.1f ms ahead at the end of these 10 s: %d frames, %.1f ms wait on average; %d calls came more "
                 "than 1 ms after the start (%.1f ms on average, %.1f at most); the runtime's answers jumped a refresh later %d "
                 "times, earlier %d times",
                 aheadWith(maxWaitNow(), m_periodMs), m_beats, m_levelSum / m_beats, m_lateCalls,
                 m_lateCalls ? m_lateSum / m_lateCalls : 0.0, m_lateMax, m_ups, m_downs);
        else if (m_beats)
            logf("pacing: steady beat these 10 s: %d frames, %.1f ms wait on average; %d calls came more than 1 ms late "
                 "(%.1f ms on average, %.1f at most); %d came after the beat; back on time after %.1f frames on average",
                 m_beats, m_levelSum / m_beats, m_lateCalls, m_lateCalls ? m_lateSum / m_lateCalls : 0.0, m_lateMax,
                 m_broken, m_lateRuns ? double(m_lateRunFrames) / m_lateRuns : 0.0);
        if (m_gpuN)
            logf("pacing: GPU these 10 s: %d frames timed, the slowest 10%% up to %.1f ms later than usual; %.1f ms of the wait "
                 "given up for them now",
                 m_gpuN, m_gpuLate, m_room.load());
    }
    m_gpuN = 0;
    m_gpuLate = 0;
    m_windowStart = now;
    m_frames = m_late = m_earlyN = m_heldN = m_endWaits = m_off = m_handed = m_drops = 0;
    m_lateMs = m_endWaitMs = m_headMs = 0;
    m_beats = m_lateCalls = m_broken = m_lateRuns = m_lateRunFrames = 0;
    m_lateSum = m_lateMax = m_levelSum = 0;
    m_ups = m_downs = 0;
}

}  // namespace bitxr
