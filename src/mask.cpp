#include "mask.h"

#include <algorithm>
#include <cmath>

namespace oxring {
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
    // Ring units: the half-FOV of a fixed reference view (Quest 3 through VD, about
    // 0.922 in tangents both ways), not the runtime's FOV. Cropping the view (e.g.
    // VD's FOV tangents) then leaves the rings at the same directions and sizes.
    constexpr float kRefHalfFov = 0.922f;
    const float hx = kRefHalfFov, hy = kRefHalfFov;
    float cyT = cfg.vrsCenterY * 2.0f * hy;  // center_y: up, as a fraction of the reference height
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
            float a = s * dirX;
            a -= std::clamp(a, 0.0f, margin);
            float dx = s * a / hx, dy = (dirY - cyT) / hy;
            float r = std::sqrt(dx * dx + dy * dy);
            uint8_t rate = k1x1;
            if (r >= cfg.vrsOuter)
                rate = ringRate(cfg.vrsFar, dx, dy, true);
            else if (r >= cfg.vrsInner)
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

}  // namespace oxring
