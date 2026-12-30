// Per-pass GPU timing for vrs_trace=3.
//
// While it is on, the render-target hook ends a timestamp query in the app's
// own command stream at every bind, on whatever context the app binds on
// (immediate or deferred). A pass's GPU time is the gap from its bind to the
// next bind (or Dispatch) on the same context; the last pass on the immediate context ends
// at a timestamp bitxr adds in xrEndFrame. Results are read back frames later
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
#include "wait_shift.h"

namespace bitxr {

using Microsoft::WRL::ComPtr;

namespace {
constexpr size_t kMaxStampsPerFrame = 4096;
constexpr size_t kMaxQueries = 64 * 1024;
constexpr int kMaxAge = 30;      // frames to wait for a frame's results before giving up
constexpr int kMaxLines = 100;   // pass types listed per summary
constexpr double kMaxGapMs = 1000.0;  // longer gaps are not a pass (e.g. a context reused much later)
}  // namespace

void Vrs::stampBind(ID3D11DeviceContext* ctx, const char* key, bool resumed) {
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
    m_cur.stamps.push_back({std::move(q), ctx, k, resumed});
}

void Vrs::endFrame() {
    if (!m_ready) return;
    std::lock_guard lock(m_mutex);
    ComPtr<ID3D11DeviceContext> imm;
    m_device->GetImmediateContext(&imm);
    loadTick();
    const unsigned long long now = GetTickCount64();
    fxTick(imm.Get(), now);
    lightsTick(imm.Get(), now);
    if (!m_timingWanted && !m_cur.disjoint && m_timed.empty()) return;  // dormant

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
                binds[f.stamps[j].key] += !f.stamps[j].resumed;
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
                if (!binds[k] && ms[k] <= 0) continue;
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
// Sampled every 250 ms from xrEndFrame. BITXR_FAKE_GPU_LOAD (percent)
// replaces it, for tests.
namespace {
constexpr double kMaxSaving = 12.0;  // points; more is a measurement fluke (e.g. a load screen ending)
// Full and coarse are timed in different scenes, so their difference can come out
// near 0. Full quality then came back right under the limit and went over it.
constexpr double kMinSaving = 3.0;
// GPU time per frame as points of load (the share of each second it takes).
double fxPts(double msPerFrame, double fps) { return msPerFrame * fps / 10.0; }
}  // namespace

double Vrs::readGpuLoad() {
    char fake[32];
    if (GetEnvironmentVariableA("BITXR_FAKE_GPU_LOAD", fake, sizeof(fake)) > 0) return atof(fake);
    if (!m_gpuTried) {
        m_gpuTried = true;
        NvPhysicalGpuHandle gpus[NVAPI_MAX_PHYSICAL_GPUS] = {};
        NvU32 count = 0;
        if (NvAPI_EnumPhysicalGPUs(gpus, &count) == NVAPI_OK && count > 0) {
            m_gpu = gpus[0];
            logf("effects: GPU load from the driver (%u NVIDIA GPU%s%s)", count, count > 1 ? "s" : "",
                 count > 1 ? ", using the first" : "");
        } else {
            logf("effects: no NVIDIA GPU found; can't read the GPU load");
        }
    }
    if (!m_gpu) return -1;
    NV_GPU_DYNAMIC_PSTATES_INFO_EX info = {};
    info.version = NV_GPU_DYNAMIC_PSTATES_INFO_EX_VER;
    if (NvAPI_GPU_GetDynamicPstatesInfoEx((NvPhysicalGpuHandle)m_gpu, &info) != NVAPI_OK ||
        !info.utilization[0].bIsPresent)
        return -1;
    return info.utilization[0].percentage;
}

void Vrs::loadTick() {
    // Not vrs=: that is the geometry passes' switch, the effects have their own.
    const bool foveated = m_cfg.ssaoFoveate || m_cfg.xFoveate;
    const bool want = m_cfg.adaptive && foveated;
    const unsigned long long now = GetTickCount64();
    if (m_cfg.fxPerfForce && foveated) {  // stepped down for good; Adaptive starts afresh afterwards
        if (!m_forced) {
            releaseLoad();
            m_stepDown = true;
            m_forced = true;
            logf("effects: performance mode on (perf_force)");
        }
        return;
    }
    if (m_forced) {
        releaseLoad();
        logf("effects: performance mode off (perf_force ended)");
    }
    if (!want) {
        if (m_loadOn) {
            if (m_adaptSkip.exchange(false)) logf("effects: adaptive SSAO on (adaptive stopped)");
            if (m_stepDown.exchange(false)) logf("effects: performance mode off (adaptive stopped)");
            logf("effects: adaptive off");
            releaseLoad();
        }
        return;
    }
    if (!m_loadOn) {
        m_loadOn = true;
        m_loadSamples = 0;
        m_lastSample = 0;
        m_loadWindowStart = now;
        logf("effects: adaptive on; steps foveated SSAO/X down and skips SSLR when the GPU load goes above %.0f%%, back when load + "
             "the measured saving stays under %.0f%% for %.1f s%s",
             100 * m_cfg.adaptiveOn, 100 * m_cfg.adaptiveOff, m_cfg.adaptiveQuietSec,
             m_cfg.adaptiveSsaoOff ? "; skips SSAO too when that isn't enough" : "");
    }
    // Stage 2 only while it applies: SSAO foveated, not already off, switch on.
    if (m_adaptSkip.load() && (!m_cfg.adaptiveSsaoOff || !m_cfg.ssaoFoveate || m_cfg.ssaoOff)) {
        m_adaptSkip = false;
        m_lastUnskip = now;
        m_watchFrom = now + 1000;
        logf("effects: adaptive SSAO on (stage 2 switched off)");
    }
    if (now - m_lastSample < 250) return;
    m_lastSample = now;

    const double pct = readGpuLoad();
    if (pct < 0) return;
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
    m_raw[m_rawPos] = pct;
    m_rawPos = (m_rawPos + 1) % 4;
    if (m_rawN < 4) m_rawN++;
    m_hist.emplace_back(now, mean);
    while (m_hist.size() > 160) m_hist.pop_front();  // 40 s
    if (++m_loadSamples < 4) return;  // about a second after adaptive starts
    const double high = 100.0 * m_cfg.adaptiveOn, low = 100.0 * m_cfg.adaptiveOff;
    const unsigned long long quietMs = (unsigned long long)(m_cfg.adaptiveQuietSec * 1000.0f);
    const bool stage2 = m_cfg.adaptiveSsaoOff && m_cfg.ssaoFoveate && !m_cfg.ssaoOff;

    // A coarse timing window finished while stepped down: the saving.
    if (m_fxNew) {
        m_fxNew = false;
        if (m_stepDown.load() && m_fxHave[0] && m_fxHave[1] && m_fxAt[1] > m_downSince) {
            const double full = m_fxSsaoMs[0] + m_fxXMs[0], coarse = m_fxSsaoMs[1] + m_fxXMs[1];
            const double timed = fxPts(full - coarse, m_fxFps[1]);
            m_saving = std::clamp(timed, kMinSaving, 30.0);
            logf("effects: performance mode saves %.1f points of GPU load (SSAO %.3f -> %.3f ms, water and SSLR %.3f -> %.3f ms "
                 "per frame at %.0f fps, timed%s)",
                 timed, m_fxSsaoMs[0], m_fxSsaoMs[1], m_fxXMs[0], m_fxXMs[1], m_fxFps[1],
                 timed < kMinSaving ? "; counted as 3" : "");
        }
        // SSAO went off before the coarse window's results were back: its saving.
        if (m_adaptSkip.load() && m_skipSaving < 0 && m_fxHave[1] && m_fxAt[1] > m_skipSince) {
            m_skipSaving = std::clamp(fxPts(m_fxSsaoMs[1], m_fxFps[1]), 0.0, 30.0);
            logf("effects: adaptive SSAO off saves %.1f points (SSAO %.3f ms per frame, timed)", m_skipSaving,
                 m_fxSsaoMs[1]);
        }
    }

    if (!m_stepDown.load()) {
        // Nearing the limit for the first time: time the passes at full rate (later
        // full-rate numbers come from the window after each step up).
        if (!m_fxTo && !m_fxHave[0] && mean > high - 6) fxWindow(0, now, 0);
        if (mean > high) {
            m_stepDown = true;
            m_meanAtDown = mean;
            m_saving = -1;
            m_downSince = now;
            m_watchFrom = now + 1000;  // stage 2: settle a second first
            m_rawN = 0;
            fxWindow(1, now, 1000);
            logf("effects: performance mode on (GPU load %.0f%%, over %.0f%%)", mean, high);
        }
        return;
    }
    m_loadDownCount++;
    // No timing to go by (full rate never timed, or the window failed): the
    // load before minus the load 1.5 s later, once the driver's window has
    // passed the switch.
    if (m_saving < 0 && !m_adaptSkip.load() && now - m_downSince >= (m_fxHave[0] ? 3000u : 1500u)) {
        m_saving = std::clamp(m_meanAtDown - mean, kMinSaving, kMaxSaving);
        logf("effects: performance mode saves %.0f points of GPU load (%.0f%% -> %.0f%%%s, not timed)", m_saving,
             m_meanAtDown, mean, m_meanAtDown - mean > kMaxSaving ? ", capped" : "");
    }
    // Stage 2: still above high over a whole second (4 raw samples), after settling.
    if (stage2 && !m_adaptSkip.load()) {
        if (now < m_watchFrom) {
            m_rawN = 0;  // samples from before the settling don't count
        } else if (m_rawN == 4) {
            const double avg = (m_raw[0] + m_raw[1] + m_raw[2] + m_raw[3]) / 4;
            if (avg > high) {
                m_adaptSkip = true;
                m_skipSince = now;
                m_meanAtSkip = avg;
                // Nothing to time with SSAO off: a coarse window still running ends
                // here, with the frames from before the switch.
                if (m_fxTo) m_fxTo = std::max(m_fxFrom, now);
                const bool timed = m_fxHave[1] && m_fxAt[1] > std::max(m_downSince, m_lastUnskip);
                m_skipSaving = timed ? std::clamp(fxPts(m_fxSsaoMs[1], m_fxFps[1]), 0.0, 30.0) : -1;
                char saves[96] = "";
                if (timed)
                    snprintf(saves, sizeof(saves), "; saves %.1f points (SSAO %.3f ms per frame, timed)", m_skipSaving,
                             m_fxSsaoMs[1]);
                logf("effects: adaptive SSAO off (GPU load %.0f%% over a second, over %.0f%%, in performance mode)%s",
                     avg, high, saves);
            }
        }
    }
    if (m_adaptSkip.load()) {
        if (m_skipSaving < 0 && now - m_skipSince >= 1500 && !m_fxTo) {
            m_skipSaving = std::clamp(m_meanAtSkip - mean, 0.0, 25.0);
            logf("effects: adaptive SSAO off saves %.0f points of GPU load (%.0f%% -> %.0f%%, not timed)", m_skipSaving,
                 m_meanAtSkip, mean);
        }
        const unsigned long long q = m_skipSaving < 0 ? 0 : quietFor(m_skipSince + 1000, m_skipSaving, low, now);
        if (q >= quietMs) {
            m_adaptSkip = false;
            WaitShift::get().expectLoad(m_skipSaving / 100);  // pacing makes room for it now
            m_lastUnskip = now;
            m_watchFrom = now + 1000;
            m_rawN = 0;
            fxWindow(1, now, 1000);  // the coarse SSAO cost again
            logf("effects: adaptive SSAO on (GPU load %.0f%% + %.1f saving, under %.0f%% for %.1f s)", mean,
                 m_skipSaving, low, q / 1000.0);
        }
        return;  // stage 1 waits for stage 2 to end
    }
    const unsigned long long q =
        m_saving < 0 ? 0 : quietFor(std::max(m_downSince, m_lastUnskip) + 1000, m_saving, low, now);
    if (q >= quietMs) {
        m_stepDown = false;
        WaitShift::get().expectLoad(m_saving / 100);
        fxWindow(0, now, 1000);  // full rate again, for the next step down
        logf("effects: performance mode off (GPU load %.0f%% + %.1f saving, under %.0f%% for %.1f s)", mean, m_saving,
             low, q / 1000.0);
    }
}

// How long the load plus `extra` has stayed under `low`, counting only samples
// from `from` on: the time since the first sample of the latest unbroken run.
unsigned long long Vrs::quietFor(unsigned long long from, double extra, double low, unsigned long long now) const {
    unsigned long long first = 0;
    for (auto it = m_hist.rbegin(); it != m_hist.rend(); ++it) {
        if (it->first < from || it->second + extra >= low) break;
        first = it->first;
    }
    return first ? now - first : 0;
}

// Of DCS's two steps of about that size, the one with four outputs is the one the flood
// lights make long (traced 2026-12-24); the other has three.
void Vrs::lightsBegin(ID3D11DeviceContext* ctx, unsigned size) {
    if (!m_device || m_lightCtx) return;
    ComPtr<ID3D11UnorderedAccessView> uav[5];
    ctx->CSGetUnorderedAccessViews(0, 5, uav[0].GetAddressOf());
    if (uav[4]) return;
    for (int i = 0; i < 4; i++) {
        if (!uav[i]) return;
        D3D11_UNORDERED_ACCESS_VIEW_DESC d;
        uav[i]->GetDesc(&d);
        if (d.ViewDimension != D3D11_UAV_DIMENSION_BUFFER) return;
    }
    const bool ours = (int)size >= m_lightSizeMin && (int)size <= m_lightSizeMax;
    if (m_lightSizes.size() < 16 && std::find(m_lightSizes.begin(), m_lightSizes.end(), size) == m_lightSizes.end()) {
        m_lightSizes.push_back(size);
        logf(ours ? "lights: DCS's step that prepares them found, size %u"
                  : "lights: a step like the one that prepares them, but of size %u, not counted (lights_size_min, lights_size_max)", size);
    }
    if (!ours) return;
    m_lightSteps++;
    LightTimer& t = m_lights[m_lightNext];
    if (t.pending) return;  // all in flight: this one isn't timed
    if (!t.e) {
        const D3D11_QUERY_DESC dj{D3D11_QUERY_TIMESTAMP_DISJOINT}, ts{D3D11_QUERY_TIMESTAMP};
        if (FAILED(m_device->CreateQuery(&dj, &t.disjoint)) || FAILED(m_device->CreateQuery(&ts, &t.b)) ||
            FAILED(m_device->CreateQuery(&ts, &t.e)))
            return;
    }
    ctx->Begin(t.disjoint.Get());
    ctx->End(t.b.Get());
    m_lightCtx = ctx;
}

void Vrs::lightsEnd(ID3D11DeviceContext* ctx) {
    LightTimer& t = m_lights[m_lightNext];
    ctx->End(t.e.Get());
    ctx->End(t.disjoint.Get());
    t.pending = true;
    m_lightNext = (m_lightNext + 1) % (int)std::size(m_lights);
    m_lightCtx = nullptr;
}

void Vrs::lightsTick(ID3D11DeviceContext* imm, unsigned long long now) {
    if (!m_lightsOn) {
        if (m_lightFrom) releaseLights();
        return;
    }
    if (!m_lightFrom) m_lightFrom = now;
    m_lightFrames++;
    while (m_lights[m_lightRead].pending) {  // never waits
        LightTimer& t = m_lights[m_lightRead];
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        UINT64 b, e;
        const UINT f = D3D11_ASYNC_GETDATA_DONOTFLUSH;
        if (imm->GetData(t.disjoint.Get(), &dj, sizeof(dj), f) != S_OK || imm->GetData(t.b.Get(), &b, sizeof(b), f) != S_OK ||
            imm->GetData(t.e.Get(), &e, sizeof(e), f) != S_OK)
            break;
        t.pending = false;
        m_lightRead = (m_lightRead + 1) % (int)std::size(m_lights);
        if (dj.Disjoint || !dj.Frequency || e < b) continue;
        m_lightSum += double(e - b) * 1000.0 / double(dj.Frequency);
        m_lightTimed++;
    }
    if (now - m_lightFrom < 1000) return;
    m_lightsMs = m_lightTimed ? m_lightSum / m_lightTimed * m_lightSteps / m_lightFrames : -1.0;
    m_lightSum = 0;
    m_lightTimed = m_lightSteps = m_lightFrames = 0;
    m_lightFrom = now;
}

void Vrs::releaseLights() {
    for (LightTimer& t : m_lights) t = LightTimer{};
    m_lightNext = m_lightRead = 0;
    m_lightCtx = nullptr;
    m_lightsMs = -1;
    m_lightSum = 0;
    m_lightTimed = m_lightSteps = m_lightFrames = 0;
    m_lightFrom = 0;
}

void Vrs::releaseLoad() {
    m_stepDown = false;
    m_forced = false;
    m_adaptSkip = false;
    m_rawN = 0;
    m_loadOn = false;
    m_loadSum = m_loadMax = 0;
    m_loadCount = m_loadDownCount = 0;
    m_hist.clear();
    m_fxTo = 0;
    m_fxGen++;
    m_fxHave[0] = m_fxHave[1] = m_fxNew = false;
}

// ------------------------------------------------------------ adaptive pass timing

void Vrs::fxWindow(int mode, unsigned long long now, unsigned long long delayMs) {
    // A window cut short by the next switch: keep what it got (frames from
    // before the switch).
    if (m_fxTo) fxFinish(now, true);
    m_fxGen++;  // frames of an unfinished window are dropped
    m_fxMode = mode;
    m_fxFrom = now + delayMs;  // after a switch: the new rates are in from the next frame
    m_fxTo = m_fxFrom + 1000;
    m_fxFrames = m_fxSubmitted = 0;
    m_fxSsaoSum = m_fxXSum = 0;
}

ComPtr<ID3D11Query> Vrs::fxQuery() {
    ComPtr<ID3D11Query> q;
    if (!m_fxFree.empty()) {
        q = std::move(m_fxFree.back());
        m_fxFree.pop_back();
    } else if (m_fxQueries < 4096) {
        D3D11_QUERY_DESC d = {D3D11_QUERY_TIMESTAMP, 0};
        if (SUCCEEDED(m_device->CreateQuery(&d, &q))) m_fxQueries++;
    }
    return q;
}

void Vrs::fxBind(ID3D11DeviceContext* ctx, bool effect, bool ssao) {
    if (ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return;
    ComPtr<ID3D11Device> dev;
    ctx->GetDevice(&dev);
    if (dev.Get() != m_device.Get()) return;
    if (m_fxOpen) {  // the effect pass before this bind ends here
        if (ComPtr<ID3D11Query> e = fxQuery()) {
            ctx->End(e.Get());
            m_fxCur.stamps.push_back({std::move(m_fxOpen), std::move(e), m_fxOpenSsao});
        } else {
            m_fxFree.push_back(std::move(m_fxOpen));
        }
        m_fxOpen.Reset();
    }
    if (effect && m_fxCur.stamps.size() < 64) {
        m_fxOpen = fxQuery();
        if (m_fxOpen) {
            ctx->End(m_fxOpen.Get());
            m_fxOpenSsao = ssao;
        }
    }
}

void Vrs::fxTick(ID3D11DeviceContext* imm, unsigned long long now) {
    // Close this frame.
    if (m_fxCur.disjoint) {
        if (m_fxOpen) fxBind(imm, false, false);  // an effect pass still open ends at xrEndFrame
        imm->End(m_fxCur.disjoint.Get());
        m_fxPending.push_back(std::move(m_fxCur));
        m_fxCur = FxFrame{};
    }
    // Open the next one, inside the window.
    if (m_fxTo && now >= m_fxFrom && now < m_fxTo) {
        ComPtr<ID3D11Query> dj;
        if (!m_fxFreeDisjoint.empty()) {
            dj = std::move(m_fxFreeDisjoint.back());
            m_fxFreeDisjoint.pop_back();
        } else {
            D3D11_QUERY_DESC d = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            m_device->CreateQuery(&d, &dj);
        }
        if (dj) {
            imm->Begin(dj.Get());
            m_fxCur.disjoint = std::move(dj);
            m_fxCur.gen = m_fxGen;
            m_fxSubmitted++;
        }
    }
    // Collect, never waiting: results not back yet are tried next frame.
    while (!m_fxPending.empty()) {
        FxFrame& f = m_fxPending.front();
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
        bool all = imm->GetData(f.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        std::vector<UINT64> tb(f.stamps.size()), te(f.stamps.size());
        for (size_t i = 0; all && i < f.stamps.size(); i++)
            all = imm->GetData(f.stamps[i].b.Get(), &tb[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                  imm->GetData(f.stamps[i].e.Get(), &te[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (!all && ++f.age < kMaxAge) break;
        if (all && !dj.Disjoint && dj.Frequency && f.gen == m_fxGen) {
            const double toMs = 1000.0 / double(dj.Frequency);
            for (size_t i = 0; i < f.stamps.size(); i++) {
                if (te[i] < tb[i]) continue;
                const double ms = double(te[i] - tb[i]) * toMs;
                if (ms > kMaxGapMs) continue;
                (f.stamps[i].ssao ? m_fxSsaoSum : m_fxXSum) += ms;
            }
            m_fxFrames++;
        }
        for (auto& s : f.stamps) {
            m_fxFree.push_back(std::move(s.b));
            m_fxFree.push_back(std::move(s.e));
        }
        m_fxFreeDisjoint.push_back(std::move(f.disjoint));
        m_fxPending.pop_front();
    }
    // The window is done once its last frame is back.
    if (m_fxTo && now >= m_fxTo && !m_fxCur.disjoint && m_fxPending.empty()) fxFinish(now, false);
}

void Vrs::fxFinish(unsigned long long now, bool cut) {
    const int mode = m_fxMode;
    if (m_fxFrames >= 10) {
        m_fxSsaoMs[mode] = m_fxSsaoSum / m_fxFrames;
        m_fxXMs[mode] = m_fxXSum / m_fxFrames;
        m_fxFps[mode] = m_fxSubmitted * 1000.0 / double(std::max(1ull, std::min(now, m_fxTo) - m_fxFrom));
        m_fxHave[mode] = true;
        m_fxAt[mode] = now;
        m_fxNew = true;
        logf("effects: timed at %s: SSAO %.3f ms, water and SSLR %.3f ms per frame (%d frames, %.0f fps%s)",
             mode ? "coarse" : "full rate", m_fxSsaoMs[mode], m_fxXMs[mode], m_fxFrames, m_fxFps[mode],
             cut ? ", cut short" : "");
    } else {
        logf("effects: timing at %s got too few frames (%d%s)", mode ? "coarse" : "full rate", m_fxFrames,
             cut ? ", cut short" : "");
    }
    m_fxTo = 0;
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

}  // namespace bitxr
