#include "pacing.h"
#include "pacing_record.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "log.h"
#include "wait_shift.h"

namespace bitxr {

using Microsoft::WRL::ComPtr;

namespace {
constexpr uint64_t kWindowMs = 10000;   // stats window
constexpr uint64_t kPublishMs = 250;    // shared memory update
constexpr int kMaxAge = 30;             // frames to wait for GPU results
constexpr size_t kMaxQueries = 512;
const float kNaN = std::numeric_limits<float>::quiet_NaN();

uint64_t nowMs() { return GetTickCount64(); }

// p in [0,1] of the finite values; NaN if none.
float pct(std::vector<float>& v, double p) {
    v.erase(std::remove_if(v.begin(), v.end(), [](float x) { return !std::isfinite(x); }), v.end());
    if (v.empty()) return kNaN;
    size_t k = std::min(v.size() - 1, (size_t)std::lround(p * double(v.size() - 1)));
    std::nth_element(v.begin(), v.begin() + k, v.end());
    return v[k];
}
}  // namespace

Pacing& Pacing::get() {
    static Pacing p;
    return p;
}

void Pacing::recordStart() {
    m_recordTried = nowMs();
    const std::wstring path = PacingRecorder::get().start(m_freq);
    if (!path.empty()) logf("pacing: recording every frame to %ls", path.c_str());
}

void Pacing::configure(bool on, bool live, bool record) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    m_freq = f.QuadPart;
    if (on != m_on) {
        logf(on ? "pacing: on; measuring each frame (release, submit, GPU done, missed refreshes), summary every 10 s"
                : "pacing: off");
        reset();
        m_on = on;
    }
    record = record && on;
    if (record != m_record) {
        m_record = record;
        if (record) recordStart();
        else if (PacingRecorder::get().on()) {
            PacingRecorder::get().stop();
            logf("pacing: recording stopped");
        }
    }
    live = live && on;
    if (live != m_live) {
        m_live = live;
        if (live) openShm();
        else closeShm();
    }
}

void Pacing::setDevice(ID3D11Device* dev) {
    if (dev == m_device.Get()) return;
    reset();
    m_freeStamps.clear();
    m_freeDisjoint.clear();
    m_queries = 0;
    m_device = dev;
}

void Pacing::reset() {
    recycle(m_cur);
    recycle(m_begun);
    for (auto& f : m_pending) recycle(f);
    m_cur = m_begun = Frame{};
    m_haveCur = m_haveBegun = false;
    m_dropIds.clear();
    m_drop.clear();
    m_prevSubmitXr = m_prevEndQpc = m_locateRender = m_locateOther = 0;
    m_odd.clear();
    for (auto& n : m_oddTotal) n = 0;
    m_overlap = 0;
    m_pending.clear();
    m_prevRelease = 0;
    m_samples.clear();
    m_misses.clear();
    m_missedTotal = m_framesTotal = 0;
    m_lastDisplay = m_period = 0;
    m_offCur = m_offPrev = -1e300;
    m_offSince = 0;
    m_lastLog = nowMs();
}

ComPtr<ID3D11Query> Pacing::query(D3D11_QUERY type) {
    auto& pool = type == D3D11_QUERY_TIMESTAMP ? m_freeStamps : m_freeDisjoint;
    ComPtr<ID3D11Query> q;
    if (!pool.empty()) {
        q = std::move(pool.back());
        pool.pop_back();
    } else if (m_device && m_queries < kMaxQueries) {
        D3D11_QUERY_DESC d = {type, 0};
        const HRESULT hr = m_device->CreateQuery(&d, &q);
        if (SUCCEEDED(hr)) m_queries++;
        else if (!m_queryFailLogged) {
            logf("pacing: can't create a GPU query (0x%08X); GPU times unknown", (unsigned)hr);
            m_queryFailLogged = true;
        }
    } else if (!m_queryFailLogged) {
        logf(m_device ? "pacing: all %zu GPU queries in use; GPU times unknown"
                      : "pacing: no D3D11 device for GPU queries (%zu made); GPU times unknown",
             m_queries);
        m_queryFailLogged = true;
    }
    return q;
}

