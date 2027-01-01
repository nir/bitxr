// Two OpenXR API layers that measure the latency a layer between them adds.
//   top (XRLAT_TOP):    next to the app. Knows when each xrWaitFrame returned to it.
//   bottom:             next to the runtime. Knows when the runtime really answered,
//                       and its real predicted display time.
// The app's xrEndFrame passes through the top one, the layer in between, and the
// bottom one, in one call on one thread. That tells which runtime frame an app
// frame ended up in, whatever display times the layer in between made up.
// They change nothing about the app's frames. The bottom one adds a small board with
// the numbers, centred, as an OpenXR layer of its own. With counter=1 in latency.ini it
// also draws a number into each frame's picture, for a recording in the headset (counter.h).
//
// Both run in the app's process and share one struct. The bottom one writes
// logs\latency-<date>.log (a line every 10 s) and .csv (every frame). With Virtual Desktop also
// -perf.csv: its own performance numbers, as it gives them to its runtime (perf_stats.h).
#include <windows.h>
#include <unknwn.h>
#include <d3d11.h>
#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/openxr_loader_negotiation.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef XRLAT_TOP
#include "counter.h"
#include "gpu_done.h"
#include "head_quad.h"
#include "log.h"
#include "perf_stats.h"
#endif

#ifdef XRLAT_TOP
#define LAYER_NAME "XR_APILAYER_LOCAL_latency_top"
#else
#define LAYER_NAME "XR_APILAYER_LOCAL_latency_bottom"
#endif

namespace {

int64_t qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
double ticksPerMs() {
    static const double f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return double(v.QuadPart) / 1000; }();
    return f;
}

// What the top layer tells the bottom one, on the thread that is in xrEndFrame.
struct Shared {
    std::atomic<uint32_t> thread;    // the app's thread inside xrEndFrame now; 0 = none
    std::atomic<int32_t> topLoaded;
    uint64_t frame;                  // counted from 1, by the app's xrWaitFrame
    int64_t called, released;        // the app's xrWaitFrame for it: called, returned (QPC)
    int64_t given;                   // the display time it returned
    int64_t endCalled;               // when the app called xrEndFrame
    int32_t open;                    // the app's frames let go and not handed in, when it was let go; this one too
    char topOrder[1024];             // the layers from the top one on
};
Shared* shared() {
    static Shared* s = [] {
        char name[64];
        snprintf(name, sizeof(name), "Local\\XrLatency.%lu", GetCurrentProcessId());
        HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), name);
        void* p = h ? MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)) : nullptr;
        static Shared own;  // never null: measures nothing then
        return p ? static_cast<Shared*>(p) : &own;
    }();
    return s;
}

struct Next {
    PFN_xrGetInstanceProcAddr gipa = nullptr;
    PFN_xrWaitFrame wait = nullptr;
    PFN_xrBeginFrame begin = nullptr;
    PFN_xrEndFrame end = nullptr;
    PFN_xrDestroyInstance destroy = nullptr;
    PFN_xrCreateSession createSession = nullptr;
    PFN_xrDestroySession destroySession = nullptr;
    PFN_xrConvertTimeToWin32PerformanceCounterKHR toQpc = nullptr;
    PFN_xrCreateSwapchain createChain = nullptr;
    PFN_xrDestroySwapchain destroyChain = nullptr;
    PFN_xrEnumerateSwapchainImages chainImages = nullptr;
    PFN_xrAcquireSwapchainImage acquire = nullptr;
    PFN_xrReleaseSwapchainImage release = nullptr;
} g;
XrInstance g_instance = XR_NULL_HANDLE;

// This layer's frames: OpenXR pairs the n-th successful wait with the n-th begin.
struct Wait {
    uint64_t n = 0;
    int64_t called = 0, returned = 0, display = 0, period = 0;
    int openBefore = 0, open = 0;  // frames waited for and not ended: when called; when returned, with this one
};
constexpr int kRing = 64;
std::mutex g_mutex;
Wait g_waits[kRing];
uint64_t g_waitN = 0, g_beginN = 0, g_ended = 0;  // g_ended: the last one handed in

XrResult XRAPI_CALL waitFrame(XrSession s, const XrFrameWaitInfo* info, XrFrameState* st) {
    const int64_t called = qpc();
    int before;
    {
        std::lock_guard lock(g_mutex);
        before = int(g_waitN - g_ended);
    }
    const XrResult r = g.wait(s, info, st);
    const int64_t returned = qpc();
    if (XR_SUCCEEDED(r) && st) {
        std::lock_guard lock(g_mutex);
        const uint64_t n = ++g_waitN;
        g_waits[n % kRing] = {n, called, returned, st->predictedDisplayTime, st->predictedDisplayPeriod, before, int(n - g_ended)};
    }
    return r;
}
XrResult XRAPI_CALL beginFrame(XrSession s, const XrFrameBeginInfo* info) {
    {
        std::lock_guard lock(g_mutex);
        if (g_beginN < g_waitN) g_beginN++;
    }
    return g.begin(s, info);
}

