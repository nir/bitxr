#include "mem_info.h"

#include <windows.h>

#include <nvapi.h>
#include <psapi.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>

namespace bitxr {
namespace {

constexpr double kGB = 1024.0 * 1024.0 * 1024.0;
constexpr uint64_t kEvictMs = 2000;
constexpr uint64_t kSpeedMs = 5000, kVolumeMs = 30000;  // the swapping speed is an average over the first

// Windows' counters since boot (SystemPerformanceInformation). Not documented in
// full, hence the checks in readSwap: without them the speed is left out.
struct SystemPerf {
    int64_t ioTime[4];
    uint32_t ioCount[3];
    uint32_t availablePages;
    uint32_t commit[3];
    uint32_t faults[5];
    uint32_t pagesRead, pageReads, cacheRead, cacheReads;
    uint32_t pageFilePagesWritten, pageFileWrites;  // memory moved out to free up RAM
    uint32_t mappedPagesWritten, mappedWrites;      // ordinary files
    uint8_t rest[1024];                             // newer versions of Windows have more
};
static_assert(offsetof(SystemPerf, availablePages) == 44 && offsetof(SystemPerf, pageFilePagesWritten) == 96);
constexpr ULONG kSystemPerformanceInformation = 2;
using NtQuerySystemInformationFn = LONG(WINAPI*)(ULONG, void*, ULONG, ULONG*);

}  // namespace

MemInfo::Reading MemInfo::read() {
    Reading r;
    MEMORYSTATUSEX ms = {sizeof(ms)};
    if (GlobalMemoryStatusEx(&ms)) {
        r.ramTotal = double(ms.ullTotalPhys) / kGB;
        r.ramUsed = double(ms.ullTotalPhys - ms.ullAvailPhys) / kGB;
    }
    // In RAM: DCS's own memory there, each page once. Not the working set, which counts
    // a page at every address it is mapped at, and memory shared with other programs
    // (the graphics driver's too): it can grow past the RAM in the PC. Older Windows
    // (before 10 22H2 with the 2023-09 update) doesn't know this count: unknown there.
    PROCESS_MEMORY_COUNTERS_EX2 pm = {sizeof(pm)};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm))) {
        r.appTotal = double(pm.PrivateUsage) / kGB;
        r.appInRam = double(pm.PrivateWorkingSetSize) / kGB;
    } else {
        PROCESS_MEMORY_COUNTERS_EX old = {sizeof(old)};
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&old), sizeof(old)))
            r.appTotal = double(old.PrivateUsage) / kGB;
    }
    readGpu(r);
    readSwap(r);
    readBudget(r);
    return r;
}

void MemInfo::readGpu(Reading& r) {
    if (!m_gpuTried) {  // the first GPU, as for the GPU load
        m_gpuTried = true;
        NvPhysicalGpuHandle gpus[NVAPI_MAX_PHYSICAL_GPUS] = {};
        NvU32 count = 0;
        if (NvAPI_EnumPhysicalGPUs(gpus, &count) == NVAPI_OK && count > 0) m_gpu = gpus[0];
    }
    if (!m_gpu) return;
    NV_GPU_MEMORY_INFO_EX info = {};
    info.version = NV_GPU_MEMORY_INFO_EX_VER;
    if (NvAPI_GPU_GetMemoryInfoEx((NvPhysicalGpuHandle)m_gpu, &info) != NVAPI_OK || !info.dedicatedVideoMemory ||
        info.curAvailableDedicatedVideoMemory > info.dedicatedVideoMemory)
        return;
    r.gpuTotal = double(info.dedicatedVideoMemory) / kGB;
    r.gpuUsed = double(info.dedicatedVideoMemory - info.curAvailableDedicatedVideoMemory) / kGB;

    const uint64_t now = GetTickCount64();
    uint64_t evicted = info.dedicatedVideoMemoryEvictionsSize;
    // BITXR_FAKE_EVICT (MB/s) replaces the count, for tests.
    char fake[32];
    if (GetEnvironmentVariableA("BITXR_FAKE_EVICT", fake, sizeof(fake)) > 0)
        evicted = uint64_t(double(now) / 1000.0 * atof(fake) * 1048576.0);
    if (!m_evicted.empty() && evicted < m_evicted.back().second) m_evicted.clear();  // a driver restart starts it over
    m_evicted.emplace_back(now, evicted);
    while (m_evicted.size() > 2 && now - m_evicted[1].first >= kVolumeMs) m_evicted.pop_front();
    r.evictMB = double(evicted - m_evicted.front().second) / 1048576.0;
    size_t i = m_evicted.size() - 1;
    while (i > 0 && now - m_evicted[i].first < kEvictMs) i--;
    const uint64_t span = now - m_evicted[i].first;
    r.evictMBs = span ? double(evicted - m_evicted[i].second) / 1048.576 / double(span) : 0;
}

void MemInfo::readBudget(Reading& r) {
    if (!m_adapterTried) {  // the card with the most memory of its own
        m_adapterTried = true;
        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> a;
        SIZE_T most = 0;
        for (UINT i = 0; factory->EnumAdapters1(i, a.ReleaseAndGetAddressOf()) == S_OK; i++) {
            DXGI_ADAPTER_DESC1 d = {};
            if (SUCCEEDED(a->GetDesc1(&d)) && d.DedicatedVideoMemory > most && SUCCEEDED(a.As(&m_adapter)))
                most = d.DedicatedVideoMemory;
        }
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO v = {};
    if (!m_adapter) return;
    if (SUCCEEDED(m_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &v))) {
        r.gpuUse = double(v.CurrentUsage) / kGB;
        r.gpuBudget = double(v.Budget) / kGB;
    }
}

void MemInfo::readSwap(Reading& r) {
    static const auto query = reinterpret_cast<NtQuerySystemInformationFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation")));
    SystemPerf p = {};
    ULONG got = 0;
    if (!query || query(kSystemPerformanceInformation, &p, sizeof(p), &got) != 0 ||
        got < offsetof(SystemPerf, mappedWrites))
        return;
    const uint64_t now = GetTickCount64();
    // BITXR_FAKE_SWAP (MB/s) replaces the count, for tests.
    char fake[32];
    if (GetEnvironmentVariableA("BITXR_FAKE_SWAP", fake, sizeof(fake)) > 0) {
        if (m_fakeAt) m_fakePages += double(now - m_fakeAt) / 1000.0 * atof(fake) * 256.0;
        m_fakeAt = now;
        p.pageFilePagesWritten = uint32_t(uint64_t(m_fakePages));
    }
    m_written.emplace_back(now, p.pageFilePagesWritten);
    while (m_written.size() > 2 && now - m_written[1].first >= kVolumeMs) m_written.pop_front();
    auto mbSince = [&](const std::pair<uint64_t, uint32_t>& then) {
        return double(uint32_t(p.pageFilePagesWritten - then.second)) / 256.0;  // right across a wrap, too
    };
    r.swapMB = mbSince(m_written.front());
    size_t i = m_written.size() - 1;
    while (i > 0 && now - m_written[i].first < kSpeedMs) i--;
    const uint64_t span = now - m_written[i].first;
    if (span >= 1000) r.swapMBs = mbSince(m_written[i]) * 1000.0 / double(span);
}

}  // namespace bitxr
