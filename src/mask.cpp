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

void fillRadial(const Config& cfg, const MaskGeometry& g, std::vector<uint8_t>& px, int tw, int th, int w, int h,
                int kind) {
    const bool doubleWide = kind == kMaskPair;
    const int T = kTile;
    int eyeW = doubleWide ? w / 2 : w;
    // Eye centres from the FOV plus the user's offsets: vrs_center_x moves both
    // towards the nose (mirrored per eye), vrs_center_y moves both up.
    float ecx[2], ecy[2];
    for (int e = 0; e < 2; e++) {
        ecx[e] = g.cx[e] + (e == 0 ? 1.0f : -1.0f) * cfg.vrsCenterX;
        ecy[e] = g.cy[e] - cfg.vrsCenterY;
    }

    for (int ty = 0; ty < th; ty++)
        for (int tx = 0; tx < tw; tx++) {
            float x = (tx + 0.5f) * T, y = (ty + 0.5f) * T;
            float cx, cy;
            int eye = doubleWide ? (x >= eyeW ? 1 : 0) : kind;
            if (doubleWide) x -= eye * eyeW;
            cx = ecx[eye] * eyeW;
            cy = ecy[eye] * h;
            float dx = (x - cx) / (0.5f * eyeW), dy = (y - cy) / (0.5f * h);
            float r = std::sqrt(dx * dx + dy * dy);
            uint8_t rate = k1x1;
            if (r >= cfg.vrsOuter)
                rate = ringRate(cfg.vrsFar, dx, dy, true);
            else if (r >= cfg.vrsInner)
                rate = ringRate(cfg.vrsMid, dx, dy, false);
            px[(size_t)ty * tw + tx] = rate;
        }
}

// vrs_mask=binocular. Everything is in viewing-direction space (tangents of the
// angle from straight ahead, from the FOV VD reports), so the rings are the same
// directions for both eyes, not the same image positions. Each eye's 1x1 and mid
// regions are then stretched towards the nose by the parallax of an object at
// vrs_near: such an object appears (ipd/2)/near further towards the nose in each
// eye than from the point between the eyes, so anything at least that far away
// gets the same rate in both eyes. Only 1x1, 2x1/1x2 and 2x2 are used.
void fillBinocular(const Config& cfg, const MaskGeometry& g, std::vector<uint8_t>& px, int tw, int th, int w, int h,
                   int kind) {
    const bool doubleWide = kind == kMaskPair;
    const int T = kTile;
    int eyeW = doubleWide ? w / 2 : w;
    // Ring units: the average half-FOV in tangents, the same for both eyes.
    float hx = 0.25f * ((g.tan[0][1] - g.tan[0][0]) + (g.tan[1][1] - g.tan[1][0]));
    float hy = 0.25f * ((g.tan[0][2] - g.tan[0][3]) + (g.tan[1][2] - g.tan[1][3]));
    if (hx <= 0.0f || hy <= 0.0f) return;
    float cyT = cfg.vrsCenterY * 2.0f * hy;  // vrs_center_y: up, as a fraction of the image height
    float margin = 0.5f * g.ipd / cfg.vrsNear;
    auto cap = [](uint8_t r) -> uint8_t {
        switch (r) {
            case k4x2: return k2x1;
            case k2x4: return k1x2;
            case k4x4: return k2x2;
            default: return r;
        }
    };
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
                rate = cap(ringRate(cfg.vrsFar, dx, dy, false));
            else if (r >= cfg.vrsInner)
                rate = cap(ringRate(cfg.vrsMid, dx, dy, false));
            px[(size_t)ty * tw + tx] = rate;
        }
}

}  // namespace

void buildMask(const Config& cfg, const MaskGeometry& geo, std::vector<uint8_t>& px, int tw, int th, int w, int h,
               int kind) {
    px.assign((size_t)tw * th, k1x1);
    if (cfg.vrsMask == VrsMask::kBinocular && geo.haveTan)
        fillBinocular(cfg, geo, px, tw, th, w, h, kind);
    else
        fillRadial(cfg, geo, px, tw, th, w, h, kind);
}

}  // namespace oxring