#ifdef XRLAT_TOP

XrResult XRAPI_CALL endFrame(XrSession s, const XrFrameEndInfo* info) {
    Shared* sh = shared();
    {
        std::lock_guard lock(g_mutex);
        Wait w = g_waits[g_beginN % kRing];
        // The display time says it better, if exactly one frame got it: an app may drop frames.
        int same = 0;
        Wait byTime;
        for (const Wait& c : g_waits)
            if (info && c.n && c.display == info->displayTime) byTime = c, same++;
        if (same == 1) w = byTime;
        sh->frame = w.n;
        sh->called = w.called;
        sh->released = w.returned;
        sh->given = w.display;
        sh->endCalled = qpc();
        sh->open = w.open;
        g_ended = std::max(g_ended, w.n);
    }
    sh->thread = GetCurrentThreadId();
    const XrResult r = g.end(s, info);
    sh->thread = 0;
    return r;
}
void started(const std::string& order) {
    strncpy_s(shared()->topOrder, order.c_str(), _TRUNCATE);
    shared()->topLoaded = 1;
}
void stopped() {}

#else

struct Row {
    int64_t at, released, answered;
    uint64_t frame, real;
    double delta, vd, total, hand, given, held;
    int64_t endCalled, period;  // period: QPC ticks
    uint64_t mark;              // for g_done; 0 = the GPU isn't timed
    int appOpen, runtimeOpen;   // frames open when the app was let go; when the runtime was asked for this one
    // Filled in by the writer, once the GPU is done:
    int64_t done = 0;           // 0 = unknown
    int gpuOpen = 0;            // frames handed in and not finished on the GPU, at this hand-in; this one too
    int64_t vdDisplay = 0;      // the runtime's predicted display time, as it gave it (ns): the same in BitXR's own record
    uint32_t counter = 0;       // the number in this frame's picture; 0 = none
    int64_t late = 0;           // finished this much after the deadline (QPC ticks); <= 0: in time
};
std::mutex g_rowMutex;
std::vector<Row> g_rows;
std::vector<std::string> g_lines;
// When the GPU finished the frame with that mark.
struct Done {
    uint64_t mark;
    int64_t qpc;
} g_done[256];  // g_rowMutex held
uint64_t g_mark = 0;
void gpuDone(uint64_t mark, int64_t t) {
    std::lock_guard lock(g_rowMutex);
    g_done[mark % 256] = {mark, t};
}
// What the board shows: the last 200 frames. The writer's thread only.
constexpr int kAvg = 200;
std::deque<Row> g_recent;
uint64_t g_recentAt = 0;  // GetTickCount64
std::atomic<int> g_unmatched{0}, g_noTime{0};
std::atomic<bool> g_run{false};
FILE *g_log = nullptr, *g_csv = nullptr, *g_perfCsv = nullptr;
std::string g_perfPath;
struct PerfRow {
    int64_t at;
    uint64_t frame;  // the runtime's frame begun last
    int32_t result;
    bitxr::PerfStats s;
};
std::vector<PerfRow> g_perf;  // g_rowMutex held

void say(const char* f, ...) {
    char b[1500];
    va_list a;
    va_start(a, f);
    vsnprintf(b, sizeof(b), f, a);
    va_end(a);
    std::lock_guard lock(g_rowMutex);
    g_lines.push_back(b);
}

