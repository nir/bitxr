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

#include <nvapi.h>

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
    loadTick();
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
// The load is the driver's GPU utilization: the share of the last second the
// graphics engine was busy, so it is relative to wall time (and so to the
// headset's refresh rate) and doesn't count time the GPU waits for the CPU.
// Sampled every 250 ms from xrEndFrame. OXRING_FAKE_GPU_LOAD (percent)
// replaces it, for tests.
namespace {
std::string fmtQuiet(unsigned long long ms) {
    char b[64];
    snprintf(b, sizeof(b), "; stepped up too soon, next step up after %.0f s", ms / 1000.0);
    return b;
}
constexpr double kMaxSaving = 12.0;  // points; more is a measurement fluke (e.g. a load screen ending)
}  // namespace

void Vrs::loadTick() {
    const bool want = m_cfg.adaptive && m_cfg.vrs && (m_cfg.ssaoFoveate || m_cfg.xFoveate);
    const unsigned long long now = GetTickCount64();
    if (!want) {
        if (m_loadOn) {
            if (m_stepDown.exchange(false)) logf("effects: performance mode off (adaptive stopped)");
            logf("effects: adaptive off");
            releaseLoad();
        }
        return;
    }
    if (!m_loadOn) {
        m_loadOn = true;
        m_loadSamples = 0;
        m_quietSince = 0;
        m_lastUp = 0;
        m_lastSample = 0;
        m_loadWindowStart = now;
        logf("effects: adaptive on; steps foveated SSAO/X down when the GPU load goes above %.0f%%, back when load + "
             "the measured saving stays under %.0f%% for %.1f s",
             100 * m_cfg.adaptiveOn, 100 * m_cfg.adaptiveOff, m_cfg.adaptiveQuietSec);
    }
    if (now - m_lastSample < 250) return;
    m_lastSample = now;

    double pct = -1;
    char fake[32];
    if (GetEnvironmentVariableA("OXRING_FAKE_GPU_LOAD", fake, sizeof(fake)) > 0) {
        pct = atof(fake);
    } else {
        if (!m_gpuTried) {
            m_gpuTried = true;
            NvPhysicalGpuHandle gpus[NVAPI_MAX_PHYSICAL_GPUS] = {};
            NvU32 count = 0;
            if (NvAPI_EnumPhysicalGPUs(gpus, &count) == NVAPI_OK && count > 0) {
                m_gpu = gpus[0];
                logf("effects: GPU load from the driver (%u NVIDIA GPU%s%s)", count, count > 1 ? "s" : "",
                     count > 1 ? ", using the first" : "");
            } else {
                logf("effects: no NVIDIA GPU found; adaptive can't read the GPU load");
            }
        }
        if (!m_gpu) return;
        NV_GPU_DYNAMIC_PSTATES_INFO_EX info = {};
        info.version = NV_GPU_DYNAMIC_PSTATES_INFO_EX_VER;
        if (NvAPI_GPU_GetDynamicPstatesInfoEx((NvPhysicalGpuHandle)m_gpu, &info) != NVAPI_OK ||
            !info.utilization[0].bIsPresent)
            return;
        pct = info.utilization[0].percentage;
    }
    loadSample(pct);

    const double secs = (now - m_loadWindowStart) / 1000.0;
    if (secs >= (m_cfg.statsIntervalSec > 0 ? m_cfg.statsIntervalSec : 10.0) && m_loadCount) {
        logf("effects: GPU load %.0f%% avg, %.0f%% max over %.1f s; performance mode %.0f%% of the time%s",
             m_loadSum / m_loadCount, m_loadMax, secs, 100.0 * m_loadDownCount / m_loadCount,
             m_stepDown.load() ? ", on now" : "");
        m_loadSum = m_loadMax = 0;
        m_loadCount = m_loadDownCount = 0;
        m_loadWindowStart = now;
    }
}

void Vrs::loadSample(double pct) {
    m_loadSum += pct;
    m_loadMax = std::max(m_loadMax, pct);
    m_loadCount++;
    const unsigned long long now = GetTickCount64();
    // The driver already averages over a second; this only smooths the steps.
    m_loadMean = m_loadSamples == 0 ? pct : m_loadMean + 0.5 * (pct - m_loadMean);
    const double mean = m_loadMean;
    if (++m_loadSamples < 4) return;  // about a second after adaptive starts
    const double high = 100.0 * m_cfg.adaptiveOn, low = 100.0 * m_cfg.adaptiveOff;
    const unsigned long long baseQuiet = (unsigned long long)(m_cfg.adaptiveQuietSec * 1000.0f);
    if (!m_stepDown.load()) {
        if (mean > high) {
            m_stepDown = true;
            m_quietSince = 0;
            m_meanAtDown = mean;
            m_saving = -1;
            m_downSince = now;
            // Back down again soon after stepping up: wait longer before the next step up.
            m_quietMs = m_lastUp && now - m_lastUp < 5000 ? std::min<unsigned long long>(m_quietMs * 2, 30000)
                                                          : baseQuiet;
            logf("effects: performance mode on (GPU load %.0f%%, over %.0f%%)%s", mean, high,
                 m_quietMs > baseQuiet ? fmtQuiet(m_quietMs).c_str() : "");
        }
    } else {
        m_loadDownCount++;
        // The driver's one-second window must pass the switch before the saving shows.
        if (m_saving < 0 && now - m_downSince >= 1500) {
            m_saving = std::clamp(m_meanAtDown - mean, 0.0, kMaxSaving);
            logf("effects: performance mode saves %.0f points of GPU load (%.0f%% -> %.0f%%%s)", m_saving,
                 m_meanAtDown, mean, m_meanAtDown - mean > kMaxSaving ? ", capped" : "");
        }
        const double quality = mean + std::max(0.0, m_saving);  // what quality mode would load the GPU to now
        if (m_saving < 0 || quality >= low) {
            m_quietSince = 0;
        } else if (!m_quietSince) {
            m_quietSince = now;
        } else if (now - m_quietSince >= m_quietMs) {
            m_stepDown = false;
            m_lastUp = now;
            logf("effects: performance mode off (GPU load %.0f%% + %.0f saving, under %.0f%% for %.1f s)", mean,
                 m_saving, low, (now - m_quietSince) / 1000.0);
        }
    }
}

void Vrs::releaseLoad() {
    m_stepDown = false;
    m_loadOn = false;
    m_loadSum = m_loadMax = 0;
    m_loadCount = m_loadDownCount = 0;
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
