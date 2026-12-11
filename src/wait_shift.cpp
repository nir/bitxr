#include "wait_shift.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>

#include "log.h"

namespace bitxr {

namespace {

int64_t qpcNow() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

}  // namespace

WaitShift& WaitShift::get() {
    static WaitShift s;
    return s;
}

void WaitShift::setMs(float ms) {
    if (!std::isfinite(ms)) ms = 0;
    ms = std::clamp(ms, -10.0f, 10.0f);
    float old = m_ms.exchange(ms);
    if (old != ms) logf("pacing: wait shift %+.1f ms%s", ms, ms == 0 ? " (off)" : "");
}

// Sleeps until `deadline` (QPC) or until the worker is done, whichever comes
// first: short high-resolution naps, then a spin for the last half millisecond.
void WaitShift::napUntil(int64_t deadline, bool untilDone) {
    thread_local HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const int64_t half = m_freq / 2000;  // 0.5 ms
    for (;;) {
        int64_t now = qpcNow();
        if (now >= deadline || (untilDone && !m_busy.load(std::memory_order_acquire))) return;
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

void WaitShift::worker() {
    std::unique_lock lock(m_mutex);
    for (;;) {
        m_cv.wait(lock, [&] { return m_job; });
        m_job = false;
        WaitFn next = m_next;
        XrSession session = m_session;
        XrFrameWaitInfo info = m_info;
        bool hasInfo = m_hasInfo;
        uint64_t seq = m_jobSeq;
        lock.unlock();
        XrFrameState st{XR_TYPE_FRAME_STATE};
        XrResult res = next(session, hasInfo ? &info : nullptr, &st);
        int64_t t = qpcNow();
        lock.lock();
        m_state = st;
        m_res = res;
        if (XR_SUCCEEDED(res)) {
            m_last = st;
            m_lastRelease = t;
            m_haveLast = true;
        }
        if (m_pending) {  // the app was let go before this finished
            m_pending = false;
            m_beginRes[seq % 8] = res;
            if (XR_SUCCEEDED(res)) {
                m_pairs[m_pairNext] = {m_pendingDisplay, st.predictedDisplayTime};
                m_pairNext = (m_pairNext + 1) % 8;
                if (std::llabs(st.predictedDisplayTime - m_pendingDisplay) > 1000000) m_mismatch++;
                m_earlyMs += double(t - m_pendingRelease) * 1000.0 / double(m_freq);
            } else {
                m_failed++;
            }
        }
        m_doneSeq = seq;
        m_busy.store(false, std::memory_order_release);
        m_cv.notify_all();
    }
}

XrResult WaitShift::wait(WaitFn next, XrSession session, const XrFrameWaitInfo* info, XrFrameState* state,
                         int64_t* releaseQpc) {
    if (!m_freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        m_freq = f.QuadPart;
    }
    const float shift = ms();
    {
        // A frame still on the worker (the app came back before the runtime let
        // its last frame go): finish it first, the runtime takes one at a time.
        std::unique_lock lock(m_mutex);
        m_cv.wait(lock, [&] { return !m_busy.load(); });
    }

    if (shift >= 0 || !state) {
        // Just moved off a minus shift: a held-back xrBeginFrame must reach the
        // runtime before its xrWaitFrame can return.
        sendDeferred(nullptr);
        XrResult res = next(session, info, state);
        int64_t t = qpcNow();
        int64_t release = t;
        if (XR_SUCCEEDED(res) && shift > 0) {
            int64_t until = t + int64_t(double(shift) * double(m_freq) / 1000.0);
            napUntil(until, false);
            release = qpcNow();
        }
        std::lock_guard lock(m_mutex);
        if (XR_SUCCEEDED(res)) {
            if (state) {
                m_last = *state;
                m_lastRelease = t;
                m_haveLast = true;
            }
            m_doneSeq = ++m_waitSeq;
            m_beginRes[m_waitSeq % 8] = XR_SUCCESS;
            if (shift > 0) {
                m_frames++;
                m_late++;
                m_lateMs += double(release - t) * 1000.0 / double(m_freq);
            }
        }
        *releaseQpc = release;
        if (shift > 0) maybeLog(release);
        return res;
    }

    // Earlier: the runtime's xrWaitFrame on the worker.
    int64_t deadline;
    int64_t steps = 1;  // refreshes after the last runtime display time, for the guess
    {
        std::lock_guard lock(m_mutex);
        if (!m_started) {  // detached: a static's joinable thread would end the process at exit
            std::thread([this] { worker(); }).detach();
            m_started = true;
        }
        m_next = next;
        m_session = session;
        m_hasInfo = info != nullptr;
        if (info) {
            m_info = *info;
            m_info.next = nullptr;
        }
        m_jobSeq = m_waitSeq + 1;
        m_busy.store(true);
        m_job = true;
        const int64_t now = qpcNow();
        const int64_t period = m_haveLast ? int64_t(double(m_last.predictedDisplayPeriod) * double(m_freq) / 1e9) : 0;
        // From the last release; after a long gap (a stall), let go at once
        // with the refresh that is due now. Never wait for the runtime here
        // once a frame was let go early: its xrBeginFrame may be held until
        // the app's xrEndFrame, which may come only after this returns, and
        // the runtime's xrWaitFrame can't finish before that xrBeginFrame.
        if (m_haveLast && period > 0 && now - m_lastRelease < 3 * period) {
            deadline = m_lastRelease + period + int64_t(double(shift) * double(m_freq) / 1000.0);
        } else if (m_haveLast && period > 0) {
            deadline = now;
            steps = std::max<int64_t>(1, (now - m_lastRelease + period / 2) / period);
        } else {
            deadline = INT64_MAX;  // nothing let go early yet
        }
    }
    m_cv.notify_all();
    if (deadline == INT64_MAX) {
        sendDeferred(nullptr);
        std::unique_lock lock(m_mutex);
        m_cv.wait(lock, [&] { return !m_busy.load(); });
    } else {
        napUntil(deadline, true);
    }

    std::lock_guard lock(m_mutex);
    const int64_t t = qpcNow();
    *releaseQpc = t;
    m_frames++;
    if (!m_busy.load()) {  // the runtime let it go first
        XrResult res = m_res;
        XrStructureType type = state->type;
        void* chain = state->next;
        *state = m_state;
        state->type = type;
        state->next = chain;
        if (XR_SUCCEEDED(res)) {
            m_doneSeq = ++m_waitSeq;
            m_beginRes[m_waitSeq % 8] = XR_SUCCESS;
        } else {
            m_doneSeq = m_waitSeq;  // no frame for the app: no xrBeginFrame to come
        }
        m_runtimeFirst++;
        maybeLog(t);
        return res;
    }
    // Let go early, with the display time the runtime is expected to give.
    ++m_waitSeq;
    state->predictedDisplayTime = m_last.predictedDisplayTime + steps * m_last.predictedDisplayPeriod;
    state->predictedDisplayPeriod = m_last.predictedDisplayPeriod;
    state->shouldRender = m_last.shouldRender;
    m_pending = true;
    m_pendingDisplay = state->predictedDisplayTime;
    m_pendingRelease = t;
    m_early++;
    maybeLog(t);
    return XR_SUCCESS;
}

XrResult WaitShift::begin(BeginFn next, XrSession session, const XrFrameBeginInfo* info) {
    {
        std::lock_guard lock(m_mutex);
        if (m_beginSeq < m_waitSeq) {
            const uint64_t k = ++m_beginSeq;
            if (m_doneSeq < k) {
                // The runtime hasn't let this frame go yet: hand xrBeginFrame on
                // at xrEndFrame, after the app's work for the frame is in.
                m_deferred = true;
                m_beginNext = next;
                m_sentRes = XR_SUCCESS;
                m_deferredSeq = k;
                m_deferredSession = session;
                m_deferredHasInfo = info != nullptr;
                if (info) {
                    m_deferredInfo = *info;
                    m_deferredInfo.next = nullptr;
                }
                return XR_SUCCESS;
            }
            if (XR_FAILED(m_beginRes[k % 8])) return m_beginRes[k % 8];
        }
    }
    return next(session, info);
}

XrResult WaitShift::beforeEnd(BeginFn next) {
    XrResult res = sendDeferred(next);
    std::lock_guard lock(m_mutex);
    m_sentRes = XR_SUCCESS;  // reported once, with this frame
    return res;
}

// A held-back xrBeginFrame goes to the runtime: at the app's xrEndFrame, or
// earlier from xrWaitFrame when that is about to wait for the runtime (whose
// xrWaitFrame can't finish before it). m_sendMutex keeps the two in order.
XrResult WaitShift::sendDeferred(BeginFn next) {
    std::lock_guard send(m_sendMutex);
    std::unique_lock lock(m_mutex);
    if (!m_deferred) return m_sentRes;  // nothing held, or sent already (its result)
    m_deferred = false;
    const uint64_t k = m_deferredSeq;
    if (m_doneSeq < k) {
        const int64_t t0 = qpcNow();
        m_cv.wait(lock, [&] { return m_doneSeq >= k; });
        m_endWaitMs += double(qpcNow() - t0) * 1000.0 / double(m_freq);
        m_endWaits++;
    }
    m_deferredBegins++;
    if (XR_FAILED(m_beginRes[k % 8])) return m_sentRes = m_beginRes[k % 8];
    XrSession session = m_deferredSession;
    XrFrameBeginInfo info = m_deferredInfo;
    bool hasInfo = m_deferredHasInfo;
    BeginFn fn = next ? next : m_beginNext;
    lock.unlock();
    XrResult res = fn ? fn(session, hasInfo ? &info : nullptr) : XR_SUCCESS;
    lock.lock();
    m_sentRes = XR_FAILED(res) ? res : XR_SUCCESS;
    return m_sentRes;
}

int64_t WaitShift::displayFor(int64_t appDisplay) {
    std::lock_guard lock(m_mutex);
    for (const Pair& p : m_pairs)
        if (p.app == appDisplay && p.runtime) return p.runtime;
    return appDisplay;
}

void WaitShift::drain() {
    sendDeferred(nullptr);
    std::unique_lock lock(m_mutex);
    m_cv.wait_for(lock, std::chrono::seconds(2), [&] { return !m_busy.load(); });
    m_pending = false;
    m_deferred = false;
    m_sentRes = XR_SUCCESS;
    m_beginSeq = m_waitSeq = m_doneSeq;
    m_haveLast = false;
}

void WaitShift::maybeLog(int64_t now) {
    if (!m_windowStart) m_windowStart = now;
    if (now - m_windowStart < 10 * m_freq) return;
    if (m_frames) {
        const float shift = ms();
        if (m_late)
            logf("pacing: wait shift %+.1f ms these 10 s: %d frames held back, %.1f ms on average", shift, m_late,
                 m_lateMs / m_late);
        if (m_early || m_runtimeFirst)
            logf("pacing: wait shift %+.1f ms these 10 s: %d frames let go early (%.1f ms before the runtime on "
                 "average), %d let go by the runtime first, %d with a different display time from the runtime, %d "
                 "failed; xrBeginFrame held to xrEndFrame %d times, xrEndFrame waited for the runtime %d times, %.1f ms "
                 "on average",
                 shift, m_early, m_early ? m_earlyMs / m_early : 0.0, m_runtimeFirst, m_mismatch, m_failed,
                 m_deferredBegins, m_endWaits, m_endWaits ? m_endWaitMs / m_endWaits : 0.0);
    }
    m_windowStart = now;
    m_frames = m_early = m_runtimeFirst = m_mismatch = m_late = m_deferredBegins = m_endWaits = m_failed = 0;
    m_earlyMs = m_lateMs = m_endWaitMs = 0;
}

}  // namespace bitxr
