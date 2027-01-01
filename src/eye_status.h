#pragma once
// What eye tracking is doing, from the layer to the settings app: a small block
// of shared memory, which exists as long as the app that uses BitXR runs.

#include "eye_logic.h"

namespace bitxr {

struct EyeStatus {
    eye::Status status = eye::Status::kOffAtStart;
    uint32_t validPct = 0;  // share of frames with a valid gaze, in the last second
    float movesPerSec = 0;  // ring moves, in the last second
};

void publishEyeStatus(const EyeStatus& s);  // the layer
void withdrawEyeStatus();                   // its instance is gone
bool readEyeStatus(EyeStatus& s);           // the settings app; false: no app uses BitXR in VR now

}  // namespace bitxr
