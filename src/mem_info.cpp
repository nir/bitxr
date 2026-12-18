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
    PROCESS_MEMORY_COUNTERS_EX pm = {sizeof(pm)};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm))) {
        r.appTotal = double(pm.PrivateUsage) / kGB;
        // The working set also counts files mapped into memory, so while loading it can pass the total.
        r.appInRam = std::min(double(pm.WorkingSetSize) / kGB, r.appTotal);
    }
    readGpu(r);
    readSwap(r);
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
