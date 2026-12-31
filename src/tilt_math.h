// How far a controller leans, and the thumbstick position that makes ([tilt]). Shared by
// the layer (tilt.cpp) and the app's VR setup, so that the setup shows what DCS gets.
#pragma once

#include <openxr/openxr.h>

#include <algorithm>
#include <cmath>

#include "config.h"

namespace bitxr::tilt {

// Degrees from holding the handle upright, seen along the way the controller points: rolled
// to the right around that direction, and tipped forward (down) in it. Which way it points,
// left or right, makes no difference, and neither does where the headset was centred.
struct Lean {
    float right = 0, forward = 0;
};

inline XrQuaternionf mul(const XrQuaternionf& a, const XrQuaternionf& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// q: the controller's pose in a level space. In a grip pose -Z goes from the little finger
// to the thumb, like a joystick's shaft, and -Y points ahead of the fist; an aim pose has
// those at +Y and -Z. +X is to the right in both, for either hand.
inline Lean lean(const XrQuaternionf& q, bool grip) {
    // How far up each of the three goes: the y of q's rotation.
    const float xUp = 2 * (q.x * q.y + q.w * q.z), yUp = 1 - 2 * (q.x * q.x + q.z * q.z), zUp = 2 * (q.y * q.z - q.w * q.x);
    const float shaftUp = grip ? -zUp : yUp, aheadUp = grip ? -yUp : -zUp;
    const float deg = 57.29578f;
    return {std::atan2(-xUp, shaftUp) * deg, std::asin(std::clamp(-aheadUp, -1.0f, 1.0f)) * deg};
}

// Degrees from the centre, no further than the range. hand: 0 left, 1 right.
inline XrVector2f fromCenter(const TiltSettings& s, int hand, const Lean& l) {
    return {std::clamp(std::remainder(l.right - s.centerRightDeg[hand], 360.0f), -s.rangeDeg, s.rangeDeg),
            std::clamp(l.forward - s.centerForwardDeg[hand], -s.rangeDeg, s.rangeDeg)};
}

// That as a thumbstick: right and forward are +, -1 to 1.
inline XrVector2f stick(const TiltSettings& s, const XrVector2f& deg) {
    return {std::clamp(deg.x / s.rangeDeg, -1.0f, 1.0f), std::clamp(deg.y / s.rangeDeg, -1.0f, 1.0f)};
}

// The dead zone, on each axis: nothing up to it, and from there a smooth way to the end.
inline XrVector2f deadZone(const TiltSettings& s, const XrVector2f& v) {
    const float d = std::clamp(s.deadZonePct / 100, 0.0f, 0.9f);
    auto axis = [d](float a) { return std::fabs(a) <= d ? 0.0f : std::copysign((std::fabs(a) - d) / (1 - d), a); };
    return {axis(v.x), axis(v.y)};
}

// Lets a position follow the hand smoothly ([tilt] dampening_ms). The same however many
// frames, or reads in a frame, there are. Starts, after reset() too, at the first position.
struct Damper {
    XrVector2f at{};
    XrTime time = 0;
    void reset() { time = 0; }
    XrVector2f follow(const XrVector2f& to, XrTime now, float ms) {
        if (!time || ms <= 0) at = to;
        else if (now > time) {
            const float k = 1 - std::exp(-float(now - time) / 1e6f / ms);
            at.x += (to.x - at.x) * k, at.y += (to.y - at.y) * k;
        }
        if (!time || now > time) time = now;
        return at;
    }
};

}  // namespace bitxr::tilt
