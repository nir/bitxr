// Stands in for Virtual Desktop's LibOVR in test.exe: every 25th call has one more dropped frame.
#include "perf_stats.h"
extern "C" __declspec(dllexport) int32_t ovr_GetPerfStats(void*, bitxr::PerfStats* out) {
    static int n = 0;
    n++;
    *out = {};
    out->count = 1;
    out->frame[0].vsync = 1000 + n;
    out->frame[0].appFrame = n;
    out->frame[0].appDropped = n / 25;
    out->frame[0].motionToPhoton = 0.05f;
    return 0;
}
