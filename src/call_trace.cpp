#include <windows.h>
#include <d3d11.h>

#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include "call_trace.h"

#include <share.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "log.h"

namespace bitxr::calls {
namespace {

// The calls that matter in flight: the frame loop, pictures, poses, controllers, events.
#define BITXR_CALLS(X)                                                                                            \
    X(WaitFrame) X(BeginFrame) X(EndFrame) X(LocateViews) X(AcquireSwapchainImage) X(WaitSwapchainImage)          \
    X(ReleaseSwapchainImage) X(CreateSwapchain) X(DestroySwapchain) X(EnumerateSwapchainImages) X(SyncActions)    \
    X(GetActionStateBoolean) X(GetActionStateFloat) X(GetActionStateVector2f) X(GetActionStatePose)               \
    X(GetCurrentInteractionProfile) X(LocateSpace) X(CreateReferenceSpace) X(CreateActionSpace) X(DestroySpace)   \
    X(ApplyHapticFeedback) X(StopHapticFeedback) X(PollEvent) X(GetSystem) X(GetSystemProperties)                 \
    X(GetViewConfigurationProperties) X(EnumerateViewConfigurationViews) X(EnumerateEnvironmentBlendModes)        \
    X(EnumerateReferenceSpaces) X(GetReferenceSpaceBoundsRect) X(EnumerateSwapchainFormats) X(CreateSession)      \
    X(DestroySession) X(BeginSession) X(EndSession) X(RequestExitSession) X(AttachSessionActionSets)              \
    X(StringToPath) X(PathToString) X(ResultToString) X(ConvertTimeToWin32PerformanceCounterKHR)                  \
    X(ConvertWin32PerformanceCounterToTimeKHR) X(GetVisibilityMaskKHR) X(LocateHandJointsEXT)

enum Id {
#define X(f) k##f,
    BITXR_CALLS(X)
#undef X
        kCount
};
const char* const kNames[kCount] = {
#define X(f) "xr" #f,
    BITXR_CALLS(X)
#undef X
};
constexpr int kRuntime = 1000;  // added to the id of BitXR's own calls

std::string nameOf(int id) {
    if (id < 0) return "-";
    return id >= kRuntime ? std::string("VD ") + kNames[id - kRuntime] : kNames[id];
}

int64_t qpcNow() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
int64_t qpcFreq() {
    static const int64_t f = [] {
        LARGE_INTEGER x;
        QueryPerformanceFrequency(&x);
        return x.QuadPart;
    }();
    return f;
}

// What each thread is doing now. Written by the thread itself, read by the watcher.
constexpr int kThreads = 64, kDepth = 4;
struct ThreadSlot {
    std::atomic<DWORD> tid{0};
    std::atomic<int> depth{0};
    std::atomic<int> id[kDepth];
    std::atomic<int64_t> start[kDepth];
    std::atomic<int> lastId{-1};
    std::atomic<int64_t> lastEnd{0};
};
ThreadSlot g_threads[kThreads];
std::atomic<int> g_threadCount{0};
thread_local int t_slot = -1;

// The trace: one burst at a time, into memory.
struct Event {
    int64_t start, end;
    uint32_t frame;
    DWORD tid;
    int id;
    int res;
};
constexpr uint32_t kEvents = 200000;  // 300 frames of some 600 calls; 6 MB, only once tracing is used
constexpr uint32_t kFrames = 300;
std::unique_ptr<Event[]> g_events;
std::atomic<uint32_t> g_eventCount{0};
std::atomic<bool> g_recording{false};
std::atomic<uint32_t> g_burstStart{0};

std::atomic<bool> g_traceOn{false};
std::atomic<uint32_t> g_frames{0};       // xrEndFrame calls that returned
std::atomic<int64_t> g_lastFrame{0};     // when the last one did; 0: no frame loop
std::atomic<int> g_failuresLogged{0};
std::function<std::string()> g_state;

struct Scope {
    const int id;
    XrResult res = XR_SUCCESS;
    int64_t t0;
    ThreadSlot* slot = nullptr;
    int d = 0;

