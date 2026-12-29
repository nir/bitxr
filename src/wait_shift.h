#pragma once
// Frame pacing experiment ([pacing] wait_shift_ms, live): lets xrWaitFrame
// return to the app later or earlier than the runtime releases it.
//
// Later (> 0): after the runtime releases the app, hold it that much longer.
// The display time stays the runtime's.
//
// Earlier (< 0): the app's xrWaitFrame never waits for the runtime. It returns
// at (the runtime's last release + one period per frame since + shift). The
// display time it returns is the runtime's last one + the time between the
// app's xrWaitFrame call for that frame and this one, as in OpenXR Toolkit's
// turbo mode: it follows the app's own rhythm, not the headset's. (If the
// runtime has answered for this very frame, it is the runtime's.)
// The runtime's own calls run in an order that can't lock up, the one OpenXR
// Toolkit's turbo mode uses:
//   - the runtime's xrWaitFrame for a frame starts, on a worker thread, only
//     once the frame before it has been handed in (xrBeginFrame and xrEndFrame
//     both sent), so the runtime never waits for anything the app still has to
//     do;
//   - the app's xrBeginFrame goes on to the runtime if that wait is done, else
//     it is held until the app's xrEndFrame;
//   - the app's xrEndFrame waits for the runtime's xrWaitFrame (at most a
//     second: then the frame is dropped and the app carries on), and hands the
//     frame in with the runtime's own display time.
// So the app waits at the end of its frame instead of at the start, and can't
// run faster than the runtime lets frames through.
//
// Immediately ([pacing] return_immediately=1, live; overrides the shift): as
// earlier, but the app's xrWaitFrame returns at once, with no guess of when the
// runtime would return. Only an app that already has two frames open waits, for
// the runtime to let the first of them go.
//   With [pacing] max_wait_ms the app's xrWaitFrame waits about that long: less
// latency, and less time in hand for a slow frame. It doesn't wait a fixed time
// after each call but for a steady beat, one refresh after the last one (beat()).
// So the wait is a buffer: a call that comes 3 ms late waits 3 ms less, and the
// frame still starts on the beat. It ends early if the runtime lets the frame go.
//   With [pacing] max_wait_auto=1 BitXR aims at how far ahead of the runtime the
// app is let go: [pacing] auto_t_delta_ms, and up to one refresh when there is trouble. The wait
// follows from that (aim()). answered() learns when the runtime's next answer is
// due; the app is let go that much before it, so an extra frame that has slipped
// in between goes away again, however it got there.
//   autoStep picks how far ahead. It counts in the wait that leaves: a refresh
// minus that. The wait climbs until frames start unevenly in two checks in a row,
// falls a little, remembers that limit, and tries more again only after a while.
//   When the GPU finishes frames later than usual, the wait gives way to them
// (late_room.h). The longest wait is for 72 Hz, and shorter at a higher refresh
// rate by as much as a refresh is.
//
// 0: xrWaitFrame goes straight to the runtime, as without this. After a minus
// shift that takes a frame or so: until the runtime has everything it needs to
// return, frames are still let go without waiting for it.
//
// A summary goes to the log every 10 seconds while the shift isn't 0.

#include <d3d11.h>
#include <openxr/openxr.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "late_room.h"

namespace bitxr {

struct AutoWaitShared;

class WaitShift {
public:
    using WaitFn = XrResult(XRAPI_PTR*)(XrSession, const XrFrameWaitInfo*, XrFrameState*);
    using BeginFn = XrResult(XRAPI_PTR*)(XrSession, const XrFrameBeginInfo*);

    static WaitShift& get();
    void setMs(float ms);  // clamped to -10..10
    float ms() const { return m_ms.load(std::memory_order_relaxed); }
    void setImmediate(bool on);
    // With setImmediate: the app's display times go one refresh further each frame and
    // follow the runtime's by at most 0.1 ms a frame, so a jump of a few ms doesn't show.
    void setSteady(bool on);
    void setMaxWait(float ms, bool automatic);  // with setImmediate; ms clamped to 0..10
    // For the automatic wait: falls to this share of itself, climbs this many ms
    // every 2 s, and tries more than the last limit after this many seconds.
    // Never longer than maxMs at 72 Hz, less at a higher rate, and the app is let
    // go at least tDeltaMs before the runtime's answer (top()).
    void setAuto(float fall, float climbMs, float retrySec, float maxMs, float tDeltaMs);
    // The longest wait now in force, for the settings app; < 0: no limit (the runtime decides).
    float maxWaitNow() const;

    // In place of the runtime's xrWaitFrame. *releaseQpc: when the app was let
    // go. *guessed: the display time is BitXR's, not the runtime's.
    XrResult wait(WaitFn next, XrSession session, const XrFrameWaitInfo* info, XrFrameState* state,
                  int64_t* releaseQpc, bool* guessed);
    // In place of the runtime's xrBeginFrame.
    XrResult begin(BeginFn next, XrSession session, const XrFrameBeginInfo* info);

