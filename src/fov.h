#pragma once
// [fov]: the view DCS draws, four edges per eye, each in degrees from straight ahead
// (outwards positive: left, right, up, down). BitXR hands DCS these edges in place of
// the headset's own, on DCS's request at its start, and a picture size to match; the
// headset shows black beyond them. Set in the app's headset setup (src/ui/vrsetup.cpp).

#include "config.h"

namespace bitxr::fov {

constexpr const char* kEdgeName[4] = {"left", "right", "up", "down"};

// The headset's own view (the runtime's, as BitXR last saw it), degrees: [eye][edge].
bool readHeadsetView(float deg[2][4]);
void writeHeadsetView(const float deg[2][4]);  // only if it changed

// The edge DCS gets: the setting, kept within the headset's own; 0 is the headset's.
inline float edge(const Config& c, const float headset[2][4], int eye, int e) {
    const float v = c.fovEdge[eye][e];
    return v > 0 && v < headset[eye][e] ? v : headset[eye][e];
}

}  // namespace bitxr::fov
