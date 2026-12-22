#pragma once
// [fov]: the view DCS draws, four edges per eye, each in degrees from straight ahead
// (outwards positive: left, right, up, down). BitXR hands DCS these edges in place of
// the headset's own, on DCS's request at its start, and a picture size to match; the
// headset shows black beyond them. Set in the app's headset setup (src/ui/vrsetup.cpp).

#include <algorithm>
#include <cmath>

#include "config.h"

namespace bitxr::fov {

constexpr const char* kEdgeName[4] = {"left", "right", "up", "down"};

// How far past DCS's edges the picture handed to the headset reaches, degrees: the soft edges
// (2.5) and as much black again, because the headset damages the border of a picture that
// doesn't fill its view.
constexpr float kFrameDeg = 5.0f;

// The headset's own view (the runtime's, as BitXR last saw it), degrees: [eye][edge].
bool readHeadsetView(float deg[2][4]);
void writeHeadsetView(const float deg[2][4]);  // only if it changed

// The edge DCS gets: the setting, kept within the headset's own; 0 is the headset's.
inline float edge(const Config& c, const float headset[2][4], int eye, int e) {
    const float v = c.fovEdge[eye][e];
    return v > 0 && v < headset[eye][e] ? v : headset[eye][e];
}


// The view as the app's sliders give it, the same for both eyes, mirrored. h: from the left
// eye's outer edge to the right eye's. overlap: what both eyes see (the two inner edges). v: top
// to bottom. offH: both eyes' views moved right (+) or left. offV: moved up (+) or down from the
// headset's own centre, which need not be straight ahead.
struct Shape {
    float h, overlap, v, offH, offV;
};

// The largest sizes the headset allows.
inline Shape full(const float hs[2][4]) {
    return {hs[0][0] + hs[1][1], hs[0][1] + hs[1][0], std::min(hs[0][2], hs[1][2]) + std::min(hs[0][3], hs[1][3]), 0, 0};
}

// The headset's own centre, degrees above straight ahead (negative: below).
inline float centreV(const float hs[2][4]) { return (std::min(hs[0][2], hs[1][2]) - std::min(hs[0][3], hs[1][3])) / 2; }

// The edges a shape gives, each stopped at the headset's own on its side; 0: the headset's.
inline void edgesFrom(const Shape& s, const float hs[2][4], float out[2][4]) {
    const Shape m = full(hs);
    const float h = (s.h > 0 ? s.h : m.h) / 2, o = (s.overlap > 0 ? s.overlap : m.overlap) / 2;
    const float both = std::min(o, h);  // both eyes can't see more than the whole view is wide
    const float v = (s.v > 0 ? s.v : m.v) / 2, mid = centreV(hs) + s.offV;
    const float want[2][4] = {{h - s.offH, both + s.offH, v + mid, v - mid}, {both - s.offH, h + s.offH, v + mid, v - mid}};
    for (int e = 0; e < 2; e++)
        for (int k = 0; k < 4; k++) out[e][k] = want[e][k] >= hs[e][k] - 0.01f ? 0.0f : std::max(want[e][k], 1.0f);
}

// The sliders' values: the stored ones while they still give the stored edges, else (an ini from
// before them, or edited by hand) read off the edges. Sizes come back filled in, never 0.
inline Shape shape(const Config& c, const float hs[2][4]) {
    const Shape m = full(hs);
    if (c.fovH >= 0) {
        const Shape s = {c.fovH > 0 ? c.fovH : m.h, c.fovOverlap > 0 ? c.fovOverlap : m.overlap,
                         c.fovV > 0 ? c.fovV : m.v, c.fovOffH, c.fovOffV};
        float out[2][4];
        edgesFrom({c.fovH, c.fovOverlap, c.fovV, c.fovOffH, c.fovOffV}, hs, out);
        bool same = true;
        for (int e = 0; e < 2; e++)
            for (int k = 0; k < 4; k++) same = same && std::fabs(out[e][k] - c.fovEdge[e][k]) < 0.01f;
        if (same) return s;
    }
    const float ll = edge(c, hs, 0, 0), lr = edge(c, hs, 0, 1), rl = edge(c, hs, 1, 0), rr = edge(c, hs, 1, 1);
    const float up = edge(c, hs, 0, 2), down = edge(c, hs, 0, 3);
    return {ll + rr, lr + rl, up + down, (rr - ll) / 2, (up - down) / 2 - centreV(hs)};
}

// The sliders' ranges, in the order horizontal, overlap, vertical, vertical offset, horizontal offset.
inline void range(int k, const Shape& s, const Shape& m, float& lo, float& hi, float& step) {
    lo = k < 3 ? 20.0f : -10.0f;
    hi = k == 0 ? m.h : k == 1 ? std::max(20.0f, std::min(m.overlap, s.h)) : k == 2 ? m.v : 10.0f;
    step = k < 3 ? 0.5f : 0.25f;
}

inline float& field(Shape& s, int k) { return k == 0 ? s.h : k == 1 ? s.overlap : k == 2 ? s.v : k == 3 ? s.offV : s.offH; }

// Stores the sliders' values (a size at the headset's largest as 0) and the edges they give.
inline void store(Config& c, const Shape& s, const float hs[2][4]) {
    const Shape m = full(hs);
    c.fovH = s.h >= m.h - 0.01f ? 0 : s.h;
    c.fovOverlap = s.overlap >= m.overlap - 0.01f ? 0 : s.overlap;
    c.fovV = s.v >= m.v - 0.01f ? 0 : s.v;
    c.fovOffH = s.offH;
    c.fovOffV = s.offV;
    edgesFrom({c.fovH, c.fovOverlap, c.fovV, c.fovOffH, c.fovOffV}, hs, c.fovEdge);
}

}  // namespace bitxr::fov
