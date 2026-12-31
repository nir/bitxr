#pragma once
// The answer to a keyboard shortcut (hotkeys.h) or the freeze button (tilt.h): one line in the headset that
// says what the switch is now, for two seconds, a bit below straight ahead. It
// shows whether or not the stats panel does. The text is drawn on a thread of
// its own. All calls are made with the layer's mutex held.

#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

#include "head_quad.h"

namespace bitxr {

class KeyMessage {
public:
    static KeyMessage& get();
    void setInstance(XrInstance instance, PFN_xrGetInstanceProcAddr gipa) { m_quad.setInstance(instance, gipa); }
    void show(const std::string& text);  // replaces the one showing
    bool active() const { return m_wanted || m_until; }
    // The message to submit with this frame, or null.
    const XrCompositionLayerBaseHeader* layer(XrSession session, ID3D11DeviceContext* imm);
    void refused(XrResult res);
    void sessionOver();  // before xrDestroySession
    void shutdown();     // stops the worker

private:
    static constexpr int kW = 640, kH = 68;
    void worker();

    HeadQuad m_quad{"key message", kW, kH};
    bool m_wanted = false;  // drawn or being drawn, but not in the headset yet
    uint64_t m_until = 0;   // GetTickCount64; 0 = none showing
    std::vector<uint32_t> m_upload;

    std::thread m_thread;
    std::mutex m_wm;
    std::condition_variable m_cv;
    bool m_stop = false, m_havePx = false;
    std::string m_text;  // to draw
    std::vector<uint32_t> m_px;
};

}  // namespace bitxr
