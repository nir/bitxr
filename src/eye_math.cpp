#include "eye_math.h"

#include <algorithm>
#include <cmath>

namespace bitxr {

void rotate(const XrQuaternionf& q, const float v[3], float out[3]) {
    // v' = v + 2w (u x v) + 2 u x (u x v), u = (x, y, z)
    const float ux = q.x, uy = q.y, uz = q.z, w = q.w;
    const float cx = uy * v[2] - uz * v[1], cy = uz * v[0] - ux * v[2], cz = ux * v[1] - uy * v[0];
    const float ccx = uy * cz - uz * cy, ccy = uz * cx - ux * cz, ccz = ux * cy - uy * cx;
    out[0] = v[0] + 2.0f * (w * cx + ccx);
    out[1] = v[1] + 2.0f * (w * cy + ccy);
    out[2] = v[2] + 2.0f * (w * cz + ccz);
}

void rotateInverse(const XrQuaternionf& q, const float v[3], float out[3]) {
    const XrQuaternionf c{-q.x, -q.y, -q.z, q.w};
    rotate(c, v, out);
}

bool gazeToCenters(const float dirHead[3], const XrQuaternionf eyeRot[2], float offsetXDeg, float offsetYDeg,
                   float maxDeg, float center[2][2]) {
    constexpr float kDeg = 3.14159265f / 180.0f;
    const float x = dirHead[0], y = dirHead[1], z = dirHead[2];
    const float horiz = std::sqrt(x * x + z * z);
    if (!(z < 0.0f) || !std::isfinite(x) || !std::isfinite(y)) return false;  // not in front of the head
    // Yaw (+ right) and pitch (+ up), corrected and limited.
    float yaw = std::atan2(x, -z) + offsetXDeg * kDeg;
    float pitch = std::atan2(y, horiz) + offsetYDeg * kDeg;
    const float lim = maxDeg * kDeg;
    yaw = std::clamp(yaw, -lim, lim);
    pitch = std::clamp(pitch, -lim, lim);
    const float d[3] = {std::sin(yaw) * std::cos(pitch), std::sin(pitch), -std::cos(yaw) * std::cos(pitch)};
    for (int e = 0; e < 2; e++) {
        float de[3];
        rotateInverse(eyeRot[e], d, de);  // into the eye's own view
        if (de[2] > -0.1f) return false;
        center[e][0] = de[0] / -de[2];
        center[e][1] = de[1] / -de[2];
    }
    return true;
}

float angleDeg(const float a[3], const float b[3]) {
    float c = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    return std::acos(std::clamp(c, -1.0f, 1.0f)) * 57.2957795f;
}

}  // namespace bitxr
