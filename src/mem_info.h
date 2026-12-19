#pragma once
// How full the memory is, for the overlay ([panel] memory): the PC's RAM, what
// DCS holds of it, the graphics card's memory, and how fast Windows is moving
// memory to the page file because RAM ran short. For use from one thread, the
// overlay's worker: no frame ever waits for these calls.

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdint>
#include <deque>
#include <utility>

namespace bitxr {

class MemInfo {
public:
    struct Reading {  // GB (1024^3); -1 = unknown
        double ramUsed = -1, ramTotal = -1;
        double appInRam = -1, appTotal = -1;  // this process: in RAM, and everything it asked for
        double gpuUsed = -1, gpuTotal = -1;   // the whole card, as every program shares it
        double swapMBs = 0;                   // written to the page file: MB/s over the last 5 s,
        double swapMB = 0;                    // and MB in the last 30 s
        // Moved off the card to make room, all programs, by NVIDIA's count: MB/s over the
        // last 2 s, and MB in the last 30 s.
        double evictMBs = -1, evictMB = 0;
        // This process on the card, by Windows' count, GB: in use, and how much it should
        // stay under. Memory it isn't using can stay on the card without being counted.
        double gpuUse = -1, gpuBudget = -1;
    };
    Reading read();
    void restart() { m_written.clear(), m_evicted.clear(); }  // after a pause: no average over the gap

private:
    void readGpu(Reading& r);
    void readSwap(Reading& r);
    void readBudget(Reading& r);

    void* m_gpu = nullptr;  // NvPhysicalGpuHandle
    bool m_gpuTried = false;
    uint64_t m_fakeAt = 0;  // BITXR_FAKE_SWAP: the last reading, and the pages so far
    double m_fakePages = 0;
    std::deque<std::pair<uint64_t, uint64_t>> m_evicted;  // (ms, bytes so far)
    Microsoft::WRL::ComPtr<IDXGIAdapter3> m_adapter;
    bool m_adapterTried = false;
    std::deque<std::pair<uint64_t, uint32_t>> m_written;  // (ms, pages written to the page file since boot)
};

}  // namespace bitxr
