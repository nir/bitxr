#pragma once
// A picture that floats in the headset, fixed to the head: an OpenXR quad layer
// with a swapchain of its own, for the stats panel and the message after a
// keyboard shortcut. Nothing is drawn into the app's images.

#include <d3d11.h>
#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

#include <openxr/openxr.h>

#include <cstdint>
#include <vector>

#include "vulkan_copy.h"

namespace bitxr {

// The app's graphics, as it gave them to xrCreateSession: Direct3D 11, Direct3D 12 or Vulkan.
struct QuadGpu {
    ID3D11DeviceContext* d3d11 = nullptr;
    ID3D12Device* d3d12 = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    const VulkanGpu* vulkan = nullptr;
    explicit operator bool() const { return d3d11 || (d3d12 && queue) || (vulkan && vulkan->device); }
    const char* name() const { return d3d11 ? "Direct3D 11" : d3d12 ? "Direct3D 12" : "Vulkan"; }
};

// Copies a picture into a Direct3D 12 texture, on the app's queue. Never waits for the GPU
// (but close() does, for half a second at most).
class D3d12Copy {
public:
    bool ready();  // a slot is free
    // dst is, and stays, in the render target state, as OpenXR has its swapchain images.
    bool write(const QuadGpu& gpu, ID3D12Resource* dst, DXGI_FORMAT format, const uint32_t* px, int w, int h);
    void close();

private:
    struct Slot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
        UINT64 size = 0, done = 0;  // done: the fence's value once the GPU is through with it
    };
    Slot m_slots[3];
    Microsoft::WRL::ComPtr<ID3D12Fence> m_fence;
    UINT64 m_last = 0;
};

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
    static constexpr float kDistance = 1.2f;  // metres from the head
    HeadQuad(const char* name, int w, int h) : m_name(name), m_w(w), m_h(h) {}
    void setInstance(XrInstance instance, PFN_xrGetInstanceProcAddr gipa) {
        m_instance = instance;
        m_gipa = gipa;
    }
    bool create(XrSession session, const QuadGpu& gpu);  // true also when it is there already; a failure sticks until retry()
    void destroy();
    void retry() { m_failed = false; }
    void refused(XrResult res);  // the runtime won't take it: none in this session
    bool ready() const { return m_haveImage; }
    bool pending() const { return m_acquired >= 0; }  // upload() again: the image wasn't free yet
    bool upload(const QuadGpu& gpu, std::vector<uint32_t>& px);  // true once the picture is in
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
    // Owned by the runtime; one of the three has them.
    std::vector<ID3D11Texture2D*> m_images;
    std::vector<ID3D12Resource*> m_images12;
    std::vector<VkImage> m_imagesVk;
    D3d12Copy m_copy12;
    VulkanCopy m_copyVk;
    DXGI_FORMAT m_format = DXGI_FORMAT_UNKNOWN;
    bool m_bgra = false, m_failed = false, m_haveImage = false, m_waited = false;
    int m_acquired = -1;  // an image acquired but not ready to write yet
    XrCompositionLayerQuad m_quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
};

}  // namespace bitxr
