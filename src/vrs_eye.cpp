// Eye tracking's part of Vrs (vrs_eye.h). m_mutex is held in all of it but setGaze.
#include "vrs.h"

namespace bitxr {

void Vrs::setGaze(const GazeRings& gaze) {
    std::lock_guard lock(m_mutex);
    m_eye.gaze = gaze;
    m_eye.version++;
}

// fill() has drawn the fixed mask into px and is about to upload it.
void Vrs::eyeFilled(Mask& m, const Config& cfg, int w, int h, int kind, std::vector<uint8_t>& px) {
    m.eye.rings = ringsOf(cfg);
    m.eye.w = w, m.eye.h = h, m.eye.kind = kind;
    m.eye.version = m_eye.version;
    if (m_eye.gaze.on) drawMask(m.eye.rings, m_eye.gaze, maskGeometry(), px, w, h, kind, m_eye.scratch);
}

// At the end of prepare(): the masks in use, if the gaze has changed. One that
// comes back into use later shows its old rings for a frame.
void Vrs::eyeRefresh() {
    m_eye.frame++;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    for (auto& [key, m] : m_masks) {
        if (!m.tex || m.version != m_version || m.eye.version == m_eye.version) continue;
        if (m_eye.frame - m.eye.lastUsed > EyeVrs::kInUse) continue;
        drawMask(m.eye.rings, m_eye.gaze, maskGeometry(), m_eye.px, m.eye.w, m.eye.h, m.eye.kind, m_eye.scratch);
        if (!ctx) m_device->GetImmediateContext(&ctx);
        ctx->UpdateSubresource(m.tex.Get(), 0, nullptr, m_eye.px.data(), (m.eye.w + kTile - 1) / kTile, 0);
        m.eye.version = m_eye.version;
    }
}

}  // namespace bitxr
