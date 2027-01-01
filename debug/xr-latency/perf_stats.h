#pragma once
// What Virtual Desktop answers its own OpenXR runtime when that asks for performance numbers
// (ovr_GetPerfStats, once a frame): dropped frames and latencies, if it fills them in at all.
// Listens in on that call: the runtime keeps the function's address in its data, and gets ours there,
// which passes the call on and looks at the answer. No code is changed, and the answer isn't either.
#include <cstdint>

namespace bitxr {

// ovrPerfStats of the Oculus PC SDK.
struct PerfFrame {
    int32_t vsync, appFrame, appDropped;
    float motionToPhoton, queueAhead, appCpu, appGpu;  // seconds
    int32_t compositorFrame, compositorDropped;
    float compositorLatency, compositorCpu, compositorGpu, cpuStartToGpuEnd, gpuEndToVsync;
    int8_t aswActive, pad[3];
    int32_t aswToggled, aswPresented, aswFailed;
};
struct PerfStats {
    PerfFrame frame[5];  // the newest first
    int32_t count;
    int8_t anyDropped, pad[3];
    float gpuScale;
    int8_t aswAvailable, pad2[3];
    uint32_t process;
};
static_assert(sizeof(PerfFrame) == 72 && sizeof(PerfStats) == 380);

// got: on the runtime's thread, each time it asked. result: what the call returned, < 0 = failed.
bool listenPerfStats(void (*got)(int32_t result, const PerfStats& s));
void stopPerfStats();  // puts the address back

}  // namespace bitxr