    explicit Scope(int i) : id(i) {
        if (t_slot == -1) {
            const int n = g_threadCount.fetch_add(1);
            t_slot = n < kThreads ? n : -2;
            if (t_slot >= 0) g_threads[t_slot].tid.store(GetCurrentThreadId(), std::memory_order_release);
        }
        t0 = qpcNow();
        if (t_slot < 0) return;
        slot = &g_threads[t_slot];
        d = slot->depth.load(std::memory_order_relaxed);
        if (d < kDepth) {
            slot->id[d].store(id, std::memory_order_relaxed);
            slot->start[d].store(t0, std::memory_order_relaxed);
        }
        slot->depth.store(d + 1, std::memory_order_release);
    }
    ~Scope() {
        const int64_t t = qpcNow();
        if (slot) {
            slot->depth.store(d, std::memory_order_release);
            slot->lastId.store(id, std::memory_order_relaxed);
            slot->lastEnd.store(t, std::memory_order_relaxed);
        }
        if (g_recording.load(std::memory_order_acquire)) {
            const uint32_t n = g_eventCount.fetch_add(1);
            if (n < kEvents)
                g_events[n] = {t0, t, g_frames.load(std::memory_order_relaxed), GetCurrentThreadId(), id, (int)res};
        }
        const int base = id % kRuntime;
        if (XR_FAILED(res) && base <= kReleaseSwapchainImage && g_failuresLogged.fetch_add(1) < 20)
            logf("%s failed: %d", nameOf(id).c_str(), (int)res);
        if (id == kEndFrame) {
            g_lastFrame.store(t, std::memory_order_release);
            g_frames.fetch_add(1);
        }
    }
};

template <int I, typename F>
struct Wrap;
template <int I, typename... A>
struct Wrap<I, XrResult(XRAPI_PTR*)(A...)> {
    using Fn = XrResult(XRAPI_PTR*)(A...);
    static inline Fn next = nullptr;
    static XrResult XRAPI_CALL call(A... a) {
        Scope s(I);
        s.res = next(a...);
        return s.res;
    }
    static PFN_xrVoidFunction wrap(PFN_xrVoidFunction fn) {
        if (reinterpret_cast<Fn>(fn) == &call) return fn;
        next = reinterpret_cast<Fn>(fn);
        return reinterpret_cast<PFN_xrVoidFunction>(&call);
    }
};

double msBetween(int64_t a, int64_t b) { return double(b - a) * 1000.0 / double(qpcFreq()); }

void report(int64_t now, int64_t lastFrame) {
    logf("freeze: DCS has handed in no frame for %.1f s (xrEndFrame). What its threads are doing:",
         msBetween(lastFrame, now) / 1000);
    const int n = std::min(g_threadCount.load(), kThreads);
    for (int i = 0; i < n; i++) {
        ThreadSlot& s = g_threads[i];
        const DWORD tid = s.tid.load(std::memory_order_acquire);
        const int depth = std::min(s.depth.load(std::memory_order_acquire), kDepth);
        if (depth > 0) {
            std::string in;
            for (int d = 0; d < depth; d++) in += (d ? ", inside it " : "") + nameOf(s.id[d].load());
            logf("freeze:   thread %lu: in %s, for %.1f s", tid, in.c_str(),
                 msBetween(s.start[depth - 1].load(), now) / 1000);
        } else if (s.lastId.load() >= 0 && msBetween(s.lastEnd.load(), now) < 60000) {
            logf("freeze:   thread %lu: in no OpenXR call; the last one was %s, done %.1f s ago", tid,
                 nameOf(s.lastId.load()).c_str(), msBetween(s.lastEnd.load(), now) / 1000);
        }
    }
    if (g_state) logf("freeze:   %s", g_state().c_str());
}

FILE* openTrace() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf_s(name, L"\\trace-%04d%02d%02d-%02d%02d%02d.csv", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    FILE* f = _wfsopen((logDir() + name).c_str(), L"w", _SH_DENYWR);
    if (!f) {
        logf("trace: can't create the file");
        return nullptr;
    }
    fprintf(f, "# BitXR call trace: every OpenXR call DCS makes, 300 frames at a time. start_ms from the first call of "
               "the burst. frame: counted at xrEndFrame's return, so it is the frame being handed in next. VD ...: "
               "BitXR's own call into the runtime.\nburst,frame,thread,call,start_ms,ms,result\n");
    logf("trace: writing %ls", name + 1);
    return f;
}

void writeBurst(FILE* f, int burst) {
    const uint32_t total = g_eventCount.load(), n = std::min(total, kEvents);
    if (!n) return;
    std::vector<Event> ev(g_events.get(), g_events.get() + n);
    std::stable_sort(ev.begin(), ev.end(), [](const Event& a, const Event& b) { return a.start < b.start; });
    struct Sum {
        std::vector<double> ms;
        std::map<DWORD, int> tids;
    };
    std::map<int, Sum> sums;
    for (const Event& e : ev) {
        const double ms = msBetween(e.start, e.end);
        if (f)
            fprintf(f, "%d,%u,%lu,%s,%.4f,%.4f,%d\n", burst, e.frame - g_burstStart, e.tid, nameOf(e.id).c_str(),
                    msBetween(ev[0].start, e.start), ms, e.res);
        Sum& s = sums[e.id];
        s.ms.push_back(ms);
        s.tids[e.tid]++;
    }
    if (f) fflush(f);
    const double frames = std::max(1u, g_frames.load() - g_burstStart.load());
    logf("trace: burst %d, %.0f frames, %u calls%s", burst, frames, n, total > kEvents ? " (more were lost)" : "");
    for (auto& [id, s] : sums) {
        std::sort(s.ms.begin(), s.ms.end());
        std::string tids;
        for (auto& [tid, c] : s.tids) tids += " " + std::to_string(tid);
        logf("trace:   %-30s %6.2f a frame, median %.3f ms, worst 5%% %.3f ms, longest %.3f ms, thread%s", nameOf(id).c_str(),
             double(s.ms.size()) / frames, s.ms[s.ms.size() / 2], s.ms[s.ms.size() * 95 / 100], s.ms.back(), tids.c_str());
    }
}

void watch() {
    int reported = 0;
    int64_t stuckSince = 0;
    FILE* f = nullptr;
    int burst = 0;
    bool wasOn = false;
    int64_t nextBurst = 0, burstAt = 0;
    for (;;) {
        Sleep(100);
        const int64_t last = g_lastFrame.load(std::memory_order_acquire), now = qpcNow();
        if (!last) {
            reported = 0;
        } else {
            const double ms = msBetween(last, now);
            if ((ms > 2000 && reported == 0) || (ms > 10000 && reported == 1)) {
                reported++;
                stuckSince = last;
                report(now, last);
            } else if (reported && ms < 2000) {
                logf("freeze: frames again, after %.1f s", msBetween(stuckSince, last) / 1000);
                reported = 0;
            }
        }

        const bool on = g_traceOn.load();
        if (g_recording) {
            // Enough frames, or the app stopped: whatever came is worth having.
            if (g_frames - g_burstStart >= kFrames || msBetween(burstAt, now) > 15000 || !on) {
                g_recording = false;
                Sleep(100);  // calls that were about to note themselves
                if (!f) f = openTrace();
                writeBurst(f, ++burst);
                nextBurst = qpcNow() + 30 * qpcFreq();
            }
        } else if (on && last && msBetween(last, now) < 500 && (!wasOn || now >= nextBurst)) {
            if (!g_events) g_events = std::make_unique<Event[]>(kEvents);
            g_eventCount = 0;
            g_burstStart = g_frames.load();
            burstAt = now;
            g_recording.store(true, std::memory_order_release);
            wasOn = true;
        }
        if (!on) {
            wasOn = false;
            if (f && !g_recording) {
                fclose(f);
                f = nullptr;
                burst = 0;
            }
        }
    }
}

}  // namespace

void init(std::function<std::string()> state) {
    static std::once_flag once;
    std::call_once(once, [&] {
        g_state = std::move(state);
        std::thread(watch).detach();  // runs in this DLL, which the log pins
    });
    g_lastFrame = 0;
}

void setTrace(bool on) {
    if (g_traceOn.exchange(on) != on) logf("trace: %s", on ? "on; 300 frames now and every 30 s" : "off");
}

void sessionOver() { g_lastFrame = 0; }

PFN_xrVoidFunction wrapApp(const char* name, PFN_xrVoidFunction fn) {
    if (!fn) return fn;
#define X(f) \
    if (strcmp(name, "xr" #f) == 0) return Wrap<k##f, PFN_xr##f>::wrap(fn);
    BITXR_CALLS(X)
#undef X
    return fn;
}

PFN_xrVoidFunction wrapRuntime(const char* name, PFN_xrVoidFunction fn) {
    if (!fn) return fn;
#define X(f) \
    if (strcmp(name, "xr" #f) == 0) return Wrap<k##f + kRuntime, PFN_xr##f>::wrap(fn);
    X(WaitFrame) X(BeginFrame) X(EndFrame) X(LocateViews) X(AcquireSwapchainImage) X(WaitSwapchainImage)
    X(ReleaseSwapchainImage) X(SyncActions)
#undef X
    return fn;
}

}  // namespace bitxr::calls
