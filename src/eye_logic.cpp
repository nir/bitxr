#include "eye_logic.h"

#include <algorithm>

#include "eye_math.h"

namespace bitxr::eye {

bool GazeFilter::step(const EyeSettings& s, bool valid, const float dir[3], uint64_t nowMs) {
    if (!valid) {
        if (double(nowMs - m_lastValid) >= double(s.holdMs)) m_following = false;
        return false;
    }
    m_lastValid = nowMs;
    m_sinceMove = std::min(m_sinceMove + 1, 1000);
    if (m_following && !m_dirty) {
        const float moved = angleDeg(dir, m_dir);
        if (moved < s.minMove || (m_sinceMove < s.updateEvery && moved < s.jumpDeg)) return false;
    }
    std::copy(dir, dir + 3, m_dir);
    m_sinceMove = 0;
    m_dirty = false;
    m_following = true;
    return true;
}

CallWatch::Note CallWatch::frame() {
    if (!m_attached) {
        if (m_saidAttach || ++m_frames < kFrames) return kNothing;
        m_saidAttach = true;
        return kNoAttach;
    }
    if (m_sinceSync < kFrames && ++m_sinceSync == kFrames && m_saidSync < 3) {
        m_saidSync++;
        return kNoSync;
    }
    return kNothing;
}

const char* describe(Status s) {
    switch (s) {
        case Status::kNoExtension: return "The runtime offers no eye gaze.";
        case Status::kWaitingAttach: return "Waiting for DCS to set up its controls.";
        case Status::kNotSyncing: return "DCS isn't reading its controls, so no gaze arrives.";
        case Status::kFailed: return "Setting up eye tracking failed. The log says why.";
        case Status::kOff: return "Switched off: the fixed rings.";
        case Status::kNoFoveation: return "Nothing is foveated, so there are no rings to move.";
        case Status::kNoGaze: return "No gaze right now: the fixed rings.";
        case Status::kFollowing: return "Following your eyes.";
        case Status::kOffAtStart: return "It was off when DCS started, so nothing of it runs. To use it, turn it on and start DCS again.";
    }
    return "";
}

}  // namespace bitxr::eye
