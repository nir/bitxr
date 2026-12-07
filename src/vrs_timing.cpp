// Per-pass GPU timing for vrs_trace=3.
//
// While it is on, the render-target hook ends a timestamp query in the app's
// own command stream at every bind, on whatever context the app binds on
// (immediate or deferred). A pass's GPU time is the gap from its bind to the
// next bind on the same context; the last pass on the immediate context ends
// at a timestamp oxring adds in xrEndFrame. Results are read back frames later
// without waiting, summed per pass type over an interval, and logged.
//
// With vrs_trace != 3 none of this runs: no queries exist and the hook only
// checks one more atomic.

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <numeric>

#include "log.h"
#include "vrs.h"

namespace oxring {

using Microsoft::WRL::ComPtr;

namespace {
constexpr size_t kMaxStampsPerFrame = 4096;
constexpr size_t kMaxQueries = 64 * 1024;
constexpr int kMaxAge = 30;      // frames to wait for a frame's results before giving up
constexpr int kMaxLines = 40;    // pass types listed per summary
constexpr double kMaxGapMs = 1000.0;  // longer gaps are not a pass (e.g. a context reused much later)
}  // namespace

void Vrs::stampBind(ID3D11DeviceContext* ctx, const char* key) {
    if (!m_cur.disjoint) return;
    auto known = m_timedCtx.find(ctx);
    if (known == m_timedCtx.end()) {
        // Other devices in the process (e.g. Virtual Desktop's mirror window)
        // render on their own clock and can't use this device's queries.
        ComPtr<ID3D11Device> dev;
        ctx->GetDevice(&dev);
        int kind = dev.Get() != m_device.Get()                          ? kForeign
                   : ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED ? kDeferred
                                                                     : kImmediate;
        known = m_timedCtx.emplace(ctx, kind).first;
        logf("timing: context %p: %s", (void*)ctx,
             kind == kForeign    ? "another D3D11 device (not the one the app gave OpenXR), not timed"
             : kind == kDeferred ? "the app's device, deferred"
                                 : "the app's device, immediate");
    }
    if (known->second == kForeign) return;
    if (m_cur.stamps.size() >= kMaxStampsPerFrame) {
        m_tSkipped++;
        return;
    }
    ComPtr<ID3D11Query> q;
    if (!m_freeStamps.empty()) {
        q = std::move(m_freeStamps.back());
        m_freeStamps.pop_back();
    } else {
        D3D11_QUERY_DESC d = {D3D11_QUERY_TIMESTAMP, 0};
        if (m_queries >= kMaxQueries || FAILED(m_device->CreateQuery(&d, &q))) {
            m_tSkipped++;
            return;
        }
        m_queries++;
    }
    int k;
    if (auto it = m_typeIdx.find(key); it != m_typeIdx.end()) {
        k = it->second;
    } else {
        k = (int)m_types.size();
        m_types.push_back(PassType{key});
        m_typeIdx[key] = k;
    }
    ctx->End(q.Get());
    m_cur.stamps.push_back({std::move(q), ctx, k});
}

void Vrs::endFrame() {
    if (!m_ready) return;
    std::lock_guard lock(m_mutex);
    ComPtr<ID3D11DeviceContext> imm;
    m_device->GetImmediateContext(&imm);
    loadFrame(imm.Get());
    if (!m_timingWanted && !m_cur.disjoint && m_timed.empty()) return;  // dormant
    const unsigned long long now = GetTickCount64();

    // Close this frame.
    if (m_cur.disjoint) {
        imm->End(m_cur.end.Get());
        imm->End(m_cur.disjoint.Get());
        m_timed.push_back(std::move(m_cur));
        m_cur = TimedFrame{};
    }

    // Open the next one.
    if (m_timingWanted) {
        if (!m_timing) {
            logf("timing: on; per-pass GPU times every %.0f s until vrs_trace changes",
                 m_cfg.statsIntervalSec > 0 ? m_cfg.statsIntervalSec : 10.0f);
            m_tWindowStart = now;
        }
        TimedFrame f;
        if (!m_freeDisjoint.empty()) {
            f.disjoint = std::move(m_freeDisjoint.back());
            m_freeDisjoint.pop_back();
        } else {
            D3D11_QUERY_DESC d = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            m_device->CreateQuery(&d, &f.disjoint);
        }
        if (!m_freeStamps.empty()) {
            f.end = std::move(m_freeStamps.back());
            m_freeStamps.pop_back();
        } else {
            D3D11_QUERY_DESC d = {D3D11_QUERY_TIMESTAMP, 0};
            if (SUCCEEDED(m_device->CreateQuery(&d, &f.end))) m_queries++;
        }
        if (f.disjoint && f.end) {
            imm->Begin(f.disjoint.Get());
            m_cur = std::move(f);
            m_timing = true;
        } else {
            logf("timing: could not create timestamp queries");
            m_timing = false;
        }
    } else if (m_timing) {
        m_timing = false;
    }

    collectTiming(imm.Get(), false);

    const double secs = (now - m_tWindowStart) / 1000.0;
    const double interval = m_cfg.statsIntervalSec > 0 ? m_cfg.statsIntervalSec : 10.0;
    if (m_timingWanted && secs >= interval) {
        logTiming(secs);
        m_tWindowStart = now;
    }
    if (!m_timingWanted && m_timed.empty()) {
        if (m_tFrames || m_tDropped) logTiming(secs);
        releaseTiming();
        logf("timing: off");
    }
}

void Vrs::collectTiming(ID3D11DeviceContext* imm, bool) {
    while (!m_timed.empty()) {
        TimedFrame& f = m_timed.front();
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        UINT64 tEnd = 0;
        // Never flushes or waits: the runtime's frame submission gets the
        // queries to the GPU, and results not back yet are tried next frame.
        bool ready = imm->GetData(f.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                     imm->GetData(f.end.Get(), &tEnd, sizeof(tEnd), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        std::vector<UINT64> t(f.stamps.size(), 0);
        bool all = ready;
        if (ready)
            for (size_t i = 0; i < f.stamps.size(); i++)
                if (imm->GetData(f.stamps[i].q.Get(), &t[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                    t[i] = 0;
                    all = false;
                }
        if (!all && ++f.age < kMaxAge) break;  // not back yet; try again next frame

        if (!ready || dj.Disjoint || !dj.Frequency) {
            m_tDropped++;
        } else {
            const double toMs = 1000.0 / double(dj.Frequency);
            std::vector<double> ms(m_types.size(), 0.0);
            std::vector<uint32_t> binds(m_types.size(), 0);
            double total = 0;
            auto close = [&](size_t j, UINT64 tn) {
                if (tn < t[j]) return;
                double d = double(tn - t[j]) * toMs;
                if (d > kMaxGapMs) return;
                ms[f.stamps[j].key] += d;
                binds[f.stamps[j].key]++;
                total += d;
            };
            std::unordered_map<ID3D11DeviceContext*, size_t> prev;  // last stamp per context
            for (size_t i = 0; i < f.stamps.size(); i++) {
                ID3D11DeviceContext* c = f.stamps[i].ctx;
                if (!t[i]) {  // result never came (e.g. a command list that was not executed)
                    m_tSkipped++;
                    if (prev.erase(c)) m_tUnclosed++;
                    continue;
                }
                if (auto it = prev.find(c); it != prev.end()) close(it->second, t[i]);
                prev[c] = i;
            }
            for (auto& [c, j] : prev) {
                auto it = m_timedCtx.find(c);
                if (it != m_timedCtx.end() && it->second == kImmediate)
                    close(j, tEnd);  // immediate context: ends at xrEndFrame
                else
                    m_tUnclosed++;  // last pass of a deferred context: no end stamp
            }
            for (size_t k = 0; k < ms.size(); k++) {
                if (!binds[k]) continue;
                PassType& p = m_types[k];
                p.binds += binds[k];
                p.frames++;
                p.sum += ms[k];
                p.min = std::min(p.min, ms[k]);
                p.max = std::max(p.max, ms[k]);
            }
            m_tFrames++;
            m_tSum += total;
            m_tMin = std::min(m_tMin, total);
            m_tMax = std::max(m_tMax, total);
        }
        for (auto& s : f.stamps) m_freeStamps.push_back(std::move(s.q));
        m_freeStamps.push_back(std::move(f.end));
        m_freeDisjoint.push_back(std::move(f.disjoint));
        m_timed.pop_front();
    }
}

void Vrs::logTiming(double seconds) {
    int deferred = 0;
    int timed = 0;
    for (auto& [c, k] : m_timedCtx) {
        deferred += k == kDeferred;
        timed += k != kForeign;
    }
    const double frames = double(m_tFrames);
    if (!m_tFrames) {
        logf("timing %.1fs: no frames timed yet (%llu dropped)", seconds, (unsigned long long)m_tDropped);
    } else {
        logf("timing %.1fs: %llu frames (%llu dropped); GPU time between binds per frame avg/min/max "
             "%.2f/%.2f/%.2f ms; %d context(s), %d deferred%s",
             seconds, (unsigned long long)m_tFrames, (unsigned long long)m_tDropped, m_tSum / frames, m_tMin, m_tMax,
             timed, deferred, deferred ? " (their last pass per frame is not timed)" : "");
        if (m_tUnclosed || m_tSkipped)
            logf("timing: %llu passes not timed (no end stamp), %llu binds not stamped or lost",
                 (unsigned long long)m_tUnclosed, (unsigned long long)m_tSkipped);
        logf("timing:  ms/frame  min/max in frames with it   share  binds/frame  in %% of frames  pass type");
        std::vector<int> order;
        for (int k = 0; k < (int)m_types.size(); k++)
            if (m_types[k].frames) order.push_back(k);
        std::sort(order.begin(), order.end(), [&](int a, int b) { return m_types[a].sum > m_types[b].sum; });
        double restSum = 0;
        int rest = 0;
        for (size_t i = 0; i < order.size(); i++) {
            const PassType& p = m_types[order[i]];
            if ((int)i >= kMaxLines) {
                restSum += p.sum;
                rest++;
                continue;
            }
            // ms/frame and share come from sums over the whole interval (share =
            // this type's sum / the sum over all passes).
            logf("timing: %8.3f   %7.3f / %-7.3f            %5.1f%%  %8.1f     %5.0f%%        %s", p.sum / frames,
                 p.min, p.max, m_tSum > 0 ? 100.0 * p.sum / m_tSum : 0.0, p.binds / frames,
                 100.0 * p.frames / frames, p.name.c_str());
        }
        if (rest)
            logf("timing: %8.3f                                %5.1f%%  (%d more pass types)", restSum / frames,
                 m_tSum > 0 ? 100.0 * restSum / m_tSum : 0.0, rest);
    }
    for (auto& p : m_types) p = PassType{p.name};
    m_tFrames = m_tDropped = m_tUnclosed = m_tSkipped = 0;
    m_tSum = m_tMax = 0;
    m_tMin = 1e30;
}

// ------------------------------------------------------------ [effects] adaptive
//
// One disjoint query and two timestamps per frame: the frame's GPU time runs
// from the app's first render-target bind after xrEndFrame to the next
// xrEndFrame. When the GPU is the bottleneck its queue never runs dry, so this
// is the GPU's work for the frame. (When the CPU is, it includes the GPU
// waiting for the CPU and reads high.) Results are read frames later, never
// waiting. Off while vrs_trace=3 times passes, and when neither SSAO nor X is
// foveated.
void Vrs::loadFrame(ID3D11DeviceContext* imm) {
    const bool want = m_cfg.adaptive && m_cfg.vrs && (m_cfg.ssaoFoveate || m_cfg.xFoveate) && !m_timingWanted &&
                      !m_cur.disjoint;
    // Close this frame.
    if (m_load.disjoint) {
        // Never armed by an xrWaitFrame after the last xrEndFrame: the app may
        // wait for the next frame before ending this one (pipelined).
        m_unwaited = m_loadOpen.exchange(false) ? m_unwaited + 1 : 0;
        if (m_waitAfterEnd && m_unwaited >= 30) {
            m_waitAfterEnd = false;
            logf("effects: no xrWaitFrame between xrEndFrame and the next frame; GPU timing starts at xrEndFrame");
        }
        m_loadArmed = false;
        imm->End(m_load.end.Get());
        imm->End(m_load.disjoint.Get());
        m_loadPending.push_back(std::move(m_load));
        m_load = LoadFrame{};
    }
    const unsigned long long now = GetTickCount64();
    if (want && !m_loadOn) {
        m_loadOn = true;
        m_loadMean = -1;
        m_loadSamples = 0;
        m_quietSince = 0;
        m_lastUp = 0;
        m_loadWindowStart = now;
        logf("effects: adaptive on; steps foveated SSAO/X down when the mean GPU frame time goes above %.0f%% of "
             "the display period, back after %.1f s below %.0f%%",
             100 * m_cfg.adaptiveOn, m_cfg.adaptiveQuietSec, 100 * m_cfg.adaptiveOff);
    }
    // Open the next one.
    if (want) {
        LoadFrame f;
        if (!m_loadFree.empty()) {
            f = std::move(m_loadFree.back());
            m_loadFree.pop_back();
        } else {
            D3D11_QUERY_DESC dj = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, ts = {D3D11_QUERY_TIMESTAMP, 0};
            m_device->CreateQuery(&dj, &f.disjoint);
            m_device->CreateQuery(&ts, &f.begin);
            m_device->CreateQuery(&ts, &f.end);
        }
        if (f.disjoint && f.begin && f.end && m_loadPending.size() < 16) {
            f.begun = false;
            f.age = 0;
            f.periodNs = m_periodNs.load(std::memory_order_relaxed);
            imm->Begin(f.disjoint.Get());
            m_load = std::move(f);
            if (m_waitAfterEnd && m_sawWait.load())
                m_loadOpen = true;  // armed when the app's xrWaitFrame returns
            else
                m_loadArmed = true;
        } else if (f.disjoint) {
            m_loadFree.push_back(std::move(f));
        }
    }
    // Collect.
    while (!m_loadPending.empty()) {
        LoadFrame& f = m_loadPending.front();
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        UINT64 t0 = 0, t1 = 0;
        bool ready = imm->GetData(f.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                     imm->GetData(f.end.Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                     (!f.begun || imm->GetData(f.begin.Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK);
        if (!ready && ++f.age < kMaxAge) break;
        if (ready && f.begun && !dj.Disjoint && dj.Frequency && t1 >= t0 && f.periodNs > 0)
            loadResult(double(t1 - t0) * 1000.0 / double(dj.Frequency), f.periodNs / 1e6);
        else if (f.begun)
            m_loadDropped++;
        m_loadFree.push_back(std::move(f));
        m_loadPending.pop_front();
    }
    if (!want && m_loadOn && m_loadPending.empty()) {
        m_loadOn = false;
        if (m_stepDown.exchange(false)) logf("effects: performance mode off (adaptive stopped)");
        logf("effects: adaptive off");
        releaseLoad();
    }
    // A summary per stats interval.
    const double secs = (now - m_loadWindowStart) / 1000.0;
    if (m_loadOn && secs >= (m_cfg.statsIntervalSec > 0 ? m_cfg.statsIntervalSec : 10.0)) {
        if (m_loadFrames)
            logf("effects: GPU %.2f ms avg, %.2f max per frame over %.1f s (budget %.2f ms); performance mode "
                 "%.0f%% of the time%s",
                 m_loadSum / m_loadFrames, m_loadMax, secs, m_periodNs.load() / 1e6,
                 100.0 * m_loadDownFrames / m_loadFrames, m_stepDown.load() ? ", on now" : "");
        else
            logf("effects: no GPU frame times in %.1f s (%llu dropped)", secs, (unsigned long long)m_loadDropped);
        m_loadSum = m_loadMax = 0;
        m_loadFrames = m_loadDownFrames = m_loadDropped = 0;
        m_loadWindowStart = now;
    }
}

namespace {
std::string fmtQuiet(unsigned long long ms) {
    char b[64];
    snprintf(b, sizeof(b), "; stepped up too soon, next step up after %.0f s quiet", ms / 1000.0);
    return b;
}
}  // namespace

void Vrs::loadResult(double ms, double budgetMs) {
    m_loadSum += ms;
    m_loadMax = std::max(m_loadMax, ms);
    m_loadFrames++;
    const unsigned long long now = GetTickCount64();
    // Running mean over about the last 10 frames: single spikes don't count.
    m_loadMean = m_loadMean < 0 ? ms : m_loadMean + 0.1 * (ms - m_loadMean);
    const double mean = m_loadMean;
    if (++m_loadSamples < 10) return;  // let the mean settle first
    const unsigned long long baseQuiet = (unsigned long long)(m_cfg.adaptiveQuietSec * 1000.0f);
    if (!m_stepDown.load()) {
        if (mean > m_cfg.adaptiveOn * budgetMs) {
            m_stepDown = true;
            m_quietSince = 0;
            m_meanAtDown = mean;
            m_saving = -1;
            m_downSince = now;
            // Back down again soon after stepping up: wait longer before the next step up.
            m_quietMs = m_lastUp && now - m_lastUp < 5000 ? std::min<unsigned long long>(m_quietMs * 2, 30000)
                                                          : baseQuiet;
            logf("effects: performance mode on (GPU %.2f ms mean, %.0f%% of the %.2f ms budget)%s", mean,
                 100 * mean / budgetMs, budgetMs,
                 m_quietMs > baseQuiet ? fmtQuiet(m_quietMs).c_str() : "");
        }
    } else {
        m_loadDownFrames++;
        // The mean needs ~10 frames to settle after the switch; then the saving is known.
        if (m_saving < 0 && now - m_downSince >= 500) {
            m_saving = std::max(0.0, m_meanAtDown - mean);
            logf("effects: performance mode saves %.2f ms (%.2f -> %.2f ms)", m_saving, m_meanAtDown, mean);
        }
        const double quality = mean + std::max(0.0, m_saving);  // what quality mode would cost now
        if (m_saving < 0 || quality >= m_cfg.adaptiveOff * budgetMs) {
            m_quietSince = 0;
        } else if (!m_quietSince) {
            m_quietSince = now;
        } else if (now - m_quietSince >= m_quietMs) {
            m_stepDown = false;
            m_lastUp = now;
            logf("effects: performance mode off (GPU %.2f ms mean + %.2f ms saving, under %.2f ms for %.1f s)", mean,
                 m_saving, m_cfg.adaptiveOff * budgetMs, (now - m_quietSince) / 1000.0);
        }
    }
}

void Vrs::releaseLoad() {
    m_loadArmed = false;
    m_loadOpen = false;
    m_load = LoadFrame{};
    m_loadPending.clear();
    m_loadFree.clear();
    m_stepDown = false;
    m_loadOn = false;
}

void Vrs::releaseTiming() {
    m_cur = TimedFrame{};
    m_timed.clear();
    m_freeStamps.clear();
    m_freeDisjoint.clear();
    m_queries = 0;
    m_types.clear();
    m_typeIdx.clear();
    m_timedCtx.clear();
    m_tFrames = m_tDropped = m_tUnclosed = m_tSkipped = 0;
    m_tSum = m_tMax = 0;
    m_tMin = 1e30;
}

}  // namespace oxring
