#include "eye_mask.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace bitxr {
MaskRings ringsOf(const Config& cfg) {
    constexpr float kDeg = 3.14159265f / 180.0f;
    MaskRings r;
    r.center[0] = std::tan(cfg.vrsCenterX * kDeg);
    r.center[1] = std::tan(cfg.vrsCenterY * kDeg);
    r.inner = cfg.vrsInner;
    r.outer = cfg.vrsOuter;
    r.edge = cfg.vrsEdge;
    r.nearM = cfg.vrsNear;
    r.innerRate = cfg.vrsInnerRate;
    r.midRate = cfg.vrsMid;
    r.farRate = cfg.vrsFar;
    r.edgeRate = cfg.vrsEdgeRate;
    return r;
}

// The rings of fillBinocular (mask.cpp) around center[eye]. "c <= k" (c the
// cosine of the angle to the centre) is tested as c|c| <= k|k|, the same order:
// num|num| cn^2 <= k|k| den, with den > 0. Only the tiles at the ends of each
// ring's run in a row are tested (see below), the rest are filled in runs.
void buildGazeMask(const MaskRings& rings, const float tan[2][4], float ipd, const float center[2][2], uint8_t* px,
                   int tw, int th, int w, int h, int kind, GazeMaskScratch& scratch) {
    const bool doubleWide = kind == kMaskPair;
    const int T = kTile;
    const int eyeW = doubleWide ? w / 2 : w;
    constexpr float kDeg = 3.14159265f / 180.0f;
    auto sq = [](float k) { return k * std::abs(k); };
    const float kInner = sq(std::cos(rings.inner * kDeg)), kOuter = sq(std::cos(rings.outer * kDeg));
    // Past 90 degrees there is no edge ring: q >= -den always, so no tile is past -2.
    const float kEdge = rings.edge < 90.0f ? sq(std::cos(rings.edge * kDeg)) : -2.0f;
    const float margin = 0.5f * ipd / rings.nearM;
    if ((int)scratch.sx.size() < tw) {
        scratch.sx.resize((size_t)tw);
        scratch.dx.resize((size_t)tw);
    }
    float* colSx = scratch.sx.data();
    float* colDx = scratch.dx.data();
    // Rings by index (0 inner .. 3 edge): the thresholds are nested, so the
    // index is the number of them a tile is past.
    const VrsRing modes[4] = {rings.innerRate, rings.midRate, rings.farRate, rings.edgeRate};
    const bool coarse[4] = {false, false, true, true};
    bool anyRadial = false;
    uint8_t fixedRate[4];
    for (int r = 0; r < 4; r++) {
        anyRadial = anyRadial || modes[r] == VrsRing::kRadial;
        fixedRate[r] = ringRate(modes[r], 0, 0, coarse[r]);  // not used for radial ones
    }
    for (int part = 0; part < (doubleWide ? 2 : 1); part++) {
        const int eye = doubleWide ? part : kind;
        // Tile columns of this eye: a tile belongs to the eye its centre is in.
        int tx0 = 0, tx1 = tw;
        if (doubleWide) {
            int split = 0;
            while (split < tw && (split + 0.5f) * T < eyeW) split++;
            tx0 = part ? split : 0;
            tx1 = part ? tw : split;
        }
        const float* t = tan[eye];
        const float gx = center[eye][0], gy = center[eye][1];
        const float cn2 = 1.0f / (1.0f + gx * gx + gy * gy);
        const float s = eye == 0 ? 1.0f : -1.0f;  // +: towards the nose
        for (int tx = tx0; tx < tx1; tx++) {
            const float x = (tx + 0.5f) * T - (doubleWide ? eye * eyeW : 0);
            const float dirX = t[0] + (x / eyeW) * (t[1] - t[0]);
            float a = s * (dirX - gx);
            a -= std::clamp(a, 0.0f, margin);
            colSx[tx] = gx + s * a;
            colDx[tx] = s * a;
        }
        // A tile is past ring r's edge when q <= k[r] den (see above).
        const float k[3] = {kInner, kOuter, kEdge};
        for (int ty = 0; ty < th; ty++) {
            const float y = (ty + 0.5f) * T;
            const float dirY = t[2] - (y / h) * (t[2] - t[3]);
            const float rowNum = dirY * gy + 1.0f, rowDen = dirY * dirY + 1.0f, dy = dirY - gy;
            uint8_t* row = px + (size_t)ty * tw;
            auto inside = [&](int tx, int r) {
                const float sx = colSx[tx];
                const float num = sx * gx + rowNum, den = sx * sx + rowDen;
                return num * std::abs(num) * cn2 > k[r] * den;
            };
            // Along a row the cosine to the centre rises up to sx = gx rowDen / rowNum and falls
            // after it, and sx never falls from one tile to the next: so the tiles inside a
            // ring's edge are one run, whose two ends are found by bisection, not tile by tile.
            // L[r]..R[r] is the run inside edge r; they nest. (A row facing away from the
            // centre, rowNum <= 0, only at extreme gazes, has no such peak: tile by tile.)
            int L[3], R[3];
            if (rowNum > 1e-4f) {
                const float peak = gx * rowDen / rowNum;
                const int mid = (int)(std::lower_bound(colSx + tx0, colSx + tx1, peak) - colSx);
                int lo = tx0, hi = tx1;
                for (int r = 2; r >= 0; r--) {
                    // Left of the peak: the first tile inside, in [lo, mid).
                    int a = lo, b = mid;
                    while (a < b) {
                        const int m = (a + b) / 2;
                        if (inside(m, r)) b = m;
                        else a = m + 1;
                    }
                    L[r] = lo = a;
                    // From the peak on: the first tile past the edge again, in [mid, hi).
                    a = mid, b = hi;
                    while (a < b) {
                        const int m = (a + b) / 2;
                        if (inside(m, r)) a = m + 1;
                        else b = m;
                    }
                    R[r] = hi = a;
                }
            } else {
                for (int tx = tx0; tx < tx1; tx++) {
                    const int r = !inside(tx, 0) + !inside(tx, 1) + !inside(tx, 2);
                    row[tx] = modes[r] == VrsRing::kRadial ? ringRate(modes[r], colDx[tx], dy, coarse[r]) : fixedRate[r];
                }
                continue;
            }
            // Where radial's rate changes along the row (ringRate): it is horizontal up to at[0]
            // and from at[3] on, vertical from at[1] to at[2], and diagonal in between.
            int at[4] = {};
            if (anyRadial) {
                const float *dx0 = colDx + tx0, *dx1 = colDx + tx1, ay = std::abs(dy);
                at[0] = (int)(std::upper_bound(dx0, dx1, -2.0f * ay) - colDx);
                at[1] = std::max(at[0], (int)(std::lower_bound(dx0, dx1, -0.5f * ay) - colDx));
                at[2] = std::max(at[1], (int)(std::upper_bound(dx0, dx1, 0.5f * ay) - colDx));
                at[3] = std::max(at[2], (int)(std::lower_bound(dx0, dx1, 2.0f * ay) - colDx));
            }
            // Seven stretches: edge, far, mid, inner, mid, far, edge.
            const int cut[8] = {tx0, L[2], L[1], L[0], R[0], R[1], R[2], tx1};
            const int ringOf[7] = {3, 2, 1, 0, 1, 2, 3};
            for (int i = 0; i < 7; i++) {
                const int from = cut[i], to = cut[i + 1], r = ringOf[i];
                if (from >= to) continue;
                if (modes[r] != VrsRing::kRadial) {
                    memset(row + from, fixedRate[r], (size_t)(to - from));
                    continue;
                }
                static constexpr float kDir[5][2] = {{1, 0}, {1, 1}, {0, 1}, {1, 1}, {1, 0}};
                for (int j = 0; j < 5; j++) {
                    const int a = std::max(from, j ? at[j - 1] : from), b = std::min(to, j < 4 ? at[j] : to);
                    if (a < b) memset(row + a, ringRate(modes[r], kDir[j][0], kDir[j][1], coarse[r]), (size_t)(b - a));
                }
            }
        }
    }
}

void drawMask(MaskRings rings, const GazeRings& gaze, const MaskGeometry& geo, std::vector<uint8_t>& px, int w, int h,
              int kind, GazeMaskScratch& scratch) {
    float center[2][2] = {{rings.center[0], rings.center[1]}, {rings.center[0], rings.center[1]}};
    if (gaze.on) {
        std::copy(&gaze.center[0][0], &gaze.center[0][0] + 4, &center[0][0]);
        if (gaze.inner >= 0) rings.inner = gaze.inner;
        if (gaze.outer >= 0) rings.outer = gaze.outer;
        if (gaze.edge >= 0) rings.edge = gaze.edge;
        rings.outer = std::max(rings.outer, rings.inner);
        rings.edge = std::max(rings.edge, rings.outer);
    }
    const int tw = (w + kTile - 1) / kTile, th = (h + kTile - 1) / kTile;
    px.resize((size_t)tw * th);
    buildGazeMask(rings, geo.tan, geo.ipd, center, px.data(), tw, th, w, h, kind, scratch);
}

}  // namespace bitxr
