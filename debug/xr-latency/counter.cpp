#include "counter.h"

#include <algorithm>
#include <cmath>

#include "log.h"

namespace bitxr {
namespace {

constexpr int kAcross = 10, kDown = 7;  // cells
constexpr float kCellRad = 0.0105f;     // 0.6 degrees

// 3 x 5 dots for each digit, the top row in the highest bits.
constexpr uint16_t kDigit[10] = {075557, 026227, 071747, 071717, 055711, 074717, 074757, 071111, 075757, 075717};

bool dark(float x, float y, uint32_t n) {
    if (x < 0.5f || y < 0.5f || x >= kAcross - 0.5f || y >= kDown - 0.5f) return true;
    if (y >= 1 && y < 2.5f) {
        constexpr float dot = 0.3f;
        const int col = int(std::floor((x - 1.5f) / dot)), row = int((y - 1) / dot);
        if (col < 0 || col >= 24 || col % 4 == 3) return false;
        uint32_t v = n;
        for (int k = col / 4; k < 5; k++) v /= 10;
        return kDigit[v % 10] >> ((4 - std::min(row, 4)) * 3 + 2 - col % 4) & 1;
    }
    if (y >= 3 && y < 6 && x >= 1 && x < 9) {
        n &= 0xfffff;
        const uint32_t check = ((n + (n >> 4) + (n >> 8) + (n >> 12) + (n >> 16)) & 15) ^ 10;
        return (n << 4 | check) >> (23 - ((int(y) - 3) * 8 + int(x) - 1)) & 1;
    }
    return false;
}

// Black in a 4-byte format; 0 = a format this doesn't draw in. White is all ones in each of them.
uint32_t blackOf(int64_t format) {
    switch (format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return 0xff000000;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return 0xc0000000;
    }
    return 0;
}

}  // namespace

bool Counter::set(bool on, int downDeg) {
    std::lock_guard lock(m_mutex);
    const bool changed = on != m_on || (on && downDeg != m_down);
    m_on = on, m_down = downDeg;
    return changed;
}

void Counter::created(XrSwapchain chain, const XrSwapchainCreateInfo& info, PFN_xrEnumerateSwapchainImages images) {
    uint32_t n = 0;
    if (XR_FAILED(images(chain, 0, &n, nullptr)) || !n) return;
    std::vector<XrSwapchainImageD3D11KHR> got(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (XR_FAILED(images(chain, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(got.data())))) return;
    std::lock_guard lock(m_mutex);
    Chain& c = m_chains[chain];
    c = {};
    c.info = info;
    c.info.next = nullptr;
    for (const auto& i : got) c.images.push_back(i.texture);
    c.number.resize(n);
}
void Counter::destroyed(XrSwapchain chain) {
    std::lock_guard lock(m_mutex);
    m_chains.erase(chain);
}
void Counter::clear() {
    std::lock_guard lock(m_mutex);
    m_chains.clear();
}
void Counter::acquired(XrSwapchain chain, uint32_t index) {
    std::lock_guard lock(m_mutex);
    if (auto it = m_chains.find(chain); it != m_chains.end()) it->second.open.push_back(index);
}

void Counter::releasing(XrSwapchain chain, ID3D11DeviceContext* context) {
    std::lock_guard lock(m_mutex);
    auto it = m_chains.find(chain);
    if (it == m_chains.end() || it->second.open.empty()) return;
    Chain& c = it->second;
    const uint32_t index = c.open.front();
    c.open.pop_front();
    if (index >= c.images.size()) return;
    c.last = int(index);
    c.number[index] = 0;
    if (m_on && context && !c.views.empty()) draw(c, index, context);
}

const std::vector<uint32_t>& Counter::box(uint32_t n, int cell, uint32_t black) {
    if (n == m_pxNumber && cell == m_pxCell && black == m_pxBlack) return m_px;
    m_pxNumber = n, m_pxCell = cell, m_pxBlack = black;
    const int w = kAcross * cell, h = kDown * cell;
    m_px.resize(size_t(w) * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) m_px[size_t(y) * w + x] = dark((x + 0.5f) / cell, (y + 0.5f) / cell, n) ? black : ~0u;
    return m_px;
}

void Counter::draw(Chain& c, uint32_t index, ID3D11DeviceContext* context) {
    const uint32_t black = blackOf(c.info.format);
    if (!black || c.info.sampleCount > 1) {
        if (!m_said) logf("counter: can't draw in format %lld with %u samples", (long long)c.info.format, c.info.sampleCount);
        m_said = true;
        return;
    }
    for (const View& v : c.views) {
        const float l = std::tan(v.fov.angleLeft), r = std::tan(v.fov.angleRight);
        const float u = std::tan(v.fov.angleUp), d = std::tan(v.fov.angleDown);
        const int vw = v.rect.extent.width, vh = v.rect.extent.height;
        if (!(r > l) || !(u > d)) return;  // mirrored pictures aren't for this
        const float down = float(m_down) / 57.2958f;
        const int cell = int(vw / (r - l) * kCellRad / std::cos(down) + 0.5f);
        const int w = kAcross * cell, h = kDown * cell;
        if (cell < 4 || w > vw || h > vh) return;
        const int x = v.rect.offset.x + std::clamp(int(-l / (r - l) * vw) - w / 2, 0, vw - w);
        const int y = v.rect.offset.y + std::clamp(int((u + std::tan(down)) / (u - d) * vh) - h / 2, 0, vh - h);
        if (x < 0 || y < 0 || x + w > int(c.info.width) || y + h > int(c.info.height) || v.slice >= c.info.arraySize) return;
        const auto& px = box(m_next, cell, black);
        const D3D11_BOX at{UINT(x), UINT(y), 0, UINT(x + w), UINT(y + h), 1};
        context->UpdateSubresource(c.images[index], D3D11CalcSubresource(0, v.slice, std::max(1u, c.info.mipCount)), &at, px.data(),
                                   UINT(w) * 4, 0);
    }
    c.number[index] = m_next;
}

uint32_t Counter::handedIn(const XrFrameEndInfo* info) {
    std::lock_guard lock(m_mutex);
    if (!m_on) return 0;
    for (auto& [h, c] : m_chains) c.views.clear();
    uint32_t n = 0;
    bool same = true, any = false;
    for (uint32_t k = 0; info && k < info->layerCount && !any; k++) {
        if (!info->layers[k] || info->layers[k]->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        const auto& p = *reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[k]);
        for (uint32_t e = 0; p.views && e < std::min(p.viewCount, 2u); e++) {
            auto it = m_chains.find(p.views[e].subImage.swapchain);
            if (it == m_chains.end()) continue;
            Chain& c = it->second;
            c.views.push_back({p.views[e].subImage.imageRect, p.views[e].fov, p.views[e].subImage.imageArrayIndex});
            const uint32_t has = c.last >= 0 ? c.number[c.last] : 0;
            same = same && (!any || has == n);
            n = has, any = true;
        }
    }
    m_next++;
    return same ? n : 0;
}

}  // namespace bitxr
