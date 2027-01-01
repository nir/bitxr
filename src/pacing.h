#pragma once
// Frame pacing, step 1: measuring only ([pacing] on). Nothing about when the
// app runs changes.
//
// Per frame: when the app called xrWaitFrame and when the runtime released it,
// xrBeginFrame and xrEndFrame on the CPU, and the frame's GPU work (a
// timestamp at xrBeginFrame and one at xrEndFrame on the immediate context,
// read back frames later without waiting). Missed refreshes come from gaps in
// the runtime's predicted display times. A summary goes to the log every 10 s;
// with [pacing] live, the numbers also go to shared memory (pacing_shared.h)
// for the settings app.
//
// All calls are made with the layer's mutex held.

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <vector>

#include "pacing_shared.h"

namespace bitxr {

class Pacing {
public:
    static Pacing& get();
    void configure(bool on, bool live, bool record);
    bool on() const { return m_on; }
    // XrTime (ns) -> QPC ticks, or false when the runtime can't convert.
    using ToQpc = bool (*)(int64_t xrTime, int64_t* qpc);
    void setToQpc(ToQpc f) { m_toQpc = f; }
    void setDevice(ID3D11Device* dev);
    void onWait(int64_t callQpc, int64_t releaseQpc, int64_t displayXr, int64_t periodNs);
    void onBegin(ID3D11DeviceContext* imm, int64_t qpc);
    // The display time VD gave the frame just ended, when only known after onEnd.
    void setVdTime(int64_t vdXr);
    void onEnd(ID3D11DeviceContext* imm, int64_t qpc, int64_t submitXr, int64_t vdXr);  // vdXr: VD's own
    void onLocate(int64_t displayXr);  // xrLocateViews' display time
    void reset();

private:
    struct Frame {
        int64_t call = 0, release = 0, begin = 0, end = 0;  // QPC; 0 = not seen
        int64_t displayQpc = 0;                             // 0 = unknown
        int64_t displayXr = 0;                              // the runtime's predicted display time
        int64_t interval = 0;                               // release - previous release, QPC
        uint64_t id = 0;                                    // xrWaitFrame count
        bool noContext = false;                             // no D3D11 context at xrBeginFrame
        int64_t submitXr = 0, locateRender = 0, locateOther = 0;  // XrTime handed in / views located for
        int64_t vdXr = 0;                                   // the display time VD itself gave
        uint32_t odd = 0;                                   // PacingRow::odd bits
        uint32_t tidWait = 0, tidEnd = 0;
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint, qb, qe;
        int age = 0;
    };
    struct Sample {
        uint64_t atMs, id;
        float wait, lead, cpu, gpu, done, slack, interval, start;  // ms; NaN = unknown
    };
    double ms(int64_t qpcDelta) const { return double(qpcDelta) * 1000.0 / double(m_freq); }
    Microsoft::WRL::ComPtr<ID3D11Query> query(D3D11_QUERY type);
    void recycle(Frame& f);
    void collect(ID3D11DeviceContext* imm);
    void summarize(uint64_t nowMs, bool log, bool publish);
    void openShm();
    void closeShm();

    std::atomic<bool> m_on{false};  // xrLocateViews asks without the layer's mutex
    bool m_live = false, m_record = false;
    uint64_t m_recordTried = 0;
    void recordStart();
    ToQpc m_toQpc = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    int64_t m_freq = 1;
    // A frame moves from waited (xrWaitFrame returned) to begun (xrBeginFrame)
    // to pending (xrEndFrame). The app may wait for the next frame before it
    // ends this one (OpenXR allows it; DCS does), so each stage has its own slot.
    Frame m_cur;        // waited, not begun
    bool m_haveCur = false;
    Frame m_begun;      // begun, not ended
    bool m_haveBegun = false;
    uint32_t m_overlap = 0;  // since the last log line: next frame waited for before this one ended
    std::deque<Frame> m_pending;  // ended, GPU results not back yet
    std::vector<Microsoft::WRL::ComPtr<ID3D11Query>> m_freeStamps, m_freeDisjoint;
    size_t m_queries = 0;
    // GPU clock -> CPU ms: the largest (CPU time at xrBeginFrame - GPU time of
    // its timestamp) over the last two 2 s windows. The GPU can't run a command
    // before the CPU issued it, so this is the closest bound (exact whenever the
    // GPU was idle at xrBeginFrame).
    double m_offCur = -1e300, m_offPrev = -1e300;
    uint64_t m_offSince = 0;
    // Display times, for missed refreshes.
    int64_t m_lastDisplay = 0, m_period = 0;
    std::deque<Sample> m_samples;                       // last 10 s
    std::deque<std::pair<uint64_t, uint32_t>> m_misses;  // (ms, refreshes missed)
    uint64_t m_missedTotal = 0, m_framesTotal = 0;
    // GPU query outcomes since the last log line (diagnostics).
    uint32_t m_gq[7] = {};  //  // no query, ready, disjoint, timed out, end before begin, no context, no xrBeginFrame
    bool m_queryFailLogged = false;
    int64_t m_prevRelease = 0;
    // Odd frames (see PacingShared::oddWin): last frame handed in, the
    // latest xrLocateViews time, and per-window events (ms, kind).
    int64_t m_prevSubmitXr = 0, m_prevEndQpc = 0;
    // xrLocateViews since the last xrEndFrame: on the render thread (the one
    // calling xrBeginFrame), else on any thread.
    int64_t m_locateRender = 0, m_locateOther = 0;
    uint32_t m_tidLocate = 0;
    std::deque<std::pair<uint64_t, int>> m_odd;
    uint64_t m_oddTotal[4] = {};
    uint32_t m_oddLogged = 0;  // lines written this 10 s (capped)
    uint32_t m_tidWait = 0, m_tidBegin = 0, m_tidEnd = 0;  // calling threads, for the log
    // Dropped frames: the frame before a gap in display times. Its sample may
    // not exist yet when the gap is seen, so its id waits in m_dropIds.
    uint64_t m_waitSeq = 0;
    std::deque<uint64_t> m_dropIds;
    std::deque<Sample> m_drop;  // last 100
    void addDrop(const Sample& s);
    void logFrame(const char* kind, const Sample& s);
    uint64_t m_lastPublish = 0, m_lastLog = 0;
    void* m_shmHandle = nullptr;
    PacingShared* m_shm = nullptr;
};

}  // namespace bitxr