// In the runtime's xrBeginFrame.
void gotPerf(int32_t result, const bitxr::PerfStats& s) {
    PerfRow p{qpc(), 0, result, s};
    {
        std::lock_guard lock(g_mutex);
        p.frame = g_beginN;
    }
    std::lock_guard lock(g_rowMutex);
    if (g_perf.size() < 10000) g_perf.push_back(p);
}
// One line for each frame it told about, the newest first; one without numbers if it told of none.
void writePerf(const std::vector<PerfRow>& rows, int64_t first) {
    if (rows.empty()) return;
    if (!g_perfCsv) {
        g_perfCsv = _fsopen(g_perfPath.c_str(), "w", _SH_DENYWR);
        if (!g_perfCsv) return;
        fprintf(g_perfCsv, "seconds,runtime_frame,result,count,any_dropped,entry,vsync,app_frame,app_dropped,motion_to_photon_ms,queue_ahead_ms,app_cpu_ms,"
                           "app_gpu_ms,compositor_frame,compositor_dropped,compositor_latency_ms,compositor_cpu_ms,compositor_gpu_ms,"
                           "compositor_start_to_end_ms,compositor_end_to_vsync_ms,asw_active\n");
    }
    for (const PerfRow& r : rows) {
        const int n = std::clamp(r.s.count, 0, 5);
        for (int k = 0; k < std::max(n, 1); k++) {
            const bitxr::PerfFrame& f = r.s.frame[k];
            fprintf(g_perfCsv, "%.4f,%llu,%d,%d,%d,%d,%d,%d,%d,%.3f,%.3f,%.3f,%.3f,%d,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%d\n",
                    double(r.at - first) / ticksPerMs() / 1000, (unsigned long long)r.frame, r.result, r.s.count, r.s.anyDropped, k, f.vsync,
                    f.appFrame, f.appDropped, f.motionToPhoton * 1000, f.queueAhead * 1000, f.appCpu * 1000, f.appGpu * 1000, f.compositorFrame,
                    f.compositorDropped, f.compositorLatency * 1000, f.compositorCpu * 1000, f.compositorGpu * 1000, f.cpuStartToGpuEnd * 1000,
                    f.gpuEndToVsync * 1000, f.aswActive);
        }
    }
    fflush(g_perfCsv);
}

double at(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    const size_t k = size_t(p * double(v.size() - 1) + 0.5);
    std::nth_element(v.begin(), v.begin() + k, v.end());
    return v[k];
}
double mean(const std::vector<double>& v) {
    double s = 0;
    for (double x : v) s += x;
    return v.empty() ? 0 : s / double(v.size());
}

// ---- the board
constexpr int kW = 360, kH = 244;
// Scale and height as BitXR's stats panel at y_deg=2, size=1: 500 pixels are 0.328 m, and the
// top edge is that of a panel 448 pixels tall whose middle is 2 degrees up.
constexpr float kMetres = 0.328f * kW / 500, kUpDeg = 2;
constexpr int kPanelH = 448;
bitxr::HeadQuad g_quad("board", kW, kH);  // on the thread in xrEndFrame
ID3D11DeviceContext* g_context = nullptr;
std::string g_order;  // the layers from the bottom one on
std::mutex g_pxMutex;
std::vector<uint32_t> g_px;
bool g_newPx = false;
std::string g_ini;
std::atomic<bool> g_overlay{true};
bitxr::Counter g_counter;

// latency.ini next to the DLL; without it the board is shown.
void readSettings() {
    const bool on = GetPrivateProfileIntA("overlay", "enabled", 1, g_ini.c_str()) != 0;
    if (g_overlay.exchange(on) != on) say("board: %s in latency.ini", on ? "on" : "off");
    const bool count = GetPrivateProfileIntA("overlay", "counter", 0, g_ini.c_str()) != 0;
    const int down = std::clamp(int(GetPrivateProfileIntA("overlay", "counter_down_deg", 25, g_ini.c_str())), -30, 45);
    if (g_counter.set(count, down)) say("counter: %s in latency.ini, %d degrees down", count ? "on" : "off", down);
}

bool rightOrder() { return strstr(shared()->topOrder, "latency_bottom") != nullptr; }

