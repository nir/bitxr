#pragma once
// The stats panel ([panel]): a small board of numbers that floats in the
// headset, for judging what a setting saves without another tool. Frame rate,
// GPU load, frame times, and what BitXR is doing right now. The numbers roll on
// when a setting changes; they never start over. With [panel] memory=1 it is
// taller and also says how full the memory is.
//
// It is an OpenXR quad layer of its own, submitted on top of the app's layers
// and fixed to the head: nothing is drawn into the app's images, so foveation
// and upscaling don't touch it. A worker thread draws the text (GDI) about
// twice a second; the render thread only copies the finished picture into the
// panel's swapchain. Off, it does nothing and holds no swapchain.
//
// All calls are made with the layer's mutex held.

#include <cmath>
#include <d3d11.h>
#include <windows.h>

#include <openxr/openxr.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "config.h"
#include "head_quad.h"
#include "mem_info.h"

namespace bitxr {

class StatsPanel {
public:
    // What the layer knows about the moment; the rest is measured here.
    struct Status {
        double gpuLoad = -1;  // percent, the driver's average over a second; -1 = unknown
        float pacingWait = -1;   // [pacing]: the longest wait, ms; -1 = pacing off
        float pacingMargin = NAN;  // the GPU done this long before the deadline, ms; NAN = not known
        float pacingAhead = -1;  // how far ahead of the runtime BitXR lets the app go, ms; -1 = it doesn't pick that
        bool geometry = false, effects = false, ssaoOff = false;  // the switches
        bool adaptive = false, stepDown = false, perfForce = false, ssaoSkipped = false;
        // The lights of the aircraft and of others near it: their estimated GPU time in percent of a frame at the
        // headset's refresh rate; -1 = unknown.
        double floodLights = -1;
        float smearMs = -1;  // [fov] edge smear: its GPU time, p50 of the last 200 frames (ms); -1 = off
    };

    static StatsPanel& get();
    // The next layer's xrGetInstanceProcAddr, for the calls BitXR has no hook for.
    void setInstance(XrInstance instance, PFN_xrGetInstanceProcAddr gipa);
    void configure(const Config& cfg);
    bool on() const { return m_on; }

    // xrWaitFrame is returning to the app: ms from now until the frame's predicted display time.
    void onWait(double msToDisplay, double periodMs);
    // Measures the frame being handed in. True when a fresh Status is wanted
    // (4 times a second): call onStatus then.
    bool onEnd();
    void onStatus(const Status& st);
    // The panel to submit with this frame, or null.
    const XrCompositionLayerBaseHeader* layer(XrSession session, ID3D11DeviceContext* imm);
    // The runtime refused a frame that had the panel: no panel in this session.
    void refused(XrResult res) { m_quad.refused(res); }
    void sessionOver();  // before xrDestroySession
    void shutdown();     // stops the worker

private:
    static constexpr int kW = 500, kH = 448, kTallH = 642;  // kTallH: with the memory lines
    struct Text {  // what the worker draws
        bool haveLoad = false, warm = false, memory = false, haveLatency = false;
        double fps = 0, load = 0, latency = 0, frame[3] = {};  // frame: p50, p95, max
        Status st;
    };
    struct Point {
        uint64_t at;
        float v;
    };
    void clear();  // forgets what was measured
    void worker();
    struct Warning {  // behind a DCS line: memory is being moved out to make room
        double mbs = 0, strength = 0;  // strength: 1 = full colour, fading to 0 = not there
        uint64_t at = 0;               // when it last counted; 0 = not since the lines came on
        void update(bool counts, double speed, uint64_t now);
    };
    void draw(const Text& t, const MemInfo::Reading& mem, const Warning& swap, const Warning& evict,
              std::vector<uint32_t>& px);  // kW x kTallH, clear below

    bool m_on = false, m_memory = false;
    float m_xDeg = -14, m_yDeg = 4, m_scale = 1;

    bool m_minusHalf = false;  // [panel] latency_minus_half_frame
    std::deque<float> m_frames;  // ms, the last kFrames
    std::deque<float> m_latency;  // ms from xrWaitFrame's return to the predicted display time, the last kFrames
    std::deque<Point> m_load;    // the last kLoadMs
    int64_t m_lastEnd = 0, m_freq = 1;
    uint64_t m_lastStatus = 0, m_lastText = 0;

    HeadQuad m_quad{"panel", kW, kTallH};

    // Worker.
    std::thread m_thread;
    std::mutex m_wm;
    std::condition_variable m_cv;
    bool m_stop = false, m_haveText = false, m_havePx = false;
    Text m_text;
    std::vector<uint32_t> m_px;  // RGBA, premultiplied
    int m_pxH = kH;              // the rows of m_px that count
};

}  // namespace bitxr
