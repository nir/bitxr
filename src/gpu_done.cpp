#include "gpu_done.h"

#include <thread>

#include "log.h"

namespace bitxr {

using Microsoft::WRL::ComPtr;

GpuDone& GpuDone::get() {
    static GpuDone& s = *new GpuDone;  // never destroyed: the thread may outlive everything
    return s;
}

bool GpuDone::mark(ID3D11DeviceContext* context, uint64_t frame, Fn fn) {
    if (!context) return false;
    std::lock_guard lock(m_mutex);
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (device != m_device) {
        m_device = device;
        m_fence.Reset();
        m_value = 0;
        ComPtr<ID3D11Device5> d5;
        if (FAILED(device.As(&d5)) || FAILED(d5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence))))
            logf("pacing: no GPU fence, so late frames on the GPU don't count");
    }
    ComPtr<ID3D11DeviceContext4> c4;
    if (!m_fence || m_jobs.size() > 8 || FAILED(context->QueryInterface(IID_PPV_ARGS(&c4)))) return false;
    if (FAILED(c4->Signal(m_fence.Get(), ++m_value))) return false;
    if (!m_started) {
        std::thread([this] { worker(); }).detach();
        m_started = true;
    }
    m_jobs.push_back({m_fence, m_value, frame, fn});
    m_cv.notify_one();
    return true;
}

void GpuDone::reset() {
    std::lock_guard lock(m_mutex);
    m_jobs.clear();
    m_fence.Reset();
    m_device.Reset();
}

void GpuDone::worker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);  // it only takes the time
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (;;) {
        Job job;
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [&] { return !m_jobs.empty(); });
            job = std::move(m_jobs.front());
            m_jobs.pop_front();
        }
        if (!event || FAILED(job.fence->SetEventOnCompletion(job.value, event))) continue;
        // A timed-out wait leaves the event to come later: hence the loop.
        bool done = false;
        for (int i = 0; i < 5 && !done; i++) {
            WaitForSingleObject(event, 100);
            done = job.fence->GetCompletedValue() >= job.value;
        }
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        if (done) job.fn(job.frame, t.QuadPart);
    }
}

}  // namespace bitxr
