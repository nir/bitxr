// How far a controller leans, and the thumbstick position that makes ([tilt]). Shared by
// the layer (tilt.cpp) and the app's VR setup, so that the setup shows what DCS gets.
#pragma once

#include <openxr/openxr.h>

#include <algorithm>
#include <cmath>

#include "config.h"

namespace bitxr::tilt {

// Degrees from holding the handle upright.
struct Lean {
    float right = 0, forward = 0;
};

inline XrQuaternionf mul(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// q: the controller's pose in a level space. The way the handle points, like a joystick's
// shaft: in a grip pose -Z goes from the little finger to the thumb. An aim pose points
// ahead, its shaft is +Y.
inline Lean lean(const XrQuaternionf& q, bool grip) {
    const XrQuaternionf v = grip ? XrQuaternionf{0, 0, -1, 0} : XrQuaternionf{0, 1, 0, 0};
    const XrQuaternionf up = mul(mul(q, v), {-q.x, -q.y, -q.z, q.w});
    const float deg = 57.29578f;
    // Sideways is the roll of a level forearm, so it is the same however far forward the handle leans.
    return {std::atan2(up.x, up.y) * deg, std::asin(std::clamp(-up.z, -1.0f, 1.0f)) * deg};
}

// As a thumbstick: right and forward are +, -1 to 1. hand: 0 left, 1 right.
inline XrVector2f stick(const TiltSettings& s, int hand, const Lean& l) {
    return {std::clamp((l.right - s.centerRightDeg[hand]) / s.rangeDeg, -1.0f, 1.0f),
            std::clamp((l.forward - s.centerForwardDeg[hand]) / s.rangeDeg, -1.0f, 1.0f)};
}

}  // namespace bitxr::tilt
