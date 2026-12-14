#pragma once
// The stats panel ([panel]): a small board of numbers that floats in the
// headset, for judging what a setting saves without another tool. Frame rate,
// GPU load, frame times, and what BitXR is doing right now.
//
// It is an OpenXR quad layer of its own, submitted on top of the app's layers
// and fixed to the head: nothing is drawn into the app's images, so foveation
// and upscaling don't touch it. A worker thread draws the text (GDI) about
// twice a second; the render thread only copies the finished picture into the
// panel's swapchain. Off, it does nothing and holds no swapchain.
//
// All calls are made with the layer's mutex held.

#include <d3d11.h>
#include <windows.h>
#include <wrl/client.h>

#include <openxr/openxr.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "config.h"

namespace bitxr {

class StatsPanel {
public:
    // What the layer knows about the moment; the rest is measured here.
    struct Status {
        double gpuLoad = -1;  // percent, the driver's average over a second; -1 = unknown
        int sceneW = 0, sceneH = 0, eyeW = 0, eyeH = 0;
        bool geometry = false, effects = false, ssaoOff = false;  // the switches
        bool adaptive = false, stepDown = false, ssaoSkipped = false;
    };

    static StatsPanel& get();
    // The next layer's xrGetInstanceProcAddr, for the calls BitXR has no hook for.
    void setInstance(XrInstance instance, PFN_xrGetInstanceProcAddr gipa);
    void configure(const Config& cfg);
    bool on() const { return m_on; }

    void onBegin(ID3D11DeviceContext* imm);
    // Measures the frame being handed in. True when a fresh Status is wanted
    // (4 times a second): call onStatus then.
    bool onEnd(ID3D11DeviceContext* imm);
    void onStatus(const Status& st);
    // The panel to submit with this frame, or null.
    const XrCompositionLayerBaseHeader* layer(XrSession session, ID3D11DeviceContext* imm);
    // The runtime refused a frame that had the panel: no panel in this session.
    void refused(XrResult res);
    void sessionOver();  // before xrDestroySession
    void shutdown();     // stops the worker

private:
    static constexpr int kW = 640, kH = 360;
    struct Text {  // what the worker draws
        bool haveLoad = false, haveGpu = false, warm = false;
        double fps = 0, load = 0, frame[3] = {}, gpu[3] = {};
        Status st;
    };
    struct Timed {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint, begin, end;
        int age = 0;
    };
    struct Point {
        uint64_t at;
        float v;
    };
    void restart();  // empties the measuring window
    void dropQueries();
    void collect(ID3D11DeviceContext* imm, uint64_t now);
    void worker();
    void draw(const Text& t, std::vector<uint32_t>& px);
    bool create(XrSession session);
    void destroy();

    bool m_on = false;
    float m_xDeg = -14, m_yDeg = 12, m_scale = 1;
    std::string m_key;  // the settings that change what is measured

    XrInstance m_instance = XR_NULL_HANDLE;
    PFN_xrGetInstanceProcAddr m_gipa = nullptr;

    // Measuring, over the last kWindowMs.
    std::deque<Point> m_frames, m_gpuMs, m_load;
    int64_t m_lastEnd = 0, m_freq = 1;
    uint64_t m_since = 0, m_lastStatus = 0, m_lastText = 0;
    Timed m_cur;
    bool m_open = false;
    std::deque<Timed> m_pending;
    std::vector<Timed> m_free;

    // Swapchain.
    XrSession m_session = XR_NULL_HANDLE;
    XrSwapchain m_chain = XR_NULL_HANDLE;
    XrSpace m_space = XR_NULL_HANDLE;
    std::vector<ID3D11Texture2D*> m_images;  // owned by the runtime
    bool m_bgra = false, m_failed = false, m_haveImage = false;
    int m_acquired = -1;  // an image acquired but not ready to write yet
    XrCompositionLayerQuad m_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};

    // Worker.
    std::thread m_thread;
    std::mutex m_wm;
    std::condition_variable m_cv;
    bool m_stop = false, m_haveText = false, m_havePx = false;
    Text m_text;
    std::vector<uint32_t> m_px;  // RGBA, premultiplied
};

}  // namespace bitxr
