#include "log.h"

#include <windows.h>
#include <shlobj.h>

#include <cstdarg>
#include <cstdio>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

namespace oxring {
namespace {
// Lines are formatted on the caller's thread and written by a background
// thread, so no file I/O ever happens on the app's render thread.
std::mutex g_mutex;
std::condition_variable g_cv;
std::deque<std::string> g_queue;
FILE* g_file = nullptr;
bool g_started = false;
std::wstring g_path;

void writer() {
    std::deque<std::string> batch;
    for (;;) {
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait(lock, [] { return !g_queue.empty(); });
            batch.swap(g_queue);
        }
        for (auto& line : batch) {
            if (IsDebuggerPresent()) OutputDebugStringA(("[oxring] " + line.substr(13) + "\n").c_str());
            if (g_file) {
                fputs(line.c_str(), g_file);
                fputc('\n', g_file);
            }
        }
        if (g_file) fflush(g_file);
        batch.clear();
    }
}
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

std::wstring logDir() {
    std::lock_guard lock(g_mutex);
    size_t slash = g_path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? dataDir() : g_path.substr(0, slash);
}

void logInit() {
    std::lock_guard lock(g_mutex);
    if (g_started) return;
    wchar_t over[MAX_PATH];  // used by tests, so they don't overwrite the real log
    std::wstring path = GetEnvironmentVariableW(L"OXRING_LOG", over, MAX_PATH) > 0
                            ? std::wstring(over)
                            : dataDir() + L"\\oxring.log";
    g_path = path;
    g_file = _wfsopen(path.c_str(), L"w", _SH_DENYWR);
    // The writer thread runs code in this DLL, so the DLL must never unload.
    HMODULE self;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&logInit), &self);
    std::thread(writer).detach();
    g_started = true;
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
    {
        std::lock_guard lock(g_mutex);
        if (!g_started) return;
        g_queue.emplace_back(buf);
    }
    g_cv.notify_one();
}

}  // namespace oxring
