#pragma once
// A number in every frame's picture, counting up by one, drawn into both eyes. A recording made in
// the headset then shows which frames got there. latency_*.csv says which number each frame had.
//   The box, in cells: 10 wide, 7 high. A black frame half a cell wide, a white margin up to one
// cell; the number in digits (rows 1 to 2.5); then 3 rows of 8 cells (rows 3 to 6), black = 1, the
// highest bit first: 20 bits of the number and 4 to check them. read_counter.py knows this too.
#include <windows.h>
#include <unknwn.h>
#include <d3d11.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <deque>
#include <map>
#include <mutex>
#include <vector>

namespace bitxr {

class Counter {
public:
    bool set(bool on, int downDeg);  // from latency.ini; true: changed
    void created(XrSwapchain chain, const XrSwapchainCreateInfo& info, PFN_xrEnumerateSwapchainImages images);
    void destroyed(XrSwapchain chain);
    void clear();
    void acquired(XrSwapchain chain, uint32_t index);
    // Draws the next number, if the frame before showed this swapchain to an eye.
    void releasing(XrSwapchain chain, ID3D11DeviceContext* context);
    // In xrEndFrame: the number in this frame's picture, 0 = none or not the same in both eyes.
    uint32_t handedIn(const XrFrameEndInfo* info);

private:
    struct View {
        XrRect2Di rect;
        XrFovf fov;
        uint32_t slice;
    };
    struct Chain {
        XrSwapchainCreateInfo info;
        std::vector<ID3D11Texture2D*> images;  // the runtime's
        std::vector<uint32_t> number;          // in each image
        std::deque<uint32_t> open;             // acquired, the oldest first
        int last = -1;                         // released last
        std::vector<View> views;               // as the last frame showed it
    };
    void draw(Chain& c, uint32_t index, ID3D11DeviceContext* context);
    const std::vector<uint32_t>& box(uint32_t n, int cell, uint32_t black);

    std::mutex m_mutex;
    std::map<XrSwapchain, Chain> m_chains;
    bool m_on = false, m_said = false;
    int m_down = 25;
    uint32_t m_next = 1;
    std::vector<uint32_t> m_px;
    uint32_t m_pxNumber = 0, m_pxBlack = 0;
    int m_pxCell = 0;
};

}  // namespace bitxr
