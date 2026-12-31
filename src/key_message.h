#pragma once
// The answer to a keyboard shortcut (hotkeys.h) or the switch button (tilt.h): one line in the headset that
// says what the switch is now, for two seconds, a bit below straight ahead. The two
// controllers have a row each, the left's half a row above and the right's half a row below. It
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
    enum Row { kMiddle, kLeft, kRight, kRows };  // kMiddle overlaps the others: the newest shows
    static KeyMessage& get(int row);
    void setInstance(XrInstance instance, PFN_xrGetInstanceProcAddr gipa) { m_quad.setInstance(instance, gipa); }
    void show(const std::string& text, uint32_t ms = 2000);  // replaces the one showing in its row
    bool active() const { return m_wanted || m_until; }
    // The message to submit with this frame, or null.
    const XrCompositionLayerBaseHeader* layer(XrSession session, const QuadGpu& gpu);
    void refused(XrResult res);
    void sessionOver();  // before xrDestroySession
    void shutdown();     // stops the worker

private:
    explicit KeyMessage(int row) : m_row(row) {}
    static constexpr int kW = 640, kH = 68;
    void worker();

    void hide() { m_wanted = false, m_until = 0; }

    const int m_row;
    uint32_t m_showMs = 2000;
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