void drawBoard() {
    readSettings();
    if (!g_overlay) return;
    using bitxr::Board;
    constexpr COLORREF kSoft = RGB(160, 172, 180);
    double total = 0, delta = 0, fps = 0;
    size_t n = 0;
    int appOpen = 0, gpuOpen = 0, late = 0;
    {
        if (GetTickCount64() - g_recentAt > 1500) g_recent.clear();
        n = g_recent.size();
        for (const Row& r : g_recent) total += r.total / double(n), delta += r.delta / double(n);
        for (const Row& r : g_recent) {
            appOpen = std::max(appOpen, r.appOpen);
            gpuOpen = std::max(gpuOpen, r.gpuOpen);
            late += r.late > 0;
        }
        if (n > 1) fps = double(n - 1) * 1000 * ticksPerMs() / double(g_recent.back().at - g_recent.front().at);
    }
    Board board(kW, kH);
    std::vector<uint32_t> px;
    if (HDC dc = board.dc()) {
        HFONT big = Board::font(34, FW_SEMIBOLD), mid = Board::font(27, FW_SEMIBOLD), soft = Board::font(23, FW_NORMAL);
        auto put = [&](HFONT f, COLORREF c, int x, int y, UINT align, const char* t) {
            SelectObject(dc, f);
            SetTextColor(dc, c);
            SetTextAlign(dc, align | TA_BASELINE);
            TextOutA(dc, x, y, t, int(strlen(t)));
        };
        const char *say1 = nullptr, *say2 = "";
        if (g_order.find("latency_top") != std::string::npos) say1 = "Wrong order: latency_top", say2 = "must be nearer to DCS";
        else if (!shared()->topLoaded) say1 = "latency_top isn't loaded", say2 = "Is it on in VectorXR?";
        else if (!g.toQpc) say1 = "The headset's runtime gives", say2 = "no usable display times";
        if (say1) {
            put(soft, Board::kInk, 24, 78, TA_LEFT, say1);
            put(soft, Board::kInk, 24, 112, TA_LEFT, say2);
        } else {
            char t[32];
            auto row = [&](int y, HFONT f, const char* name, const char* format, double v) {
                if (n >= 20) snprintf(t, sizeof(t), format, std::abs(v) < 0.05 ? 0.0 : std::clamp(v, -999.9, 999.9));
                else strcpy_s(t, "-");
                put(soft, kSoft, 24, y, TA_LEFT, name);
                put(f, Board::kInk, kW - 24, y, TA_RIGHT, t);
            };
            row(46, big, "Real latency", "%.1f ms", total);
            row(84, mid, "t-delta", "%.1f ms", delta);
            row(118, mid, "Headset runtime", "%.1f ms", total - delta);
            row(152, mid, "fps", "%.0f", fps);
            auto text = [&](int y, const char* name) {
                put(soft, kSoft, 24, y, TA_LEFT, name);
                put(mid, Board::kInk, kW - 24, y, TA_RIGHT, t);
            };
            if (n < 20) strcpy_s(t, "-");
            else if (gpuOpen) snprintf(t, sizeof(t), "DCS %d, GPU %d", appOpen, gpuOpen);
            else snprintf(t, sizeof(t), "DCS %d, GPU -", appOpen);
            text(186, "Frames");
            if (n < 20 || !gpuOpen) strcpy_s(t, "-");
            else snprintf(t, sizeof(t), "%d of %d", late, int(n));
            text(220, "Late frames");
        }
        SelectObject(dc, GetStockObject(SYSTEM_FONT));
        for (HFONT f : {big, mid, soft}) DeleteObject(f);
    }
    board.finish(0, kW, px);
    std::lock_guard lock(g_pxMutex);
    g_px.swap(px);
    g_newPx = true;
}

// Hands the frame on with the board on top of the app's layers.
XrResult endWithBoard(XrSession s, const XrFrameEndInfo* info, bool sameThread) {
    const XrCompositionLayerBaseHeader* board = nullptr;
    // With the layers in order, a call from another thread than the app's may not use the app's D3D context.
    if (g_overlay && g_context && info && info->layerCount && g_quad.create(s)) {
        if (sameThread || !rightOrder()) {
            std::vector<uint32_t> px;
            {
                std::lock_guard lock(g_pxMutex);
                if (g_newPx || g_quad.pending()) px = g_px;
                g_newPx = false;
            }
            if (!px.empty()) g_quad.upload(g_context, px);
        }
        g_quad.setShown(kH, kPanelH);
        board = g_quad.at(0, kUpDeg, kMetres);
    }
    if (!board) return g.end(s, info);
    std::vector<const XrCompositionLayerBaseHeader*> layers(info->layers, info->layers + info->layerCount);
    layers.push_back(board);
    XrFrameEndInfo more = *info;
    more.layerCount = uint32_t(layers.size());
    more.layers = layers.data();
    const XrResult r = g.end(s, &more);
    if (r != XR_ERROR_LAYER_LIMIT_EXCEEDED && r != XR_ERROR_LAYER_INVALID && r != XR_ERROR_VALIDATION_FAILURE &&
        r != XR_ERROR_SWAPCHAIN_RECT_INVALID && r != XR_ERROR_POSE_INVALID)
        return r;
    const XrResult without = g.end(s, info);
    if (XR_SUCCEEDED(without)) g_quad.refused(r);
    return without;
}

XrResult XRAPI_CALL createSwapchain(XrSession s, const XrSwapchainCreateInfo* info, XrSwapchain* chain) {
    const XrResult r = g.createChain(s, info, chain);
    if (XR_SUCCEEDED(r) && info && chain && g_context && g.chainImages) g_counter.created(*chain, *info, g.chainImages);
    return r;
}
XrResult XRAPI_CALL destroySwapchain(XrSwapchain chain) {
    g_counter.destroyed(chain);
    return g.destroyChain(chain);
}
XrResult XRAPI_CALL acquireImage(XrSwapchain chain, const XrSwapchainImageAcquireInfo* info, uint32_t* index) {
    const XrResult r = g.acquire(chain, info, index);
    if (XR_SUCCEEDED(r) && index) g_counter.acquired(chain, *index);
    return r;
}
// The last moment the picture is the app's to draw in.
XrResult XRAPI_CALL releaseImage(XrSwapchain chain, const XrSwapchainImageReleaseInfo* info) {
    g_counter.releasing(chain, g_context);
    return g.release(chain, info);
}

