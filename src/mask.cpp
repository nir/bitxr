#include "mask.h"

#include <algorithm>
#include <cmath>

namespace bitxr {
namespace {

// Picks the rate for one ring. 'mode' is a VrsRing value; dx, dy are the
// tile's offset from the eye centre in half-image units.
uint8_t ringRate(VrsRing mode, float dx, float dy, bool coarse) {
    switch (mode) {
        case VrsRing::k1x1: return k1x1;
        case VrsRing::k1x2: return k1x2;
        case VrsRing::k2x1: return k2x1;
        case VrsRing::k2x2: return k2x2;
        case VrsRing::k4x4: return k4x4;
        case VrsRing::k4x2: return k4x2;
        case VrsRing::k2x4: return k2x4;
        case VrsRing::kRadial:
        default: {
            // Coarsen along the radial direction only: horizontally at the left/right
            // edges, vertically at the top/bottom, both on the diagonals.
            float ax = std::abs(dx), ay = std::abs(dy);
            if (ax >= 2.0f * ay) return coarse ? k4x2 : k2x1;
            if (ay >= 2.0f * ax) return coarse ? k2x4 : k1x2;
            return coarse ? k4x4 : k2x2;
        }
    }
}

// The mask. Everything is in viewing-direction space (tangents of the
// angle from straight ahead, from the FOV VD reports), so the rings are the same
// directions for both eyes, not the same image positions. Each eye's 1x1 and mid
// regions are then stretched towards the nose by the parallax of an object at
// vrs_near: such an object appears (ipd/2)/near further towards the nose in each
// eye than from the point between the eyes, so anything at least that far away
// gets the same rate in both eyes. Any rate works in either ring; radial gives
// 2x1/1x2/2x2 in the middle ring and 4x2/2x4/4x4 in the far ring.
void fillBinocular(const Config& cfg, const MaskGeometry& g, std::vector<uint8_t>& px, int tw, int th, int w, int h,
                   int kind) {
    const bool doubleWide = kind == kMaskPair;
    const int T = kTile;
    int eyeW = doubleWide ? w / 2 : w;
    // Rings are angles (degrees) from the ring centre, a direction center_x degrees
    // right of and center_y degrees up from straight ahead, the same in both eyes. They don't depend on the runtime's FOV or resolution,
    // so cropping the view (e.g. VD's FOV tangents) leaves them where they are.
    constexpr float kDeg = 3.14159265f / 180.0f;
    const float cxT = std::tan(cfg.vrsCenterX * kDeg), cyT = std::tan(cfg.vrsCenterY * kDeg);
    const float cosInner = std::cos(cfg.vrsInner * kDeg), cosOuter = std::cos(cfg.vrsOuter * kDeg);
    const float cosEdge = std::cos(cfg.vrsEdge * kDeg);
    const float cn = 1.0f / std::sqrt(1.0f + cxT * cxT + cyT * cyT);  // normalises the centre direction (cxT, cyT, 1)
    float margin = 0.5f * g.ipd / cfg.vrsNear;
    for (int ty = 0; ty < th; ty++)
        for (int tx = 0; tx < tw; tx++) {
            float x = (tx + 0.5f) * T, y = (ty + 0.5f) * T;
            int eye = doubleWide ? (x >= eyeW ? 1 : 0) : kind;
            if (doubleWide) x -= eye * eyeW;
            const float* t = g.tan[eye];
            float dirX = t[0] + (x / eyeW) * (t[1] - t[0]);
            float dirY = t[2] - (y / h) * (t[2] - t[3]);
            float s = eye == 0 ? 1.0f : -1.0f;  // +: towards the nose
            float a = s * (dirX - cxT);
            a -= std::clamp(a, 0.0f, margin);
            float dx = s * a, dy = dirY - cyT;  // for radial: the direction away from the centre
            // Cosine of the angle between this (nose-shifted) direction and the centre.
            float vx = cxT + dx;
            float c = (vx * cxT + dirY * cyT + 1.0f) * cn / std::sqrt(vx * vx + dirY * dirY + 1.0f);
            uint8_t rate = ringRate(cfg.vrsInnerRate, dx, dy, false);
            if (c <= cosEdge && cfg.vrsEdge < 90.0f)
                rate = ringRate(cfg.vrsEdgeRate, dx, dy, true);
            else if (c <= cosOuter)
                rate = ringRate(cfg.vrsFar, dx, dy, true);
            else if (c <= cosInner)
                rate = ringRate(cfg.vrsMid, dx, dy, false);
            px[(size_t)ty * tw + tx] = rate;
        }
}

}  // namespace

void buildMask(const Config& cfg, const MaskGeometry& geo, std::vector<uint8_t>& px, int tw, int th, int w, int h,
               int kind) {
    px.assign((size_t)tw * th, k1x1);
    fillBinocular(cfg, geo, px, tw, th, w, h, kind);
}

}  // namespace bitxr