// One line per frame: every dropped frame, and one ordinary frame a second to
// compare them with (the log is written by a background thread). A sampled
// frame found to be dropped later also gets a dropped line, with its id.
void Pacing::logFrame(const char* kind, const Sample& s) {
    logf("pacing: %s frame %llu: since last release %.2f ms, wait %.2f ms, release to display %.2f ms, "
         "release to xrEndFrame %.2f ms, release to GPU start %.2f ms, GPU %.2f ms, release to GPU done %.2f ms, "
         "GPU done to display %.2f ms",
         kind, (unsigned long long)s.id, s.interval, s.wait, s.lead, s.cpu, s.start, s.gpu, s.done, s.slack);
}

void Pacing::addDrop(const Sample& s) {
    logFrame("dropped", s);
    if (PacingRecorder::get().on()) {
        PacingRow r{};
        r.kind = 'D';
        r.id = s.id;
        PacingRecorder::get().push(r);
    }
    m_drop.push_back(s);
    while (m_drop.size() > 100) m_drop.pop_front();
}

void Pacing::recycle(Frame& f) {
    if (f.disjoint) m_freeDisjoint.push_back(std::move(f.disjoint));
    if (f.qb) m_freeStamps.push_back(std::move(f.qb));
    if (f.qe) m_freeStamps.push_back(std::move(f.qe));
}

void Pacing::onWait(int64_t callQpc, int64_t releaseQpc, int64_t displayXr, int64_t periodNs) {
    if (!m_on) return;
    // Missed refreshes: the next display time is more than one period on.
    if (periodNs > 0) {
        m_period = periodNs;
        if (m_lastDisplay && displayXr > m_lastDisplay) {
            const double steps = double(displayXr - m_lastDisplay) / double(periodNs);
            const uint32_t miss = steps > 1.5 ? (uint32_t)std::lround(steps) - 1 : 0;
            if (miss) {
                m_misses.emplace_back(nowMs(), miss);
                m_missedTotal += miss;
                // The frame before the gap is the one that was late.
                bool found = false;
                for (auto it = m_samples.rbegin(); it != m_samples.rend() && it - m_samples.rbegin() < 8; ++it)
                    if (it->id == m_waitSeq) {
                        addDrop(*it);
                        found = true;
                        break;
                    }
                if (!found) {
                    m_dropIds.push_back(m_waitSeq);
                    while (m_dropIds.size() > 16) m_dropIds.pop_front();
                }
            }
        }
        m_lastDisplay = displayXr;
    }
    if (m_haveBegun) m_overlap++;
    recycle(m_cur);  // waited again without beginning the last one
    m_cur = Frame{};
    m_tidWait = GetCurrentThreadId();
    m_cur.call = callQpc;
    m_cur.id = ++m_waitSeq;
    m_cur.release = releaseQpc;
    m_cur.displayXr = displayXr;
    m_cur.tidWait = m_tidWait;
    if (m_prevRelease) m_cur.interval = releaseQpc - m_prevRelease;
    m_prevRelease = releaseQpc;
    int64_t q = 0;
    if (m_toQpc && m_toQpc(displayXr, &q)) m_cur.displayQpc = q;
    m_haveCur = true;
}

void Pacing::onBegin(ID3D11DeviceContext* imm, int64_t qpc) {
    if (!m_on) return;
    recycle(m_begun);  // begun again without ending the last one
    m_begun = m_haveCur ? std::move(m_cur) : Frame{};  // no xrWaitFrame seen: CPU-side numbers unknown
    m_cur = Frame{};
    m_haveCur = false;
    m_haveBegun = true;
    m_tidBegin = GetCurrentThreadId();
    Frame& f = m_begun;
    f.begin = qpc;
    f.noContext = !imm;
    if (!imm) return;
    f.disjoint = query(D3D11_QUERY_TIMESTAMP_DISJOINT);
    f.qb = query(D3D11_QUERY_TIMESTAMP);
    if (f.disjoint && f.qb) {
        imm->Begin(f.disjoint.Get());
        imm->End(f.qb.Get());
    } else {
        recycle(f);
    }
}

void Pacing::onLocate(int64_t displayXr) {
    if (!m_on) return;
    m_tidLocate = GetCurrentThreadId();
    (m_tidLocate == m_tidBegin ? m_locateRender : m_locateOther) = displayXr;
}

