// The app's own VR mode, with DCS closed: for setting the view DCS draws ([fov], fov.h), or the
// centre and range of a controller's tilt ([tilt], tilt.h). A calm, plain scene in the headset. Talks to the active OpenXR runtime directly (no loader,
// so no API layers, BitXR's included), on a thread of its own.
#pragma once

#include <string>

#include "config.h"

namespace bitxr::vrsetup {

enum class Mode { kView, kTilt };
bool start(Mode mode);  // false if already running, in either mode
void stop();      // asks the session to end; returns at once
void setEdges(const Config& c);  // the page's [fov] and [tilt] values, shown live
bool takeEdits(Config& c);  // changes made on the headset's panel since the last call
bool takeSawControllers();  // true once in each setup with a controller on, for Mode::kTilt
bool takeFinished();  // true once after Done, for Mode::kView
void shutdown();  // at the app's exit: ends the session and waits
bool running(Mode mode);
bool running();   // in either mode, until the session has ended and everything is released
std::string status();  // a line for the page: what it is doing, or why it stopped

}  // namespace bitxr::vrsetup
