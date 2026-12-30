#pragma once
// When the GPU is done with each frame, on the CPU's clock: a fence signalled at
// the end of the app's frame, and a thread that waits for it.

#include <d3d11_4.h>
#include <wrl/client.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>

namespace bitxr {

class GpuDone {
public:
    using Fn = void (*)(uint64_t frame, int64_t qpc);
    static GpuDone& get();
    // At xrEndFrame, on the app's immediate context. fn runs on the thread here,
    // once the GPU has done everything before this. false: it won't.
    bool mark(ID3D11DeviceContext* context, uint64_t frame, Fn fn);
    void reset();  // the session ends: lets go of the device

private:
    GpuDone() = default;
    void worker();
    struct Job {
        Microsoft::WRL::ComPtr<ID3D11Fence> fence;
        uint64_t value, frame;
        Fn fn;
    };
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Job> m_jobs;
    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11Fence> m_fence;
    uint64_t m_value = 0;
    bool m_started = false;
};

}  // namespace bitxr
