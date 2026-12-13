#include "wait_shift.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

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
    if (autoChanged && automatic) {  // start over, from no wait up
        std::lock_guard lock(m_mutex);
        m_autoWait = 0;
        m_autoHold = 0;
        m_autoHoldNext = 3;
        m_autoBad = false;
        m_autoClean = 0;
        m_autoLastEnd = 0;
        if (!m_shm)  // kept until the process ends
            if (HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(AutoWaitShared),
                                              kAutoWaitShmName))
                m_shm = static_cast<AutoWaitShared*>(MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, sizeof(AutoWaitShared)));
    }
    if (autoChanged || (changed && !automatic))
        logf("pacing: longest wait in xrWaitFrame: %s", automatic ? "auto" : (std::to_string(ms).substr(0, 4) + " ms").c_str());
}

float WaitShift::maxWaitNow() const {
    if (!immediate()) return -1;
    return m_auto.load(std::memory_order_relaxed) ? m_autoWait.load(std::memory_order_relaxed)
                                                  : m_maxWait.load(std::memory_order_relaxed);
}

// One frame handed in. spareMs: how long its xrEndFrame waited for the runtime,
// or minus how much later than the runtime it came.
void WaitShift::autoFrame(uint64_t k, double spareMs, int64_t display, int64_t now) {
    const int64_t lastEnd = m_autoLastEnd, lastDisplay = m_autoLastDisplay;
    m_autoLastEnd = now;
    m_autoLastDisplay = display;
    if (m_shm && immediate() && m_auto) {
        m_shm->waitMs = m_autoWait;
        m_shm->updatedMs = GetTickCount64();
    }
    if (!immediate() || !m_auto || !lastEnd || double(now - lastEnd) > 0.1 * double(m_freq)) {
        // Off, or the app stopped for a while (loading, a menu): that says nothing about the wait.
        m_spareN = m_lateEnds = m_missed = m_uneven = m_led = 0;
        return;
    }
    const double period = double(m_last.predictedDisplayPeriod);
    if (double(display - lastDisplay) > 1.75 * period) m_missed++;
    if (spareMs < 0) m_lateEnds++;
    const int64_t r1 = m_releaseQpc[k % 16], r0 = m_releaseQpc[(k - 1) % 16];
    if (r0 && r1 && std::fabs(double(r1 - r0) * 1000.0 / double(m_freq) - period / 1e6) > 1.0) m_uneven++;
    if (m_runtimeLed[k % 16]) m_led++;
    m_spare[m_spareN++] = float(spareMs);
    // The full 2 s, or at once when refreshes are missed.
    if (m_spareN == kAutoFrames || m_missed >= 2) autoStep(now);
}

// What counts is how the frames start and whether a refresh is missed. An
// xrEndFrame a few ms after the runtime was ready does no harm by itself: the
// frame is still shown some 40 ms later (seen in DCS with VD). But frames that
// come late most of the time mean the GPU or the app is nearly at its limit.
// Then any wait, even 1 ms, makes the starts uneven, and no wait mostly doesn't
// (DCS: GPU above 92% of the frame). So trouble that isn't slight, or that goes
// on, ends the wait at once instead of step by step.
void WaitShift::autoStep(int64_t now) {
    const int n = m_spareN;
    std::sort(m_spare, m_spare + n);
    const double typical = m_spare[n / 2];
    const float old = m_autoWait;
    double w = old;
    const char* why = nullptr;
    if (m_missed) why = "missed refresh";
    else if (m_uneven * 100 > 3 * n) why = "uneven start rhythm";
    else if (m_led * 20 > n) why = "the runtime was ready before the wait was over";  // its rhythm, not a steady one
    if (why) {
        if (old > 0) {
            w = m_missed >= 2 || m_uneven * 10 > n || m_autoBad ? 0 : old / 2;
            // A while before it tries more again: longer if this happens often.
            m_autoHold = m_autoHoldNext;
            m_autoHoldNext = std::min(m_autoHoldNext * 2, 15);
        } else {
            m_autoHold = 1;  // with no wait at all, the wait wasn't the cause
        }
        m_autoBad = true;
        m_autoClean = 0;
    } else {
        m_autoBad = false;
        if (++m_autoClean >= 15) {  // 30 s without trouble
            m_autoHoldNext = std::max(3, m_autoHoldNext / 2);
            m_autoClean = 0;
        }
        if (typical < 0 && old > 0) {
            w -= 1.0;
            why = "most frames came late";
        } else if (m_autoHold > 0) {
            m_autoHold--;
        } else if (typical > 1) {
            w += typical > 3 ? 1.0 : 0.5;
        }
    }
    w = std::clamp(w, 0.0, 10.0);
    m_autoWait = float(w);
    // Every drop, else every 10 s.
    if (w < old || now - m_autoLogged > 10 * m_freq) {
        logf("pacing: auto wait %.1f ms (was %.1f%s%s); over %d frames: %d uneven starts, %d missed refreshes, the "
             "runtime ready first %d times; time in hand at xrEndFrame %.1f ms median, %.1f ms for the slowest 5%%, %d "
             "too late",
             w, old, why ? ": " : "", why ? why : "", n, m_uneven, m_missed, m_led, m_spare[n / 2], m_spare[n / 20],
             m_lateEnds);
        m_autoLogged = now;
    }
    m_spareN = m_lateEnds = m_missed = m_uneven = m_led = 0;
}

std::string WaitShift::mode() const {
    char b[48];
    if (immediate()) {
        const float w = maxWaitNow();
        if (w <= 0 && !m_auto) return "return immediately";
        snprintf(b, sizeof(b), "wait at most %.1f ms%s", w, m_auto ? " (auto)" : "");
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
            m_lastRelease = t;
            m_lastFrame = m_tokFrame;
            m_haveLast = true;
            m_direct = false;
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
        // At once. With two frames open already: once the runtime has let the first go.
        // It has all it needs for that, so this can't lock up.
        if (k > m_endSent + 2)
            m_cv.wait_for(lock, std::chrono::seconds(1), [&] { return m_tok != kRunning; });
        const float limit = maxWaitNow();
        if (limit > 0) {  // or until the runtime lets this very frame go
            const int64_t until = called + int64_t(double(limit) * double(m_freq) / 1000.0);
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
    } else {
        // The runtime's last display time + the time between the app's calls for
        // that frame and this one (one interval, or two if the app is further ahead).
        const int64_t from = k > m_lastFrame && k - m_lastFrame < 16 ? m_callQpc[m_lastFrame % 16] : 0;
        const int64_t interval =
            from ? int64_t(double(called - from) * 1e9 / double(m_freq)) : m_last.predictedDisplayPeriod;
        state->predictedDisplayTime = m_last.predictedDisplayTime + interval;
        state->predictedDisplayPeriod = m_last.predictedDisplayPeriod;
        state->shouldRender = m_last.shouldRender;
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
    autoFrame(k, double(m_doneQpc - t0) * 1000.0 / double(m_freq), e.display, qpcNow());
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
    }
    m_windowStart = now;
    m_frames = m_late = m_earlyN = m_heldN = m_endWaits = m_off = m_handed = m_drops = 0;
    m_lateMs = m_endWaitMs = m_headMs = 0;
}

}  // namespace bitxr