XrResult XRAPI_CALL createSession(XrInstance i, const XrSessionCreateInfo* info, XrSession* s) {
    const XrResult r = g.createSession(i, info, s);
    if (XR_FAILED(r) || !info) return r;
    if (g_context) g_context->Release();
    g_context = nullptr;
    for (auto* b = static_cast<const XrBaseInStructure*>(info->next); b; b = b->next)
        if (b->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR)
            if (auto* d = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(b)->device) d->GetImmediateContext(&g_context);
    if (!g_context) say("board: not a Direct3D 11 app; not shown");
    if (g_run) bitxr::listenPerfStats(gotPerf);
    return r;
}
XrResult XRAPI_CALL destroySession(XrSession s) {
    g_quad.destroy();
    g_quad.retry();
    g_counter.clear();
    if (g_context) g_context->Release();
    g_context = nullptr;
    bitxr::GpuDone::get().reset();
    return g.destroySession(s);
}

// Works out what needs the GPU's end and the runtime's next answer. before: the frames before it.
void finish(Row& r, const std::deque<Row>& before) {
    {
        std::lock_guard lock(g_rowMutex);
        const Done& d = g_done[r.mark % 256];
        if (r.mark && d.mark == r.mark) r.done = d.qpc;
    }
    if (!r.done) return;
    r.gpuOpen = 1;
    for (const Row& b : before) r.gpuOpen += b.done > r.endCalled;
    // Late: not finished by the runtime's next answer (one refresh on, if that came much later). A runtime asked
    // for a frame while the one before was still open plans one refresh further on (seen with Virtual Desktop).
    int64_t next = 0;
    {
        std::lock_guard lock(g_mutex);
        const Wait& w = g_waits[(r.real + 1) % kRing];
        if (w.n == r.real + 1) next = w.returned;
    }
    if (!next || next - r.answered > r.period * 3 / 2) next = r.answered + r.period;
    r.late = r.done - (next + r.period * r.runtimeOpen);
}