void Pacing::onEnd(ID3D11DeviceContext* imm, int64_t qpc, int64_t submitXr, int64_t vdXr) {
    if (!m_on) return;
    // Odd frames, judged as each is handed in.
    if (m_period > 0 && submitXr) {
        const double per = double(m_period);
        const uint64_t at = nowMs();
        auto odd = [&](int kind, const char* what, double v) {
            if (m_haveBegun) m_begun.odd |= 1u << kind;
            m_odd.emplace_back(at, kind);
            m_oddTotal[kind]++;
            if (m_oddLogged < 20) {
                m_oddLogged++;
                logf("pacing: odd frame %llu: %s (%.2f)", (unsigned long long)(m_haveBegun ? m_begun.id : 0), what, v);
            }
        };
        if (m_prevSubmitXr) {
            const double steps = double(submitXr - m_prevSubmitXr) / per;
            if (steps < 0.5) odd(0, "display time handed in again or earlier, refreshes", steps);
        }
        // A skipped refresh moves VD's own times too (counted as dropped);
        // here only a time other than the one VD gave this frame counts.
        if (m_haveBegun && m_begun.displayXr && submitXr != m_begun.displayXr)
            odd(1, "display time not the one given for this frame, refreshes", double(submitXr - m_begun.displayXr) / per);
        const int64_t located = m_locateRender ? m_locateRender : m_locateOther;
        if (m_haveBegun) {
            m_begun.submitXr = submitXr;
            m_begun.vdXr = vdXr;
            m_begun.locateRender = m_locateRender;
            m_begun.locateOther = m_locateOther;
        }
        if (located && std::fabs(double(submitXr - located)) > per * 0.5)
            odd(2, "view drawn for another time than handed in, ms", double(located - submitXr) / 1e6);
        m_locateRender = m_locateOther = 0;
        if (m_prevEndQpc) {
            const double gap = ms(qpc - m_prevEndQpc), perMs = per / 1e6;
            if (gap < perMs * 0.5 || gap > perMs * 1.5) odd(3, "uneven hand-in, ms since the last xrEndFrame", gap);
        }
        m_prevSubmitXr = submitXr;
        m_prevEndQpc = qpc;
    }
    m_tidEnd = GetCurrentThreadId();
    if (m_record && !PacingRecorder::get().on() && nowMs() - m_recordTried >= 1000) recordStart();
    if (m_haveBegun) {
        Frame& f = m_begun;
        f.tidEnd = m_tidEnd;
        f.end = qpc;
        if (imm && f.disjoint) {
            f.qe = query(D3D11_QUERY_TIMESTAMP);
            if (f.qe) imm->End(f.qe.Get());
            imm->End(f.disjoint.Get());
        }
        m_framesTotal++;
        m_pending.push_back(std::move(f));
        m_begun = Frame{};
        m_haveBegun = false;
    }
    if (imm) collect(imm);
    const uint64_t now = nowMs();
    const bool log = now - m_lastLog >= kWindowMs;
    const bool publish = m_shm && now - m_lastPublish >= kPublishMs;
    if (log || publish) summarize(now, log, publish);
    if (log) m_lastLog = now;
    if (publish) m_lastPublish = now;
}

void Pacing::setVdTime(int64_t vdXr) {
    if (m_on && !m_pending.empty()) m_pending.back().vdXr = vdXr;
}

