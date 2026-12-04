#include "log.h"

#include <windows.h>
#include <shlobj.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace oxring {
namespace {
std::mutex g_mutex;
FILE* g_file = nullptr;
}  // namespace

std::wstring dataDir() {
    PWSTR base = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) {
        dir = std::wstring(base) + L"\\oxring";
        CoTaskMemFree(base);
        CreateDirectoryW(dir.c_str(), nullptr);
    }
    return dir;
}

void logInit() {
    std::lock_guard lock(g_mutex);
    if (g_file) return;
    wchar_t over[MAX_PATH];  // used by tests, so they don't overwrite the real log
    std::wstring path = GetEnvironmentVariableW(L"OXRING_LOG", over, MAX_PATH) > 0
                            ? std::wstring(over)
                            : dataDir() + L"\\oxring.log";
    g_file = _wfsopen(path.c_str(), L"w", _SH_DENYWR);
}

void logf(const char* fmt, ...) {
    char buf[2048];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond,
                     t.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf + n, sizeof(buf) - n, fmt, args);
    va_end(args);

    OutputDebugStringA("[oxring] ");
    OutputDebugStringA(buf + n);
    OutputDebugStringA("\n");

    std::lock_guard lock(g_mutex);
    if (g_file) {
        fputs(buf, g_file);
        fputc('\n', g_file);
        fflush(g_file);
    }
}

}  // namespace oxring
