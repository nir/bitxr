#pragma once
#include <string>

namespace oxring {

// Opens %LOCALAPPDATA%\oxring\oxring.log (truncated on each process start).
void logInit();
void logf(const char* fmt, ...);

// Folder of the log file (for frame dumps).
std::wstring logDir();

// %LOCALAPPDATA%\oxring (created if missing).
std::wstring dataDir();

}  // namespace oxring
