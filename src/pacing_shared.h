#pragma once
// Live frame-pacing numbers, published by the layer ([pacing] live=1) in a
// small named shared-memory block and read by the settings app's Pacing page.
// The layer only copies a struct into it a few times a second (no file I/O in
// the frame loop). Seqlock: seq is odd while the layer writes; a reader copies
// the struct and keeps it only if seq was even and unchanged around the copy.

#include <cstdint>

namespace bitxr {

constexpr wchar_t kPacingShmName[] = L"Local\\BitXR.Pacing.v2";

struct PacingShared {
    volatile uint32_t seq;
    uint32_t version;              // 2
    uint64_t updatedMs;            // GetTickCount64 at the last update
    float refreshHz;               // from the runtime's predicted display period
    float fps;                     // frames released per second, last ~10 s
    uint32_t frames;               // frames in the window
    uint32_t missed;               // refreshes missed in the window
    uint64_t missedTotal;          // since pacing was turned on
    uint64_t framesTotal;
    // Over the window, ms: [0] median, [1] the bad end: 95th percentile, or the
    // 5th for waitMs, leadMs and slackMs (where short is bad).
    float waitMs[2];               // time the app was held in xrWaitFrame
    float leadMs[2];               // release -> predicted display time (head start)
    float cpuMs[2];                // release -> xrEndFrame (the app's CPU frame)
    float gpuMs[2];                // the frame's GPU time (xrBeginFrame -> xrEndFrame commands)
    float doneMs[2];               // release -> GPU done (estimate)
    float slackMs[2];              // GPU done -> predicted display time (estimate; < 0: late)
    uint32_t haveDisplayTime;      // 0: runtime can't convert XrTime (lead/slack unknown)
    uint32_t haveGpu;              // 0: no GPU results yet
    float frameFps[2];             // 1000 / release-to-release time: [0] median, [1] at the p95 (slow) frame time
    // Medians over the last (up to) 100 frames just before a missed refresh.
    uint32_t dropFrames;           // how many frames these means cover
    float dropFps;                 // 1000 / median release-to-release time
    float dropMs[6];               // wait, lead, cpu, gpu, done, slack, as above
    float startMs[2];              // release -> GPU reaches the frame (estimate)
    float dropStartMs;
    // Odd frames that need no missed refresh to show as a stutter: counts in
    // the window and since measuring started.
    uint32_t oddWin[4];            // repeated display time, display time not this frame's, view time off, uneven hand-in
    uint64_t oddTotal[4];
    float maxWaitMs;               // longest wait in xrWaitFrame now in force; < 0: no limit (wait_shift.h)
};

// The wait BitXR picks ([pacing] max_wait_auto, wait_shift.h), for the settings
// app's slider. Always published while that is on; each field is written whole.
constexpr wchar_t kAutoWaitShmName[] = L"Local\\BitXR.AutoWait.v1";

struct AutoWaitShared {
    volatile uint64_t updatedMs;  // GetTickCount64, every frame
    volatile float waitMs;
};

}  // namespace bitxr