// Writes on a thread of its own, so the app never waits for the disk.
void writer() {
    std::vector<Row> window;
    int64_t from = qpc(), first = 0, lastStart = 0;
    uint64_t lastFrame = 0;
    bool order = false;
    std::deque<Row> pending, before;
    for (;;) {
        for (int i = 0; i < 5 && g_run; i++) Sleep(100);
        const bool last = !g_run;
        std::vector<Row> rows;
        std::vector<PerfRow> perf;
        std::vector<std::string> lines;
        {
            std::lock_guard lock(g_rowMutex);
            pending.insert(pending.end(), g_rows.begin(), g_rows.end());
            g_rows.clear();
            lines.swap(g_lines);
            if (first || last) perf.swap(g_perf);  // its clock starts with the first frame
        }
        // A frame counts once the GPU is done with it, or half a second later without that.
        while (!pending.empty()) {
            Row& r = pending.front();
            const double age = double(qpc() - r.at) / ticksPerMs();
            if (age < 100 && !last) break;
            finish(r, before);
            if (r.mark && !r.done && age < 500 && !last) break;
            before.push_back(r);
            if (before.size() > 8) before.pop_front();
            rows.push_back(r);
            if (r.total > 0) {  // else due before a pause such as loading, or no display times
                g_recent.push_back(r);
                if (g_recent.size() > kAvg) g_recent.pop_front();
                g_recentAt = GetTickCount64();
            }
            pending.pop_front();
        }
        SYSTEMTIME t;
        GetLocalTime(&t);
        char now[16];
        snprintf(now, sizeof(now), "%02d:%02d:%02d", t.wHour, t.wMinute, t.wSecond);
        for (auto& l : lines) fprintf(g_log, "%s %s\n", now, l.c_str());
        if (!order && !rows.empty()) {
            order = true;
            fprintf(g_log, "%s layers from the top one on:    %s\n", now, shared()->topOrder);
        }
        for (const Row& r : rows) {
            if (!first) {
                first = r.at;
                const int ago = int(double(qpc() - first) / ticksPerMs());
                FILETIME ft;
                GetSystemTimeAsFileTime(&ft);
                ULARGE_INTEGER u{{ft.dwLowDateTime, ft.dwHighDateTime}};
                u.QuadPart -= uint64_t(ago) * 10000;
                ft = {u.LowPart, u.HighPart};
                SYSTEMTIME a, b;
                FileTimeToSystemTime(&ft, &a);
                SystemTimeToTzSpecificLocalTime(nullptr, &a, &b);
                fprintf(g_log, "%s second 0 in the csv is %02d:%02d:%02d.%03d\n", now, b.wHour, b.wMinute, b.wSecond, b.wMilliseconds);
            }
            char gpu[64] = ",,";  // empty when unknown
            if (r.done)
                snprintf(gpu, sizeof(gpu), "%d,%.2f,%.2f", r.gpuOpen, double(r.done - r.answered) / ticksPerMs(), double(r.late) / ticksPerMs());
            fprintf(g_csv, "%.4f,%llu,%llu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%d,%d,%s,%lld,%u\n", double(r.at - first) / ticksPerMs() / 1000,
                    (unsigned long long)r.frame, (unsigned long long)r.real, r.delta, r.vd, r.total, r.hand, r.given, r.held,
                    double(r.at - r.answered) / ticksPerMs(), r.appOpen, r.runtimeOpen, gpu, (long long)r.vdDisplay, r.counter);
            window.push_back(r);
        }
        const double sec = double(qpc() - from) / ticksPerMs() / 1000;
        if (sec >= 10 || last) {
            std::vector<double> d, v, tot, hand, given, held;
            std::vector<double> done;
            int uneven = 0, starts = 0, appOpen = 0, gpuOpen = 0, late = 0;
            const double usual = [&] {
                std::vector<double> iv;
                for (size_t i = 1; i < window.size(); i++) iv.push_back(double(window[i].released - window[i - 1].released) / ticksPerMs());
                return at(iv, 0.5);
            }();
            for (const Row& r : window) {
                if (g.toQpc && r.total <= 0) continue;  // due before a pause (loading): says nothing
                d.push_back(r.delta), v.push_back(r.vd), tot.push_back(r.total), hand.push_back(r.hand);
                given.push_back(r.given), held.push_back(r.held);
                appOpen = std::max(appOpen, r.appOpen);
                gpuOpen = std::max(gpuOpen, r.gpuOpen);
                if (r.done) done.push_back(double(r.done - r.answered) / ticksPerMs()), late += r.late > 0;
                if (lastStart && r.frame == lastFrame + 1) {
                    starts++;
                    if (std::abs(double(r.released - lastStart) / ticksPerMs() - usual) > 1) uneven++;
                }
                lastStart = r.released;
                lastFrame = r.frame;
            }
            const int lost = g_unmatched.exchange(0), noTime = g_noTime.exchange(0);
            if (!window.empty())
                fprintf(g_log,
                        "%s %5.1f fps | TOTAL %5.1f ms (5%% below %.1f, 5%% above %.1f) | t-delta %5.1f (%.1f, %.1f) | runtime %5.1f "
                        "(%.1f, %.1f) | app waited %.1f | handed in %+.1f after the answer | display time given to the app off by "
                        "%+.1f | uneven starts %d of %d%s\n",
                        now, double(window.size()) / sec, mean(tot), at(tot, .05), at(tot, .95), mean(d), at(d, .05), at(d, .95),
                        mean(v), at(v, .05), at(v, .95), mean(held), mean(hand), mean(given), uneven, starts,
                        noTime ? " | NO DISPLAY TIMES: the runtime can't convert them, only t-delta counts" : "");
            if (!done.empty())
                fprintf(g_log, "%s   LATE %d of %d frames | GPU done %.1f after the answer (5%% above %.1f, 1%% above %.1f, last %.1f) | frames at most: DCS %d, GPU %d\n",
                        now, late, int(done.size()), at(done, .5), at(done, .95), at(done, .99), at(done, 1), appOpen, gpuOpen);
            if (lost)
                fprintf(g_log, "%s %d frames without a match%s\n", now, lost,
                        shared()->topLoaded ? ": the top layer must be ABOVE the bottom one, and frame generation off"
                                            : ": the top layer isn't loaded");
            window.clear();
            from = qpc();
        }
        fflush(g_log);
        fflush(g_csv);
        if (first) writePerf(perf, first);
        if (!last) drawBoard();
        if (last) break;
    }
    fclose(g_log);
    fclose(g_csv);
    if (g_perfCsv) fclose(g_perfCsv);
    g_log = g_csv = g_perfCsv = nullptr;
}
std::thread g_writer;

