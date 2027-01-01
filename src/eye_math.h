#pragma once
// Gaze geometry for eye tracking. Pure maths (OpenXR's types only), shared by
// the layer and the offline tests.
#ifndef XR_NO_PROTOTYPES
#define XR_NO_PROTOTYPES
#endif
#include <openxr/openxr.h>

namespace bitxr {

// Rotates v by quaternion q (x, y, z, w).
void rotate(const XrQuaternionf& q, const float v[3], float out[3]);
// The inverse rotation.
void rotateInverse(const XrQuaternionf& q, const float v[3], float out[3]);

// Head-space gaze direction (unit, -Z forward, +X right, +Y up) to each eye's
// ring centre as view tangents {x right, y up}, after the offset (degrees,
// + right / + up) and the limit (at most maxDeg from straight ahead, measured
// separately left/right and up/down). eyeRot: each eye's orientation relative
// to the head. Returns false if the direction is unusable (not in front).
bool gazeToCenters(const float dirHead[3], const XrQuaternionf eyeRot[2], float offsetXDeg, float offsetYDeg,
                   float maxDeg, float center[2][2]);

// Angle between two unit directions, degrees.
float angleDeg(const float a[3], const float b[3]);

}  // namespace bitxr
