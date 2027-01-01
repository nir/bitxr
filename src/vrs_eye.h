#pragma once
// Eye tracking's part of Vrs (vrs.h): redraws the masks when the gaze moves,
// without going through the settings again. The code is in vrs_eye.cpp.

#include <cstdint>
#include <vector>

#include "eye_mask.h"

namespace bitxr {

struct EyeMask {  // one for each mask
    MaskRings rings;
    int w = 0, h = 0, kind = 0;
    uint64_t version = 0;   // the EyeVrs::version it shows
    uint64_t lastUsed = 0;  // EyeVrs::frame when a pass last got it
};

struct EyeVrs {
    static constexpr uint64_t kInUse = 90;  // frames: a mask no pass got for longer isn't redrawn
    GazeRings gaze;
    uint64_t version = 1;  // goes up when gaze changes
    uint64_t frame = kInUse;
    std::vector<uint8_t> px;
    GazeMaskScratch scratch;
};

}  // namespace bitxr
