#pragma once
#include <cstdint>
#include <vector>

#include "config.h"

namespace bitxr {

// The VRS mask: one byte per 16x16 tile, a MaskRate value. Pure CPU code,
// shared by the layer and the settings app (for its preview).

constexpr int kTile = 16;

// Rate values stored in the mask; the layer maps them to NVAPI rates.
enum MaskRate : uint8_t { k1x1, k2x1, k1x2, k2x2, k4x2, k2x4, k4x4, kRateCount };

// Mask kinds: one eye, or a side-by-side pair.
enum MaskKind { kMaskLeft = 0, kMaskRight = 1, kMaskPair = 2 };

struct MaskGeometry {
    // Per-eye FOV tangents {left, right, up, down} and the eye distance (m).
    // Until the runtime reports them: a symmetric 90 degree view.
    float tan[2][4] = {{-1, 1, 1, -1}, {-1, 1, 1, -1}};
    float ipd = 0.063f;
};

// The rate for a tile in a ring with this rate setting; coarse: the outer rings'
// share of radial. dx, dy: the tile's direction away from the rings' centre.
uint8_t ringRate(VrsRing mode, float dx, float dy, bool coarse);

// Fills px (tw x th tiles) for an image of w x h pixels of the given kind.
void buildMask(const Config& cfg, const MaskGeometry& geo, std::vector<uint8_t>& px, int tw, int th, int w, int h,
               int kind);

}  // namespace bitxr