void Pacing::collect(ID3D11DeviceContext* imm) {
    const uint64_t now = nowMs();
    for (auto& f : m_pending) f.age++;
    while (!m_pending.empty()) {
        Frame& f = m_pending.front();
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        UINT64 tb = 0, te = 0;
        bool gpu = f.disjoint && f.qb && f.qe;
        bool ready = !gpu ||
                     (imm->GetData(f.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                      imm->GetData(f.qb.Get(), &tb, sizeof(tb), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                      imm->GetData(f.qe.Get(), &te, sizeof(te), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK);
        if (!ready && f.age < kMaxAge) break;  // not back yet; try next frame
        const int gq = !gpu ? (!f.begin ? 6 : f.noContext ? 5 : 0) : !ready ? 3 : dj.Disjoint || !dj.Frequency ? 2 : te < tb ? 4 : 1;
        m_gq[gq]++;
        gpu = gpu && ready && !dj.Disjoint && dj.Frequency && te >= tb;

        Sample s{now, f.id, kNaN, kNaN, kNaN, kNaN, kNaN, kNaN, kNaN, kNaN};
        if (f.interval > 0) s.interval = (float)ms(f.interval);
        if (f.call && f.release) s.wait = (float)ms(f.release - f.call);
        if (f.release && f.displayQpc) s.lead = (float)ms(f.displayQpc - f.release);
        if (f.release && f.end) s.cpu = (float)ms(f.end - f.release);
        if (gpu) {
            const double toMs = 1000.0 / double(dj.Frequency);
            const double gb = double(tb) * toMs, ge = double(te) * toMs;
            s.gpu = (float)(ge - gb);
            // GPU clock -> CPU ms (see m_offCur).
            if (f.begin) {
                const double off = ms(f.begin) - gb;
                if (!m_offSince || now - m_offSince >= 2000) {
                    m_offPrev = m_offCur;
                    m_offCur = -1e300;
                    m_offSince = now;
                }
                m_offCur = std::max(m_offCur, off);
            }
            const double offset = std::max(m_offCur, m_offPrev);
            if (offset > -1e299) {
                const double doneCpu = ge + offset;  // CPU ms
                if (f.release) {
                    s.done = (float)(doneCpu - ms(f.release));
                    s.start = (float)(gb + offset - ms(f.release));  // the GPU reached xrBeginFrame's timestamp
                }
                if (f.displayQpc) s.slack = (float)(ms(f.displayQpc) - doneCpu);
            }
        }
        m_samples.push_back(s);
        if (PacingRecorder::get().on()) {
            PacingRow r{'F', f.id, f.call, f.release, f.begin, f.end, f.displayQpc, f.displayXr, f.submitXr,
                        f.locateRender, f.locateOther, s.start, s.gpu, s.done, f.odd, (uint8_t)gq, f.tidWait, f.tidEnd,
                        f.vdXr};
            PacingRecorder::get().push(r);
        }
        if (f.id && f.id % 72 == 0) logFrame("sample", s);
        if (auto d = std::find(m_dropIds.begin(), m_dropIds.end(), f.id); f.id && d != m_dropIds.end()) {
            addDrop(s);
            m_dropIds.erase(d);
        }
        recycle(f);
        m_pending.pop_front();
    }
    while (!m_samples.empty() && now - m_samples.front().atMs > kWindowMs) m_samples.pop_front();
    while (!m_misses.empty() && now - m_misses.front().first > kWindowMs) m_misses.pop_front();
    while (!m_odd.empty() && now - m_odd.front().first > kWindowMs) m_odd.pop_front();
}

void Pacing::summarize(uint64_t now, bool log, bool publish) {
    std::vector<float> v;
    v.reserve(m_samples.size());
    // [1] is the bad end: p95, or p5 where short is bad (less slack).
    auto two = [&](float Sample::*m, bool lowIsBad, float out[2]) {
        v.clear();
        for (auto& s : m_samples) v.push_back(s.*m);
        out[0] = pct(v, 0.5);
        out[1] = pct(v, lowIsBad ? 0.05 : 0.95);
    };
    PacingShared p = {};
    p.version = 2;
    p.maxWaitMs = WaitShift::get().maxWaitNow();
    p.updatedMs = now;
    p.refreshHz = m_period > 0 ? float(1e9 / double(m_period)) : 0.0f;
    p.frames = (uint32_t)m_samples.size();
    const double span = m_samples.size() > 1 ? double(m_samples.back().atMs - m_samples.front().atMs) / 1000.0 : 0.0;
    p.fps = span > 0.5 ? float(double(m_samples.size() - 1) / span) : 0.0f;
    for (auto& [t, n] : m_misses) p.missed += n;
    for (auto& [t, k] : m_odd) p.oddWin[k]++;
    for (int k = 0; k < 4; k++) p.oddTotal[k] = m_oddTotal[k];
    p.missedTotal = m_missedTotal;
    p.framesTotal = m_framesTotal;
    two(&Sample::wait, true, p.waitMs);
    two(&Sample::lead, true, p.leadMs);
    two(&Sample::cpu, false, p.cpuMs);
    two(&Sample::gpu, false, p.gpuMs);
    two(&Sample::done, false, p.doneMs);
    two(&Sample::slack, true, p.slackMs);
    two(&Sample::start, false, p.startMs);
    p.haveDisplayTime = std::isfinite(p.leadMs[0]);
    p.haveGpu = std::isfinite(p.gpuMs[0]);
    {
        auto mean = [&](float Sample::*m) {  // the median, so a few long stalls don't dominate
            v.clear();
            for (auto& s : m_drop) v.push_back(s.*m);
            return pct(v, 0.5);
        };
        p.dropFrames = (uint32_t)m_drop.size();
        const float iv = mean(&Sample::interval);
        p.dropFps = iv > 0 ? 1000.0f / iv : kNaN;
        p.dropMs[0] = mean(&Sample::wait);
        p.dropMs[1] = mean(&Sample::lead);
        p.dropMs[2] = mean(&Sample::cpu);
        p.dropMs[3] = mean(&Sample::gpu);
        p.dropMs[4] = mean(&Sample::done);
        p.dropMs[5] = mean(&Sample::slack);
        p.dropStartMs = mean(&Sample::start);
    }
    {
        float iv[2];
        two(&Sample::interval, false, iv);
        p.frameFps[0] = iv[0] > 0 ? 1000.0f / iv[0] : kNaN;
        p.frameFps[1] = iv[1] > 0 ? 1000.0f / iv[1] : kNaN;
    }

    if (publish && m_shm) {
        // Seqlock write: odd while copying.
        const uint32_t seq = m_shm->seq;
        m_shm->seq = seq + 1;
        MemoryBarrier();
        p.seq = seq + 1;
        memcpy((char*)m_shm + sizeof(uint32_t), (const char*)&p + sizeof(uint32_t), sizeof(p) - sizeof(uint32_t));
        MemoryBarrier();
        m_shm->seq = seq + 2;
    }
    if (log) {
        logf("pacing: %.0f Hz, %.1f fps (median %.1f, p95 %.1f), %u frames, %u dropped (%llu in all); median / p95 (p5 for the wait and the times to display): "
             "wait in xrWaitFrame %.2f / %.2f ms, release to display %.2f / %.2f ms, release to xrEndFrame "
             "%.2f / %.2f ms, GPU xrBeginFrame to xrEndFrame %.2f / %.2f ms, release to GPU done %.2f / %.2f ms, "
             "GPU done to display %.2f / %.2f ms; GPU queries: %u ready, %u none, %u disjoint, %u timed out, "
             "%u reversed, %u without a D3D11 context, %u without xrBeginFrame; next frame waited for before xrEndFrame: %u",
             p.refreshHz, p.fps, p.frameFps[0], p.frameFps[1], p.frames, p.missed, (unsigned long long)p.missedTotal, p.waitMs[0], p.waitMs[1],
             p.leadMs[0], p.leadMs[1], p.cpuMs[0], p.cpuMs[1], p.gpuMs[0], p.gpuMs[1], p.doneMs[0], p.doneMs[1],
             p.slackMs[0], p.slackMs[1], m_gq[1], m_gq[0], m_gq[2], m_gq[3], m_gq[4], m_gq[5], m_gq[6], m_overlap);
        logf("pacing: threads calling xrWaitFrame %u, xrBeginFrame %u, xrEndFrame %u, xrLocateViews (last) %u", m_tidWait,
             m_tidBegin, m_tidEnd, m_tidLocate);
        if (p.dropFrames)
            logf("pacing: frames before a missed refresh (median of the last %u): wait %.2f ms, release to display "
                 "%.2f ms, release to xrEndFrame %.2f ms, GPU %.2f ms, release to GPU done %.2f ms, GPU done to "
                 "display %.2f ms",
                 p.dropFrames, p.dropMs[0], p.dropMs[1], p.dropMs[2], p.dropMs[3], p.dropMs[4], p.dropMs[5]);
        logf("pacing: odd frames these 10 s: %u display time repeated, %u display time not this frame's, %u view time off, %u uneven "
             "hand-in", p.oddWin[0], p.oddWin[1], p.oddWin[2], p.oddWin[3]);
        m_oddLogged = 0;
        for (auto& n : m_gq) n = 0;
        m_overlap = 0;
    }
}

void Pacing::openShm() {
    if (m_shm) return;
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(PacingShared), kPacingShmName);
    if (!h) {
        logf("pacing: could not create the live stats block (%lu)", GetLastError());
        return;
    }
    void* view = MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, sizeof(PacingShared));
    if (!view) {
        CloseHandle(h);
        logf("pacing: could not map the live stats block (%lu)", GetLastError());
        return;
    }
    m_shmHandle = h;
    m_shm = static_cast<PacingShared*>(view);
    memset(m_shm, 0, sizeof(PacingShared));
    m_lastPublish = 0;
    logf("pacing: live stats on");
}

void Pacing::closeShm() {
    if (!m_shm) return;
    memset(m_shm, 0, sizeof(PacingShared));
    UnmapViewOfFile(m_shm);
    CloseHandle(m_shmHandle);
    m_shm = nullptr;
    m_shmHandle = nullptr;
    logf("pacing: live stats off");
}

}  // namespace bitxr
