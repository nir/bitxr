#pragma once
// Eye tracking's decisions, without Windows, D3D11 or OpenXR: when the rings
// move, hold or go back, whether the app makes the calls the gaze needs, and
// what to tell the user.

#include <cstdint>

#include "eye_settings.h"

namespace bitxr::eye {

// Once a frame: what the rings do with the frame's gaze.
class GazeFilter {
public:
    // valid: dir (unit, head space) is this frame's gaze. True: the rings move to dir().
    bool step(const EyeSettings& s, bool valid, const float dir[3], uint64_t nowMs);
    bool following() const { return m_following; }  // else the fixed rings
    const float* dir() const { return m_dir; }
    void settingsChanged() { m_dirty = true; }  // the next gaze moves the rings even if it is the same
    void reset() { *this = {}; }

private:
    bool m_following = false, m_dirty = false;
    float m_dir[3] = {0, 0, -1};
    uint64_t m_lastValid = 0;
    int m_sinceMove = 0;
};

// The gaze only arrives if the app attaches its action sets and syncs them.
// Says so when either hasn't happened for kFrames.
class CallWatch {
public:
    static constexpr int kFrames = 300;
    enum Note { kNothing, kNoAttach, kNoSync };

    Note frame();  // once a frame; each note once, kNoSync again if the app stops later, three times at most
    void attached() { m_attached = true, m_sinceSync = 0; }
    void synced() { m_synced = true, m_sinceSync = 0; }
    bool syncing() const { return m_synced && m_sinceSync < kFrames; }
    void reset() { *this = {}; }

private:
    bool m_attached = false, m_synced = false, m_saidAttach = false;
    int m_saidSync = 0, m_frames = 0, m_sinceSync = 0;
};

// For the log and the settings app.
enum class Status : uint32_t {
    kNoExtension,    // the runtime offers no eye gaze
    kWaitingAttach,  // the app hasn't attached its action sets
    kNotSyncing,     // the app isn't syncing its actions
    kFailed,         // the runtime refused something; the log says what
    kOff,            // switched off in flight
    kNoFoveation,    // there are no rings to move
    kNoGaze,         // everything is set up, but there is no valid gaze
    kFollowing,
    kOffAtStart,     // switched off when the app started
};
const char* describe(Status s);  // one plain sentence

}  // namespace bitxr::eye
