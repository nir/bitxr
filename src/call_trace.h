#pragma once
// Watches the app's OpenXR calls, for two things:
//
// Freeze report (always on): when the app hands in no frame for 2 seconds, the
// log says, for each thread that makes OpenXR calls, which call it is in and
// for how long, or which one it made last.
//
// Call trace ([pacing] trace=1, live): every OpenXR call the app makes, with
// its thread, start, duration and result, for 300 frames: once when switched
// on, then every 30 seconds. The calls go to trace-<date>.csv next to the log,
// and a summary per call to the log.
//
// "VD xrWaitFrame" and the like are BitXR's own calls into the runtime, so a
// call that takes long inside BitXR can be told from one inside the runtime.
// Calls only write to memory; a thread of its own does the rest.

#include <openxr/openxr.h>

#include <cstdint>
#include <functional>
#include <string>

namespace bitxr::calls {

// Starts the watching thread. `state`: a line for the freeze report.
void init(std::function<std::string()> state);
void setTrace(bool on);
// The app stopped its frame loop: no frames is as it should be.
void sessionOver();

// The function the app gets for `fn`: one that notes the call and runs `fn`.
// Functions this doesn't know come back as they are.
PFN_xrVoidFunction wrapApp(const char* name, PFN_xrVoidFunction fn);
// The same for BitXR's own calls into the runtime.
PFN_xrVoidFunction wrapRuntime(const char* name, PFN_xrVoidFunction fn);

}  // namespace bitxr::calls