XrResult XRAPI_CALL endFrame(XrSession s, const XrFrameEndInfo* info) {
    const uint32_t counter = g_counter.handedIn(info);
    Shared* sh = shared();
    Wait w;
    {
        std::lock_guard lock(g_mutex);
        w = g_waits[g_beginN % kRing];
        g_ended = std::max(g_ended, w.n);
    }
    const int64_t now = qpc();
    const bool same = sh->thread == GetCurrentThreadId();
    if (!g_run) return g.end(s, info);
    if (!same || !sh->frame || !w.n) {
        g_unmatched++;
        return endWithBoard(s, info, same);
    }
    Row r{now, sh->released, w.returned, sh->frame, w.n};
    r.delta = double(w.returned - sh->released) / ticksPerMs();
    r.held = double(sh->released - sh->called) / ticksPerMs();
    r.hand = double(sh->endCalled - w.returned) / ticksPerMs();
    r.given = double(sh->given - w.display) / 1e6;
    LARGE_INTEGER shown;
    if (g.toQpc && XR_SUCCEEDED(g.toQpc(g_instance, w.display, &shown))) {
        r.vd = double(shown.QuadPart - w.returned) / ticksPerMs();
        r.total = double(shown.QuadPart - sh->released) / ticksPerMs();
    } else {
        g_noTime++;
    }
    r.endCalled = sh->endCalled;
    r.period = int64_t(double(w.period) / 1e6 * ticksPerMs());
    r.appOpen = sh->open;
    r.runtimeOpen = w.openBefore;
    r.vdDisplay = w.display;
    r.counter = counter;
    r.mark = g_context ? ++g_mark : 0;
    if (r.mark) bitxr::GpuDone::get().mark(g_context, r.mark, gpuDone);
    {
        std::lock_guard lock(g_rowMutex);
        g_rows.push_back(r);
    }
    return endWithBoard(s, info, same);
}

void started(const std::string& order) {
    char dir[MAX_PATH] = "", exe[MAX_PATH] = "";
    std::string home;
    if (!GetEnvironmentVariableA("XRLAT_DIR", dir, sizeof(dir))) {
        HMODULE me = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<const char*>(&started), &me);
        GetModuleFileNameA(me, dir, sizeof(dir));
        if (char* slash = strrchr(dir, '\\')) *slash = 0;
        home = dir;
        strcat_s(dir, "\\logs");
    } else {
        home = dir;
    }
    g_ini = home + "\\latency.ini";
    CreateDirectoryA(dir, nullptr);
    GetModuleFileNameA(nullptr, exe, sizeof(exe));
    SYSTEMTIME t;
    GetLocalTime(&t);
    char base[MAX_PATH + 64];
    snprintf(base, sizeof(base), "%s\\latency-%04d%02d%02d-%02d%02d%02d", dir, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    g_log = _fsopen((std::string(base) + ".log").c_str(), "w", _SH_DENYWR);
    g_csv = _fsopen((std::string(base) + ".csv").c_str(), "w", _SH_DENYWR);
    if (!g_log || !g_csv) {
        if (g_log) fclose(g_log);
        if (g_csv) fclose(g_csv);
        return;
    }
    g_perfPath = std::string(base) + "-perf.csv";
    fprintf(g_csv, "seconds,app_frame,runtime_frame,t_delta_ms,runtime_ms,total_ms,handed_in_after_answer_ms,given_minus_real_display_ms,app_waited_ms,"
               "reached_runtime_after_answer_ms,app_frames_open,runtime_frames_open_when_asked,gpu_frames_open,gpu_done_after_answer_ms,late_ms,runtime_display_time_ns,counter\n");
    say("%s", exe);
    say("TOTAL = the app let go until the real predicted display time = t-delta + runtime");
    say("t-delta = the app let go until the runtime's answer for that frame; runtime = that answer until the display time");
    say("LATE = the GPU finished the frame after the runtime's next answer (a refresh later if the runtime was asked for it with another frame open)");
    say("layers from the bottom one on: %s", order.c_str());
    if (!g.toQpc) say("the runtime can't convert display times: no TOTAL");
    g_order = order;
    readSettings();
    g_quad.setInstance(g_instance, g.gipa);
    // The writer may outlive the layer's unloading: keep the DLL.
    g_recent.clear();  // no writer runs now
    g_perf.clear();
    HMODULE pin;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<const char*>(&started), &pin);
    g_run = true;
    g_writer = std::thread(writer);
}
void stopped() {
    bitxr::stopPerfStats();
    if (!g_run.exchange(false)) return;
    if (g_writer.joinable()) g_writer.join();
}

#endif

XrResult XRAPI_CALL destroyInstance(XrInstance i) {
    stopped();
    return g.destroy(i);
}

