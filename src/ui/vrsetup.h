// The app's own VR mode, for setting the view DCS draws ([fov], fov.h) with DCS closed: a
// calm, plain scene in the headset. Talks to the active OpenXR runtime directly (no loader,
// so no API layers, BitXR's included), on a thread of its own.
#pragma once

#include <string>

#include "config.h"

namespace bitxr::vrsetup {

bool start();     // false if already running
void stop();      // asks the session to end; returns at once
void setEdges(const Config& c);  // the page's [fov] sliders, shown live
bool takeEdits(Config& c);  // changes made on the headset's panel since the last call
bool takeFinished();  // true once after Done
void shutdown();  // at the app's exit: ends the session and waits
bool running();   // until the session has ended and everything is released
std::string status();  // a line for the page: what it is doing, or why it stopped

}  // namespace bitxr::vrsetup
