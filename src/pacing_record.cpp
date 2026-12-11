#include "pacing_record.h"

#include <windows.h>

#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "log.h"

namespace bitxr {
namespace {

constexpr size_t kMaxQueued = 100000;

std::mutex g_mutex;
std::condition_variable g_cv;
std::vector<PacingRow> g_queue;
FILE* g_file = nullptr;    // owned by the writer once opened
bool g_close = false;      // writer closes the file when the queue is empty
bool g_thread = false;
uint64_t g_lost = 0;
int64_t g_freq = 1, g_t0 = 0, g_x0 = 0;  // QPC frequency, first release (QPC), first display time (XrTime)

double qms(int64_t q) { return q ? double(q - g_t0) * 1000.0 / double(g_freq) : NAN; }
double xms(int64_t x) { return x ? double(x - g_x0) / 1e6 : NAN; }

void writeRow(FILE* f, const PacingRow& r) {
    if (r.kind == 'D') {
        fprintf(f, "D,%llu\n", (unsigned long long)r.id);
        return;
    }
    if (!g_t0 && r.release) g_t0 = r.release;
    if (!g_x0 && r.displayXr) g_x0 = r.displayXr;
    // nan prints as "nan" in MSVC's printf, which spreadsheets and pandas read.
    fprintf(f, "F,%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%u,%u,%u,%u,%.3f\n",
            (unsigned long long)r.id, qms(r.call), qms(r.release), qms(r.begin), qms(r.end), qms(r.displayQpc),
            xms(r.displayXr), xms(r.submitXr), xms(r.locateRender), xms(r.locateOther), r.gpuStart, r.gpu, r.gpuDone,
            r.odd, (unsigned)r.gpuStatus, r.tidWait, r.tidEnd, xms(r.vdXr));
}

void writer() {
    std::vector<PacingRow> batch;
    for (;;) {
        FILE* f;
        bool close;
        uint64_t lost;
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait_for(lock, std::chrono::seconds(1), [] { return !g_queue.empty() || g_close; });
            batch.swap(g_queue);
            f = g_file;
            close = g_close && g_queue.empty();
            lost = g_lost;
            g_lost = 0;
        }
        if (f) {
            for (auto& r : batch) writeRow(f, r);
            if (lost) fprintf(f, "# %llu rows lost (writer behind)\n", (unsigned long long)lost);
            fflush(f);
        }
        batch.clear();
        if (close && f) {
            fclose(f);
            std::lock_guard lock(g_mutex);
            if (g_file == f) g_file = nullptr;
            g_close = false;
        }
    }
}

}  // namespace

PacingRecorder& PacingRecorder::get() {
    static PacingRecorder r;
    return r;
}

std::wstring PacingRecorder::start(int64_t qpcFreq) {
    if (m_on) return L"";
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf_s(name, L"\\pacing-%04d%02d%02d-%02d%02d%02d.csv", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
               t.wSecond);
    const std::wstring path = logDir() + name;
    {
        std::lock_guard lock(g_mutex);
        if (g_file) return L"";  // the last file is still being closed; the caller retries
    }
    FILE* f = _wfsopen(path.c_str(), L"w", _SH_DENYWR);
    if (!f) return L"";
    setvbuf(f, nullptr, _IOFBF, 1 << 20);
    fprintf(f,
            "# BitXR frame pacing record. Times in ms. QPC columns from the first release; xr columns from the "
            "first predicted display time; gpu_* from release (estimates). odd bits: 1 display time repeated, "
            "2 not this frame's display time, 4 views for another time, 8 uneven hand-in. gpu_status: 1 ready, "
            "0 no query, 2 disjoint, 3 timed out, 4 reversed, 5 no context, 6 no xrBeginFrame. A D row marks a "
            "frame (by id) found to be dropped. display_xr is what DCS got; vd_display_xr what VD gave (they differ "
            "with [pacing] display_shift_ms or wait_shift_ms).\n"
            "kind,id,call,release,begin,end,display,display_xr,submit_xr,locate_render_xr,locate_other_xr,"
            "gpu_start,gpu,gpu_done,odd,gpu_status,tid_wait,tid_end,vd_display_xr\n");
    {
        std::lock_guard lock(g_mutex);
        g_freq = qpcFreq > 0 ? qpcFreq : 1;
        g_t0 = g_x0 = 0;
        g_queue.reserve(4096);
        g_file = f;
        g_close = false;
        if (!g_thread) {
            // The thread runs code in this DLL, which the log already pins.
            std::thread(writer).detach();
            g_thread = true;
        }
    }
    m_on = true;
    return path;
}

void PacingRecorder::stop() {
    if (!m_on) return;
    m_on = false;
    {
        std::lock_guard lock(g_mutex);
        g_close = true;
    }
    g_cv.notify_one();
}

void PacingRecorder::push(const PacingRow& r) {
    if (!m_on) return;
    {
        std::lock_guard lock(g_mutex);
        if (g_queue.size() >= kMaxQueued) {
            g_lost++;
            return;
        }
        g_queue.push_back(r);
    }
    // No notify: the writer wakes once a second, so the frame loop never
    // makes a system call here.
}

}  // namespace bitxr
