#define XR_USE_GRAPHICS_API_D3D12  // and D3D11, in CMakeLists.txt
#define XR_USE_GRAPHICS_API_VULKAN
#include "head_quad.h"

#include <dxgiformat.h>

#include <algorithm>
#include <cmath>

#include <openxr/openxr_platform.h>

#include "log.h"

namespace bitxr {
namespace {

constexpr float kDistance = 1.2f;  // metres

}  // namespace

// ------------------------------------------------------------ the board

Board::Board(int w, int h) : m_w(w), m_h(h) {
    m_dc = CreateCompatibleDC(nullptr);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    m_bmp = m_dc ? CreateDIBSection(m_dc, &bi, DIB_RGB_COLORS, &m_bits, nullptr, 0) : nullptr;
    if (!m_bmp) {
        if (m_dc) DeleteDC(m_dc);
        m_dc = nullptr;
        return;
    }
    m_oldBmp = SelectObject(m_dc, m_bmp);
    m_oldFont = GetCurrentObject(m_dc, OBJ_FONT);
    const RECT all = {0, 0, w, h};
    HBRUSH back = CreateSolidBrush(kBack);
    FillRect(m_dc, &all, back);
    DeleteObject(back);
    SetBkMode(m_dc, TRANSPARENT);
}

Board::~Board() {
    if (!m_dc) return;
    SelectObject(m_dc, m_oldFont);
    SelectObject(m_dc, m_oldBmp);
    DeleteObject(m_bmp);
    DeleteDC(m_dc);
}

HFONT Board::font(int h, int weight) {
    return CreateFontW(-h, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
}

void Board::finish(int x0, int x1, std::vector<uint32_t>& px) {
    constexpr float kAlpha = 0.80f;
    px.assign((size_t)m_w * m_h, 0);
    if (!m_dc) return;
    GdiFlush();

    // GDI leaves no alpha. The board is see-through and the text isn't: how far
    // a pixel is from the board's colour decides. Premultiplied in linear light,
    // since the swapchain is sRGB.
    float lin[256];
    for (int i = 0; i < 256; i++) lin[i] = std::pow(float(i) / 255.0f, 2.2f);
    auto srgb = [](float v) { return (uint32_t)std::lround(255.0f * std::pow(std::clamp(v, 0.0f, 1.0f), 1 / 2.2f)); };
    const int br = kBack & 255, bg = (kBack >> 8) & 255, bb = (kBack >> 16) & 255;
    const uint32_t backPx = uint32_t(br << 16 | bg << 8 | bb);
    auto pack = [&](uint32_t c, float a) {
        return srgb(lin[(c >> 16) & 255] * a) | (srgb(lin[(c >> 8) & 255] * a) << 8) | (srgb(lin[c & 255] * a) << 16) |
               ((uint32_t)std::lround(a * 255) << 24);
    };
    const uint32_t boardPx = pack(backPx, kAlpha);
    const auto* src = (const uint32_t*)m_bits;
    for (int y = 0; y < m_h; y++)
        for (int x = std::max(x0, 0); x < std::min(x1, m_w); x++) {
            // Rounded corners.
            const int dx = std::max({x0 + 18 - x, x - (x1 - 19), 0}), dy = std::max({18 - y, y - (m_h - 19), 0});
            if (dx * dx + dy * dy > 18 * 18) continue;
            const uint32_t c = src[(size_t)y * m_w + x] & 0xffffffu;
            uint32_t& out = px[(size_t)y * m_w + x];
            if (c == backPx) {
                out = boardPx;
                continue;
            }
            const int diff = std::max({int((c >> 16) & 255) - br, int((c >> 8) & 255) - bg, int(c & 255) - bb, 0});
            out = pack(c, kAlpha + (1 - kAlpha) * std::min(1.0f, float(diff) / 120.0f));
        }
}

// ------------------------------------------------------------ Direct3D 12

bool D3d12Copy::ready() {
    if (!m_fence) return true;
    for (const Slot& s : m_slots)
        if (m_fence->GetCompletedValue() >= s.done) return true;
    return false;
}

bool D3d12Copy::write(const QuadGpu& gpu, ID3D12Resource* dst, DXGI_FORMAT format, const uint32_t* px, int w, int h) {
    if (!m_fence && FAILED(gpu.d3d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)))) return false;
    Slot* s = nullptr;
    for (Slot& each : m_slots)
        if (!s && m_fence->GetCompletedValue() >= each.done) s = &each;
    if (!s) return false;
    const UINT pitch = (w * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    const UINT64 size = UINT64(pitch) * h;
    if (!s->allocator) {
        const D3D12_COMMAND_LIST_TYPE type = gpu.queue->GetDesc().Type;
        if (FAILED(gpu.d3d12->CreateCommandAllocator(type, IID_PPV_ARGS(&s->allocator)))) return false;
        if (FAILED(gpu.d3d12->CreateCommandList(0, type, s->allocator.Get(), nullptr, IID_PPV_ARGS(&s->list)))) {
            s->allocator.Reset();
            return false;
        }
        s->list->Close();
    }
    if (s->size < size) {
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = size;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        s->size = 0;
        if (FAILED(gpu.d3d12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                      nullptr, IID_PPV_ARGS(s->buffer.ReleaseAndGetAddressOf()))))
            return false;
        s->size = size;
    }
    uint8_t* to = nullptr;
    const D3D12_RANGE none{};
    if (FAILED(s->buffer->Map(0, &none, reinterpret_cast<void**>(&to)))) return false;
    for (int y = 0; y < h; y++) memcpy(to + size_t(pitch) * y, px + size_t(w) * y, size_t(w) * 4);
    s->buffer->Unmap(0, nullptr);

