#pragma once
// The shading-rate mask with its rings centred where each eye looks. Rebuilt
// on the render thread whenever the gaze moves, so it is written for speed:
// no allocation (the caller keeps the scratch buffers), no copy of the
// settings, no square root or division per tile, and in each row only the
// tiles where one ring ends and the next begins are worked out. The fixed mask
// (mask.h) is untouched; with the centre at the fixed one this gives the same
// tiles, apart from single tiles exactly on a ring's edge (rounding).

#include <cstdint>
#include <vector>

#include "mask.h"

namespace bitxr {

// What shapes the rings, taken from the settings once per mask (not per fill).
struct MaskRings {
    float center[2] = {};                              // of the fixed mask, view tangents {x right, y up}
    float inner = 20.0f, outer = 29.0f, edge = 40.0f;  // degrees from the centre
    float nearM = 0.35f;                               // metres: the nose-side stretch (mask.cpp)
    VrsRing innerRate = VrsRing::k1x1, midRate = VrsRing::k2x1, farRate = VrsRing::k2x2, edgeRate = VrsRing::k4x4;
};
MaskRings ringsOf(const Config& cfg);

// Where the gaze puts the rings, in every mask alike.
struct GazeRings {
    bool on = false;          // false: the fixed centre and radii
    float center[2][2] = {};  // each eye's, view tangents {x right, y up}
    float inner = -1, outer = -1, edge = -1;  // degrees; < 0: the mask's own
};

struct GazeMaskScratch {
    std::vector<float> sx, dx;
};

// Fills px (tw x th tiles, one MaskRate each) for an image of w x h pixels of
// the given MaskKind. tan: per-eye FOV tangents {left, right, up, down}; ipd in
// metres; center[eye] = {x right, y up}: that eye's ring centre as view tangents.
void buildGazeMask(const MaskRings& rings, const float tan[2][4], float ipd, const float center[2][2], uint8_t* px,
                   int tw, int th, int w, int h, int kind, GazeMaskScratch& scratch);

// The same for a mask whose own rings are these, with the gaze's centres and
// radii where it has them; the fixed mask if it is off. Sizes px itself.
void drawMask(MaskRings rings, const GazeRings& gaze, const MaskGeometry& geo, std::vector<uint8_t>& px, int w, int h,
              int kind, GazeMaskScratch& scratch);

}  // namespace bitxr