XrResult XRAPI_CALL getInstanceProcAddr(XrInstance i, const char* name, PFN_xrVoidFunction* f) {
    if (!g.gipa) return XR_ERROR_HANDLE_INVALID;
    const XrResult r = g.gipa(i, name, f);
    if (XR_FAILED(r) || !name || !f || !*f) return r;
    if (!strcmp(name, "xrWaitFrame")) *f = reinterpret_cast<PFN_xrVoidFunction>(waitFrame);
    if (!strcmp(name, "xrBeginFrame")) *f = reinterpret_cast<PFN_xrVoidFunction>(beginFrame);
    if (!strcmp(name, "xrEndFrame")) *f = reinterpret_cast<PFN_xrVoidFunction>(endFrame);
#ifndef XRLAT_TOP
    if (!strcmp(name, "xrCreateSession")) *f = reinterpret_cast<PFN_xrVoidFunction>(createSession);
    if (!strcmp(name, "xrDestroySession")) *f = reinterpret_cast<PFN_xrVoidFunction>(destroySession);
    if (!strcmp(name, "xrCreateSwapchain")) *f = reinterpret_cast<PFN_xrVoidFunction>(createSwapchain);
    if (!strcmp(name, "xrDestroySwapchain")) *f = reinterpret_cast<PFN_xrVoidFunction>(destroySwapchain);
    if (!strcmp(name, "xrAcquireSwapchainImage")) *f = reinterpret_cast<PFN_xrVoidFunction>(acquireImage);
    if (!strcmp(name, "xrReleaseSwapchainImage")) *f = reinterpret_cast<PFN_xrVoidFunction>(releaseImage);
#endif
    if (!strcmp(name, "xrDestroyInstance")) *f = reinterpret_cast<PFN_xrVoidFunction>(destroyInstance);
    return r;
}

XrResult XRAPI_CALL createInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* layer, XrInstance* instance) {
    if (!info || !layer || !layer->nextInfo || strcmp(layer->nextInfo->layerName, LAYER_NAME)) return XR_ERROR_INITIALIZATION_FAILED;
    std::string order;
    for (auto* n = layer->nextInfo; n; n = n->next) order += (order.empty() ? "" : " > ") + std::string(n->layerName);
    XrApiLayerCreateInfo chain = *layer;
    chain.nextInfo = layer->nextInfo->next;
    XrResult r = XR_ERROR_EXTENSION_NOT_PRESENT;
#ifndef XRLAT_TOP
    // To place display times on the PC's clock. Without it if the runtime doesn't have it.
    const char* ext = XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME;
    std::vector<const char*> exts(info->enabledExtensionNames, info->enabledExtensionNames + info->enabledExtensionCount);
    if (std::none_of(exts.begin(), exts.end(), [&](const char* e) { return !strcmp(e, ext); })) {
        exts.push_back(ext);
        XrInstanceCreateInfo more = *info;
        more.enabledExtensionCount = uint32_t(exts.size());
        more.enabledExtensionNames = exts.data();
        r = layer->nextInfo->nextCreateApiLayerInstance(&more, &chain, instance);
    }
    if (r == XR_ERROR_EXTENSION_NOT_PRESENT)
#endif
        r = layer->nextInfo->nextCreateApiLayerInstance(info, &chain, instance);
    if (XR_FAILED(r)) return r;
    stopped();  // an instance the app never destroyed
    g = {};
    g.gipa = layer->nextInfo->nextGetInstanceProcAddr;
    g_instance = *instance;
    auto get = [&](const char* name, auto& f) {
        PFN_xrVoidFunction p = nullptr;
        if (XR_SUCCEEDED(g.gipa(*instance, name, &p))) f = reinterpret_cast<std::decay_t<decltype(f)>>(p);
    };
    get("xrWaitFrame", g.wait);
    get("xrBeginFrame", g.begin);
    get("xrEndFrame", g.end);
    get("xrDestroyInstance", g.destroy);
    get("xrCreateSession", g.createSession);
    get("xrDestroySession", g.destroySession);
    get("xrCreateSwapchain", g.createChain);
    get("xrDestroySwapchain", g.destroyChain);
    get("xrEnumerateSwapchainImages", g.chainImages);
    get("xrAcquireSwapchainImage", g.acquire);
    get("xrReleaseSwapchainImage", g.release);
    get("xrConvertTimeToWin32PerformanceCounterKHR", g.toQpc);
    {
        std::lock_guard lock(g_mutex);
        g_waitN = g_beginN = g_ended = 0;
        std::fill(std::begin(g_waits), std::end(g_waits), Wait{});
    }
    // The bottom one is created first; its log names the top one's order once frames come.
    started(order);
    return r;
}

}  // namespace

#ifndef XRLAT_TOP
void bitxr::logf(const char* f, ...) {
    char b[1000];
    va_list a;
    va_start(a, f);
    vsnprintf(b, sizeof(b), f, a);
    va_end(a);
    say("%s", b);
}
#endif

extern "C" __declspec(dllexport) XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(const XrNegotiateLoaderInfo* loader, const char*,
                                                                                         XrNegotiateApiLayerRequest* request) {
    if (!loader || !request || loader->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        loader->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
        loader->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION)
        return XR_ERROR_INITIALIZATION_FAILED;
    request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    request->layerApiVersion = XR_CURRENT_API_VERSION;
    request->getInstanceProcAddr = getInstanceProcAddr;
    request->createApiLayerInstance = createInstance;
    return XR_SUCCESS;
}
