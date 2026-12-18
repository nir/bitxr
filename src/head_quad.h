#pragma once
// A picture that floats in the headset, fixed to the head: an OpenXR quad layer
// with a swapchain of its own, for the stats panel and the message after a
// keyboard shortcut. Nothing is drawn into the app's images.

#include <d3d11.h>
#include <windows.h>

#include <openxr/openxr.h>

#include <cstdint>
#include <vector>

namespace bitxr {

// Draws with GDI on a dark see-through board with rounded corners. Any thread.
class Board {
public:
    static constexpr COLORREF kBack = RGB(16, 20, 24), kInk = RGB(240, 244, 246);
    Board(int w, int h);
    ~Board();
    HDC dc() const { return m_dc; }  // null if GDI failed
    static HFONT font(int h, int weight);
    // The board's columns x0 to x1 as premultiplied sRGB RGBA; clear around them.
    void finish(int x0, int x1, std::vector<uint32_t>& px);

private:
    int m_w, m_h;
    HDC m_dc = nullptr;
    HBITMAP m_bmp = nullptr;
    HGDIOBJ m_oldBmp = nullptr, m_oldFont = nullptr;
    void* m_bits = nullptr;
};

// Render thread, with the layer's mutex held.
class HeadQuad {
public:
    HeadQuad(const char* name, int w, int h) : m_name(name), m_w(w), m_h(h) {}
    void setInstance(XrInstance instance, PFN_xrGetInstanceProcAddr gipa) {
        m_instance = instance;
        m_gipa = gipa;
    }
    bool create(XrSession session);  // true also when it is there already; a failure sticks until retry()
    void destroy();
    void retry() { m_failed = false; }
    void refused(XrResult res);  // the runtime won't take it: none in this session
    bool ready() const { return m_haveImage; }
    bool pending() const { return m_acquired >= 0; }  // upload() again: the image wasn't free yet
    bool upload(ID3D11DeviceContext* imm, std::vector<uint32_t>& px);  // true once the picture is in
    // Shows only the picture's top h rows. Taller than anchorH, it grows downward.
    void setShown(int h, int anchorH) { m_shownH = h, m_anchorH = anchorH; }
    // xDeg right and yDeg up from straight ahead, turned to face the head.
    const XrCompositionLayerBaseHeader* at(float xDeg, float yDeg, float widthM);

private:
    const char* m_name;
    const int m_w, m_h;
    int m_shownH = 0, m_anchorH = 0;  // 0 = all of it, centred
    XrInstance m_instance = XR_NULL_HANDLE;
    PFN_xrGetInstanceProcAddr m_gipa = nullptr;
    XrSession m_session = XR_NULL_HANDLE;
    XrSwapchain m_chain = XR_NULL_HANDLE;
    XrSpace m_space = XR_NULL_HANDLE;
    std::vector<ID3D11Texture2D*> m_images;  // owned by the runtime
    bool m_bgra = false, m_failed = false, m_haveImage = false;
    int m_acquired = -1;  // an image acquired but not ready to write yet
    XrCompositionLayerQuad m_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
};

}  // namespace bitxr