    struct End {
        bool early = false;      // the frame went through the worker: use `display`
        bool drop = false;       // the runtime didn't let the frame through in time: don't hand it in
        int64_t display = 0;     // the runtime's display time for it
        XrResult res = XR_SUCCESS;  // a failure the app must get instead of xrEndFrame's result
    };
    // Is the frame now being handed in one that went through the worker?
    bool endingEarlyFrame();
    // At the app's xrEndFrame, first: notes when the GPU is done with the frame.
    void markGpu(ID3D11DeviceContext* context);
    // Before the runtime's xrEndFrame. beforeBlocking runs if this has to wait.
    End beforeEnd(BeginFn next, const std::function<void()>& beforeBlocking);
    // After the runtime's xrEndFrame (or instead of it, for a dropped frame).
    void afterEnd();
    // Waits for the worker (at most 2 s) and starts over; when the session ends.
    void drain();
    // One line for the freeze report.
    std::string describe();

private:
    WaitShift() = default;
    void worker();
    void startWait(uint64_t frame);                         // m_mutex held, m_tok == kNone
    void napUntil(int64_t deadline, uint64_t untilFrame);   // or until the runtime lets that frame go
    void maybeLog(int64_t now);                             // m_mutex held
    bool immediate() const { return m_immediate.load(std::memory_order_relaxed); }
    bool earlyMode() const { return immediate() || ms() < 0; }  // don't wait for the runtime in xrWaitFrame
    std::string mode() const;  // for the log
    void autoFrame(uint64_t frame, double spareMs, int64_t display, int64_t now);  // m_mutex held
    void autoStep(int64_t now);                                                     // m_mutex held
    void autoReset();                                                               // m_mutex held
    int64_t beat(int64_t called);  // when to let the app go (QPC); m_mutex held
    void watchOverload(int64_t called);  // m_mutex held
    void gpuDone(uint64_t frame, int64_t qpc);
    void addSlack(uint64_t frame);  // m_mutex held
    int64_t shown(uint64_t frame, int64_t display, int64_t periodNs);  // the display time for the app; m_mutex held
    void setPeriod();               // from m_last; m_mutex held
    // Auto's longest wait: leaves the app at least m_tDelta ahead of the runtime.
    float top() const {
        return std::clamp(m_autoMax.load(std::memory_order_relaxed) * m_scale.load(std::memory_order_relaxed), 0.0f,
                          std::max(m_periodMs.load(std::memory_order_relaxed) - m_tDelta.load(std::memory_order_relaxed), 0.0f));
    }
    // How far ahead of the runtime's answer Auto lets the app go, with this wait. A
    // t-delta of more than a refresh leaves no wait to pick, and counts as it is.
    double aheadWith(double waitMs, double periodMs) const {
        return std::max(periodMs - waitMs, double(m_tDelta.load(std::memory_order_relaxed)));
    }
    void answered(uint64_t frame, int64_t t);      // the runtime let that frame go; m_mutex held
    int64_t aim(uint64_t frame, int64_t called);   // Auto's beat(); m_mutex held
    double level() const;          // the usual wait until the beat, ms; m_mutex held
    bool isEarly(uint64_t frame) const { return m_early[frame % 16] == frame; }

    std::atomic<float> m_ms{0};
    std::atomic<bool> m_immediate{false};
    std::atomic<float> m_maxWait{0};   // set by hand
    std::atomic<bool> m_auto{false};
    std::atomic<float> m_autoWait{0};  // picked by autoStep
    std::atomic<float> m_fall{0.9f}, m_climb{0.5f}, m_retrySec{60}, m_autoMax{10}, m_tDelta{3.9f};
    std::atomic<float> m_scale{1};  // the headset's refresh / 72 Hz's, at most 1
    std::atomic<float> m_periodMs{1000.0f / 72};
    std::atomic<float> m_room{0};   // what Auto gives up of top() for frames the GPU finishes late
    int64_t m_freq = 0;

    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_started = false;  // the worker thread

    // The app's frames, counted from 1: let go, begun, ended, and handed in.
    uint64_t m_waitSeq = 0, m_beginSeq = 0, m_endSeq = 0, m_endSent = 0;
    uint64_t m_early[16] = {};  // the frames that go through the worker, by number % 16

    // The one runtime frame the worker has open: none, its xrWaitFrame running,
    // or done and not handed in yet.
    enum Tok { kNone, kRunning, kDone };
    Tok m_tok = kNone;
    uint64_t m_tokFrame = 0;
    XrFrameState m_tokState{XR_TYPE_FRAME_STATE};
    XrResult m_tokRes = XR_SUCCESS;
    bool m_tokBegun = false;                  // its xrBeginFrame went to the runtime
    std::atomic<uint64_t> m_doneFrame{0};     // the last frame whose wait is done
    bool m_job = false;
    WaitFn m_next = nullptr;
    XrSession m_session = XR_NULL_HANDLE;
    bool m_direct = false;  // the worker's xrWaitFrame failed: let the app see the runtime's own answer

    // The app's xrBeginFrame held until its xrEndFrame.
    bool m_held = false;

