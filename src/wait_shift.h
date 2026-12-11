#pragma once
// Frame pacing experiment ([pacing] wait_shift_ms, live): lets xrWaitFrame
// return to the app later or earlier than the runtime releases it.
//
// Later (> 0): after the runtime releases the app, hold it that much longer.
// The display time stays the runtime's.
//
// Earlier (< 0): the runtime's xrWaitFrame runs on a worker thread, and the
// app is let go at (the runtime's previous release + one period + shift), or
// as soon as the runtime releases, whichever comes first. A frame let go early
// gets the display time the runtime is expected to give (the previous one plus
// one period). OpenXR needs the runtime's xrWaitFrame done before its
// xrBeginFrame, so if it isn't yet, the app's xrBeginFrame returns at once and
// is handed to the runtime at xrEndFrame, which waits for the runtime's
// xrWaitFrame if it must; then the runtime gets xrBeginFrame and xrEndFrame in
// order, with the runtime's own display time.
//
// 0: xrWaitFrame goes straight to the runtime, as without this.
//
// A summary goes to the log every 10 seconds while the shift isn't 0.

#include <openxr/openxr.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace bitxr {

class WaitShift {
public:
    using WaitFn = XrResult(XRAPI_PTR*)(XrSession, const XrFrameWaitInfo*, XrFrameState*);
    using BeginFn = XrResult(XRAPI_PTR*)(XrSession, const XrFrameBeginInfo*);

    static WaitShift& get();
    void setMs(float ms);  // clamped to -10..10
    float ms() const { return m_ms.load(std::memory_order_relaxed); }

    // In place of the runtime's xrWaitFrame. *releaseQpc: when the app was let go.
    XrResult wait(WaitFn next, XrSession session, const XrFrameWaitInfo* info, XrFrameState* state,
                  int64_t* releaseQpc);
    // In place of the runtime's xrBeginFrame: held back if this frame's
    // runtime xrWaitFrame still runs on the worker.
    XrResult begin(BeginFn next, XrSession session, const XrFrameBeginInfo* info);
    // Before the runtime's xrEndFrame: a held-back xrBeginFrame goes to the
    // runtime now, after waiting for its xrWaitFrame.
    XrResult beforeEnd(BeginFn next);
    // The display time to hand the runtime at xrEndFrame for the app's one.
    int64_t displayFor(int64_t appDisplay);
    // Waits for the worker; before xrDestroySession.
    void drain();

private:
    WaitShift() = default;
    void worker();
    void napUntil(int64_t deadline, bool untilDone);  // untilDone: stop once the worker is done
    void maybeLog(int64_t now);  // m_mutex held
    XrResult sendDeferred(BeginFn next);  // next null: the one begin() got

    std::atomic<float> m_ms{0};
    int64_t m_freq = 0;

    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_started = false;  // the worker thread

    // The job for the worker: one runtime xrWaitFrame at a time.
    bool m_job = false;
    std::atomic<bool> m_busy{false};
    WaitFn m_next = nullptr;
    XrSession m_session = XR_NULL_HANDLE;
    XrFrameWaitInfo m_info{XR_TYPE_FRAME_WAIT_INFO};
    bool m_hasInfo = false;
    XrFrameState m_state{XR_TYPE_FRAME_STATE};
    XrResult m_res = XR_SUCCESS;
    uint64_t m_jobSeq = 0;

    // Frames the app was let go, and frames whose runtime xrWaitFrame is done
    // (counted the same way: frame k's runtime xrBeginFrame needs done >= k).
    uint64_t m_waitSeq = 0, m_doneSeq = 0, m_beginSeq = 0;
    XrResult m_beginRes[8] = {};  // by seq % 8: result for a frame let go early

    // The runtime's last release, for the next early release.
    int64_t m_lastRelease = 0;
    XrFrameState m_last{XR_TYPE_FRAME_STATE};
    bool m_haveLast = false;

    // A frame let go early, waiting for its runtime display time.
    bool m_pending = false;
    int64_t m_pendingDisplay = 0, m_pendingRelease = 0;
    // An xrBeginFrame held back until xrEndFrame.
    bool m_deferred = false;
    uint64_t m_deferredSeq = 0;
    XrSession m_deferredSession = XR_NULL_HANDLE;
    XrFrameBeginInfo m_deferredInfo{XR_TYPE_FRAME_BEGIN_INFO};
    bool m_deferredHasInfo = false;
    BeginFn m_beginNext = nullptr;
    XrResult m_sentRes = XR_SUCCESS;  // the held-back xrBeginFrame's result, once sent
    std::mutex m_sendMutex;

    struct Pair {
        int64_t app = 0, runtime = 0;
    };
    Pair m_pairs[8];
    int m_pairNext = 0;

    // 10 s window.
    int64_t m_windowStart = 0;
    int m_frames = 0, m_early = 0, m_runtimeFirst = 0, m_mismatch = 0, m_late = 0, m_deferredBegins = 0, m_endWaits = 0,
        m_failed = 0;
    double m_earlyMs = 0, m_lateMs = 0, m_endWaitMs = 0;
};

}  // namespace bitxr