    if (FAILED(s->allocator->Reset()) || FAILED(s->list->Reset(s->allocator.Get(), nullptr))) return false;
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {dst, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST};
    s->list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION from{}, into{};
    from.pResource = s->buffer.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint.Footprint = {format, UINT(w), UINT(h), 1, pitch};
    into.pResource = dst;
    into.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s->list->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    s->list->ResourceBarrier(1, &b);
    if (FAILED(s->list->Close())) return false;
    ID3D12CommandList* lists[] = {s->list.Get()};
    gpu.queue->ExecuteCommandLists(1, lists);
    s->done = ++m_last;
    return SUCCEEDED(gpu.queue->Signal(m_fence.Get(), m_last));
}

void D3d12Copy::close() {
    if (m_fence && m_fence->GetCompletedValue() < m_last) {
        if (HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
            if (SUCCEEDED(m_fence->SetEventOnCompletion(m_last, e))) WaitForSingleObject(e, 500);
            CloseHandle(e);
        }
    }
    for (Slot& s : m_slots) s = {};
    m_fence.Reset();
    m_last = 0;
}

// ------------------------------------------------------------ the quad

#define QUAD_XR(fn)         \
    PFN_xr##fn fn = nullptr; \
    if (m_gipa) m_gipa(m_instance, "xr" #fn, reinterpret_cast<PFN_xrVoidFunction*>(&fn))

bool HeadQuad::create(XrSession session, const QuadGpu& gpu) {
    if (m_failed || !gpu) return false;
    if (m_chain != XR_NULL_HANDLE && m_session == session) return true;
    destroy();
    m_failed = true;  // until everything below worked
    QUAD_XR(EnumerateSwapchainFormats);
    QUAD_XR(CreateSwapchain);
    QUAD_XR(EnumerateSwapchainImages);
    QUAD_XR(CreateReferenceSpace);
    if (!EnumerateSwapchainFormats || !CreateSwapchain || !EnumerateSwapchainImages || !CreateReferenceSpace) {
        logf("%s: the runtime is missing a call it needs; not shown", m_name);
        return false;
    }
    uint32_t n = 0;
    EnumerateSwapchainFormats(session, 0, &n, nullptr);
    std::vector<int64_t> formats(n);
    if (n) EnumerateSwapchainFormats(session, n, &n, formats.data());
    int64_t format = 0;
    const int64_t rgba = gpu.vulkan ? (int64_t)VK_FORMAT_R8G8B8A8_SRGB : (int64_t)DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    const int64_t bgra = gpu.vulkan ? (int64_t)VK_FORMAT_B8G8R8A8_SRGB : (int64_t)DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    for (int64_t want : {rgba, bgra})
        if (!format && std::find(formats.begin(), formats.end(), want) != formats.end()) format = want;
    if (!format) {
        logf("%s: no 8-bit sRGB swapchain format; not shown", m_name);
        return false;
    }
    m_bgra = format == bgra;
    m_format = (DXGI_FORMAT)format;  // not for Vulkan

    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT |
                    XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = format;
    ci.sampleCount = ci.faceCount = ci.arraySize = ci.mipCount = 1;
    ci.width = m_w;
    ci.height = m_h;
    XrResult res = CreateSwapchain(session, &ci, &m_chain);
    if (XR_FAILED(res)) {
        logf("%s: xrCreateSwapchain failed (%d); not shown", m_name, res);
        m_chain = XR_NULL_HANDLE;
        return false;
    }
    m_session = session;
    XrReferenceSpaceCreateInfo si{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    si.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    si.poseInReferenceSpace.orientation.w = 1;
    res = CreateReferenceSpace(session, &si, &m_space);
    if (XR_FAILED(res)) {
        logf("%s: xrCreateReferenceSpace failed (%d); not shown", m_name, res);
        m_space = XR_NULL_HANDLE;
        destroy();
        return false;
    }
    n = 0;
    EnumerateSwapchainImages(m_chain, 0, &n, nullptr);
    if (gpu.d3d11) {
        std::vector<XrSwapchainImageD3D11KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        if (n) EnumerateSwapchainImages(m_chain, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
        for (auto& i : imgs) m_images.push_back(i.texture);
    } else if (gpu.vulkan) {
        std::vector<XrSwapchainImageVulkanKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
        if (n) EnumerateSwapchainImages(m_chain, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
        for (auto& i : imgs) m_imagesVk.push_back(i.image);
    } else {
        std::vector<XrSwapchainImageD3D12KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        if (n) EnumerateSwapchainImages(m_chain, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data()));
        for (auto& i : imgs) m_images12.push_back(i.texture);
    }
    if (m_images.empty() && m_images12.empty() && m_imagesVk.empty()) {
        logf("%s: its swapchain has no images; not shown", m_name);
        destroy();
        return false;
    }
    m_failed = false;
    logf("%s: %dx%d, %u images, format %lld, %s", m_name, m_w, m_h, n, (long long)format, gpu.name());
    return true;
}

void HeadQuad::destroy() {
    m_copy12.close();  // before its images go
    m_copyVk.close();
    if (m_chain != XR_NULL_HANDLE) {
        QUAD_XR(DestroySwapchain);
        if (DestroySwapchain) DestroySwapchain(m_chain);
    }
    if (m_space != XR_NULL_HANDLE) {
        QUAD_XR(DestroySpace);
        if (DestroySpace) DestroySpace(m_space);
    }
    m_chain = XR_NULL_HANDLE;
    m_space = XR_NULL_HANDLE;
    m_session = XR_NULL_HANDLE;
    m_images.clear();
    m_images12.clear();
    m_imagesVk.clear();
    m_acquired = -1;
    m_waited = m_haveImage = false;
}

bool HeadQuad::upload(const QuadGpu& gpu, std::vector<uint32_t>& px) {
    if (px.size() != (size_t)m_w * m_h) return false;
    QUAD_XR(AcquireSwapchainImage);
    QUAD_XR(WaitSwapchainImage);
    QUAD_XR(ReleaseSwapchainImage);
    if (!AcquireSwapchainImage || !WaitSwapchainImage || !ReleaseSwapchainImage) return false;
    if (m_acquired < 0) {
        uint32_t i = 0;
        if (XR_SUCCEEDED(AcquireSwapchainImage(m_chain, nullptr, &i)) && i < m_images.size() + m_images12.size() + m_imagesVk.size()) m_acquired = (int)i;
    }
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};  // timeout 0: never holds up the frame
    if (m_acquired < 0 || !(gpu.vulkan ? m_copyVk.ready(*gpu.vulkan) : m_copy12.ready()) || (!m_waited && WaitSwapchainImage(m_chain, &wi) != XR_SUCCESS)) return false;
    m_waited = true;
    if (m_bgra)
        for (auto& p : px) p = (p & 0xff00ff00u) | ((p & 0xffu) << 16) | ((p >> 16) & 0xffu);
    bool ok = true;
    if (gpu.d3d11) gpu.d3d11->UpdateSubresource(m_images[m_acquired], 0, nullptr, px.data(), m_w * 4, 0);
    else if (gpu.vulkan) ok = m_copyVk.write(*gpu.vulkan, m_imagesVk[m_acquired], px.data(), m_w, m_h);
    else ok = m_copy12.write(gpu, m_images12[m_acquired], m_format, px.data(), m_w, m_h);
    if (!ok) logf("%s: couldn't copy its picture to the headset's image", m_name);
    ok = XR_SUCCEEDED(ReleaseSwapchainImage(m_chain, nullptr)) && ok;
    m_waited = false;
    m_haveImage |= ok;
    m_acquired = -1;
    return ok;
}

const XrCompositionLayerBaseHeader* HeadQuad::at(float xDeg, float yDeg, float widthM) {
    if (!m_haveImage) return nullptr;
    // On a sphere around the head, turned to face it.
    const float rad = 3.14159265f / 180.0f;
    const int h = m_shownH ? m_shownH : m_h;
    // A taller picture grows downward: yDeg is the middle of one m_anchorH tall.
    const float down = m_anchorH ? widthM * float(h - m_anchorH) / float(2 * m_w) / kDistance : 0.0f;
    const float yaw = -xDeg * rad, pitch = yDeg * rad - down;
    const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    m_quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    m_quad.space = m_space;
    m_quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    m_quad.subImage.swapchain = m_chain;
    m_quad.subImage.imageRect = {{0, 0}, {m_w, h}};
    m_quad.subImage.imageArrayIndex = 0;
    m_quad.pose.orientation = {cy * sp, sy * cp, -sy * sp, cy * cp};
    m_quad.pose.position = {-std::sin(yaw) * std::cos(pitch) * kDistance, std::sin(pitch) * kDistance,
                            -std::cos(yaw) * std::cos(pitch) * kDistance};
    m_quad.size = {widthM, widthM * float(h) / float(m_w)};
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&m_quad);
}

void HeadQuad::refused(XrResult res) {
    logf("%s: the runtime refused a frame with it (%d); not shown in this session", m_name, res);
    destroy();
    m_failed = true;
}

}  // namespace bitxr