    // The runtime's last release.
    bool m_haveLast = false;
    XrFrameState m_last{XR_TYPE_FRAME_STATE};
    int64_t m_lastRelease = 0;
    uint64_t m_lastFrame = 0;
    int64_t m_callQpc[16] = {};  // by frame number % 16: when the app called xrWaitFrame

    // When each frame was let go and with which display time, for the summary.
    struct Given {
        int64_t qpc = 0, display = 0;
    };
    Given m_given[16];

    // shown(): the last display time the app got.
    std::atomic<bool> m_steady{false};
    int64_t m_shown = 0;
    uint64_t m_shownFrame = 0;

    AutoWaitShared* m_shm = nullptr;  // pacing_shared.h
    // When the runtime's answer for each frame was due (m_grid), and when the GPU was
    // done with the frame, by number % 16. Not its display time: VD's jumps by a few ms.
    struct Done {
        uint64_t frame = 0;
        int64_t due = 0, qpc = 0;
    };
    Done m_done[16];
    LateRoom m_lateRoom;
    int m_hz = 72;
    int m_gpuN = 0;  // for the log: frames measured
    double m_gpuLate = 0;
    // autoFrame: the frames since the last step (about 2 s).
    static constexpr int kAutoFrames = 480;
    float m_spare[kAutoFrames] = {};
    int m_spareN = 0, m_lateEnds = 0, m_missed = 0, m_uneven = 0, m_led = 0, m_short = 0;
    int m_badRow = 0, m_goodRow = 0;         // steps in a row with and without trouble
    double m_settled = 0;                    // the wait to come back to after a dip
    double m_limit = 0;                      // the wait that was too long last time; 0 = none known
    double m_settledBefore = 0, m_limitBefore = 0;  // before the trouble now going on
    bool m_dip = false, m_probing = false;   // below m_settled for now; trying more than it
    int64_t m_limitAt = 0;                   // when the limit was last found
    double m_retryTimes = 1;                 // doubles each time trying more fails

    // beat(): when the last frame was due to start, and how long before its beat
    // each of the last calls came (as if the beat had always been where it is now).
    static constexpr int kLevels = 36;
    int64_t m_beat = 0;  // 0: no beat, frames start at once
    float m_levels[kLevels] = {};
    int m_levelN = 0, m_levelAt = 0;
    double m_spareAvg = 5;   // time in hand at xrEndFrame, over the last 8 frames or so
    // answered(): when the runtime's answers come, evened out, and sudden jumps of
    // whole refreshes in that.
    int64_t m_grid = 0, m_gridSeen = 0;  // the answer for m_gridFrame; when the last one really came
    uint64_t m_gridFrame = 0;
    int m_gridN = 0, m_rise = 0;         // answers in a row; those a refresh late
    int64_t m_freezeFrom = 0, m_freezeUntil = 0, m_lastJump = 0;  // no closing of the gap for now
    int m_drop = 0;                      // since the last check: jumps that took a refresh of slack away
    int m_ups = 0, m_downs = 0;          // for the log
    // aim(): when the last frame was due to start, and the wait that left, over the last 32 frames or so.
    int64_t m_aim = 0;
    double m_aimWait = 0;
    // Overload: the app's calls fall behind the headset's refresh. No wait until
    // the app has kept up for a while again.
    static constexpr int kSlips = 240;  // m_hz of them are used: the last second
    float m_slips[kSlips] = {};  // how much later than one refresh each of the last calls came, in refreshes
    int m_slipAt = 0;
    int64_t m_lastCall = 0, m_overloadEnd = 0;
    bool m_overload = false;
    int m_calm = 0;          // frames without falling behind
    double m_calmSec = 2;    // how long that takes to end an overload; doubles if it comes back soon
    // Moving the beat later only helps if the app's calls don't just move with it.
    double m_tryFrom = 0, m_tryMs = 0;  // the usual wait before trying, and how far the beat was moved since
    int m_tryHold = 0;                  // frames left before judging that
    double m_tryUndo = 0;               // ms to move the beat back
    int m_tryLater = 0;                 // frames until the next try
    // For the log: calls that came more than 1 ms later than usual.
    int m_beats = 0, m_lateCalls = 0, m_broken = 0, m_lateRow = 0, m_lateRuns = 0, m_lateRunFrames = 0;
    double m_lateSum = 0, m_lateMax = 0, m_levelSum = 0;
    int64_t m_autoLastEnd = 0, m_autoLastDisplay = 0, m_autoLogged = 0;
    int64_t m_doneQpc = 0;         // when the worker's last xrWaitFrame returned
    int64_t m_releaseQpc[16] = {};  // by frame number % 16: when the app was let go
    bool m_runtimeLed[16] = {};     // the same: the runtime had let the frame go by then

    // 10 s window.
    int64_t m_windowStart = 0;
    int m_frames = 0, m_late = 0, m_earlyN = 0, m_heldN = 0, m_endWaits = 0, m_off = 0, m_handed = 0, m_drops = 0;
    double m_lateMs = 0, m_endWaitMs = 0, m_headMs = 0;
};

}  // namespace bitxr
