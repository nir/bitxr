#include "pacing.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "log.h"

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

void Pacing::configure(bool on, bool live) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    m_freq = f.QuadPart;
    if (on != m_on) {
        logf(on ? "pacing: on; measuring each frame (release, submit, GPU done, missed refreshes), summary every 10 s"
                : "pacing: off");
        reset();
        m_on = on;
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
    m_cur = Frame{};
    m_haveCur = false;
    m_pending.clear();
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
        if (SUCCEEDED(m_device->CreateQuery(&d, &q))) m_queries++;
    }
    return q;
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
            }
        }
        m_lastDisplay = displayXr;
    }
    m_cur = Frame{};
    m_cur.call = callQpc;
    m_cur.release = releaseQpc;
    int64_t q = 0;
    if (m_toQpc && m_toQpc(displayXr, &q)) m_cur.displayQpc = q;
    m_haveCur = true;
}

void Pacing::onBegin(ID3D11DeviceContext* imm, int64_t qpc) {
    if (!m_on) return;
    if (!m_haveCur) {  // no xrWaitFrame seen (shouldn't happen): CPU-side numbers unknown
        m_cur = Frame{};
        m_haveCur = true;
    }
    m_cur.begin = qpc;
    if (!imm) return;
    m_cur.disjoint = query(D3D11_QUERY_TIMESTAMP_DISJOINT);
    m_cur.qb = query(D3D11_QUERY_TIMESTAMP);
    if (m_cur.disjoint && m_cur.qb) {
        imm->Begin(m_cur.disjoint.Get());
        imm->End(m_cur.qb.Get());
    } else {
        m_cur.disjoint.Reset();
        m_cur.qb.Reset();
    }
}

void Pacing::onEnd(ID3D11DeviceContext* imm, int64_t qpc) {
    if (!m_on) return;
    if (m_haveCur) {
        m_cur.end = qpc;
        if (imm && m_cur.disjoint) {
            m_cur.qe = query(D3D11_QUERY_TIMESTAMP);
            if (m_cur.qe) imm->End(m_cur.qe.Get());
            imm->End(m_cur.disjoint.Get());
        }
        m_framesTotal++;
        m_pending.push_back(std::move(m_cur));
        m_cur = Frame{};
        m_haveCur = false;
    }
    if (imm) collect(imm);
    const uint64_t now = nowMs();
    const bool log = now - m_lastLog >= kWindowMs;
    const bool publish = m_shm && now - m_lastPublish >= kPublishMs;
    if (log || publish) summarize(now, log, publish);
    if (log) m_lastLog = now;
    if (publish) m_lastPublish = now;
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
        gpu = gpu && ready && !dj.Disjoint && dj.Frequency && te >= tb;

        Sample s{now, kNaN, kNaN, kNaN, kNaN, kNaN, kNaN};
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
                if (f.release) s.done = (float)(doneCpu - ms(f.release));
                if (f.displayQpc) s.slack = (float)(ms(f.displayQpc) - doneCpu);
            }
        }
        m_samples.push_back(s);
        if (f.disjoint) m_freeDisjoint.push_back(std::move(f.disjoint));
        if (f.qb) m_freeStamps.push_back(std::move(f.qb));
        if (f.qe) m_freeStamps.push_back(std::move(f.qe));
        m_pending.pop_front();
    }
    while (!m_samples.empty() && now - m_samples.front().atMs > kWindowMs) m_samples.pop_front();
    while (!m_misses.empty() && now - m_misses.front().first > kWindowMs) m_misses.pop_front();
}

void Pacing::summarize(uint64_t now, bool log, bool publish) {
    std::vector<float> v;
    v.reserve(m_samples.size());
    auto two = [&](float Sample::*m, bool lowIsBad, float out[2]) {
        v.clear();
        for (auto& s : m_samples) v.push_back(s.*m);
        out[0] = pct(v, 0.5);
        out[1] = pct(v, lowIsBad ? 0.05 : 0.95);
    };
    PacingShared p = {};
    p.version = 1;
    p.updatedMs = now;
    p.refreshHz = m_period > 0 ? float(1e9 / double(m_period)) : 0.0f;
    p.frames = (uint32_t)m_samples.size();
    const double span = m_samples.size() > 1 ? double(m_samples.back().atMs - m_samples.front().atMs) / 1000.0 : 0.0;
    p.fps = span > 0.5 ? float(double(m_samples.size() - 1) / span) : 0.0f;
    for (auto& [t, n] : m_misses) p.missed += n;
    p.missedTotal = m_missedTotal;
    p.framesTotal = m_framesTotal;
    two(&Sample::wait, false, p.waitMs);
    two(&Sample::lead, true, p.leadMs);
    two(&Sample::cpu, false, p.cpuMs);
    two(&Sample::gpu, false, p.gpuMs);
    two(&Sample::done, false, p.doneMs);
    two(&Sample::slack, true, p.slackMs);
    p.haveDisplayTime = std::isfinite(p.leadMs[0]);
    p.haveGpu = std::isfinite(p.gpuMs[0]);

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
        logf("pacing: %.0f Hz, %.1f fps, %u frames, %u refreshes missed (%llu in all); median / worst 5%%: "
             "held in xrWaitFrame %.2f / %.2f ms, released %.2f / %.2f ms before display, CPU (release -> "
             "xrEndFrame) %.2f / %.2f ms, GPU %.2f / %.2f ms, release -> GPU done %.2f / %.2f ms, GPU done %.2f / "
             "%.2f ms before display",
             p.refreshHz, p.fps, p.frames, p.missed, (unsigned long long)p.missedTotal, p.waitMs[0], p.waitMs[1],
             p.leadMs[0], p.leadMs[1], p.cpuMs[0], p.cpuMs[1], p.gpuMs[0], p.gpuMs[1], p.doneMs[0], p.doneMs[1],
             p.slackMs[0], p.slackMs[1]);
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
