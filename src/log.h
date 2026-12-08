#pragma once
#include <string>

namespace bitxr {

// Opens %LOCALAPPDATA%\bitxr\bitxr.log (truncated on each process start).
void logInit();
void logf(const char* fmt, ...);

// Folder of the log file (for frame dumps).
std::wstring logDir();

// %LOCALAPPDATA%\bitxr (created if missing).
std::wstring dataDir();

}  // namespace bitxr
