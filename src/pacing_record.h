#pragma once
// [pacing] record: every frame's timings to a CSV file next to the log.
//
// The frame loop only copies a small fixed-size row into a queue under a
// mutex (no formatting, no allocation once the buffer has grown, no file
// I/O). A background thread formats the rows and writes them, flushing about
// once a second. If the writer falls behind, rows past 100,000 queued are
// dropped and counted rather than slowing the frame loop.

#include <cstdint>
#include <string>

namespace bitxr {

struct PacingRow {
    char kind;          // 'F' frame, 'D' the frame with this id was dropped (found later)
    uint64_t id;        // xrWaitFrame count
    // QPC ticks (0 = not seen).
    int64_t call, release, begin, end, displayQpc;
    // XrTime, ns (0 = not seen).
    int64_t displayXr, submitXr, locateRender, locateOther;
    // ms, NaN = unknown.
    float gpuStart, gpu, gpuDone;  // CPU-clock estimates, relative to release
    uint32_t odd;       // bit k: PacingShared::oddWin[k] kinds
    uint8_t gpuStatus;  // 1 ready; 0 no query; 2 disjoint; 3 timed out; 4 reversed; 5 no context; 6 no begin
    uint32_t tidWait, tidEnd;
    int64_t vdXr;       // XrTime: the display time VD itself gave (0 = not seen)
};

class PacingRecorder {
public:
    static PacingRecorder& get();
    // Starts a new file in the log's folder; returns its path ("" on failure).
    std::wstring start(int64_t qpcFreq);
    void stop();
    bool on() const { return m_on; }
    void push(const PacingRow& r);

private:
    bool m_on = false;
};

}  // namespace bitxr
