// The parts of eye tracking that are about Windows: its settings file as the
// layer reads, watches and writes it, the shortcut, and the status for the
// settings app. In a folder of its own under %TEMP%; needs no GPU, headset or
// keyboard.
#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstring>
#include <mutex>

#include "config.h"
#include "eye_check.h"
#include "eye_status.h"
#include "log.h"

using namespace bitxr;

static std::wstring g_dir;
static std::mutex g_logMutex;  // the watcher and the writer log from threads of their own
namespace bitxr {
void logf(const char* fmt, ...) {
    char buf[2048];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    std::lock_guard lock(g_logMutex);
    g_log.emplace_back(buf);
}
std::wstring dataDir() { return g_dir; }
}  // namespace bitxr

static void write(const std::wstring& path, const std::string& text) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f) return;
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
}
static std::string read(const std::wstring& path) {
    std::string text;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") || !f) return text;
    char buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) text.append(buf, n);
    fclose(f);
    return text;
}
static bool there(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

template <class F>
static bool soon(F done) {  // within 10 seconds
    for (int i = 0; i < 200; i++) {
        if (done()) return true;
        Sleep(50);
    }
    return false;
}

static std::string iniFile(const char* tracking) {
    return std::string("; BitXR's eye tracking settings, written by the settings app.\r\n"
                       "[eye]\r\n"
                       "; 1 = on\r\n"
                       "tracking=") + tracking + "\r\n"
           "inner_deg=12\r\nouter_deg=20\r\nedge_deg=\r\n"
           "min_move_deg=1.5\r\nupdate_every_frames=2\r\njump_deg=5\r\nhold_ms=400\r\n"
           "offset_x_deg=0\r\noffset_y_deg=-1\r\nmax_deg=35\r\n";
}

// The lines without the comments, and how many comments there are (Wine changes the spaces in those).
static std::string keysOf(const std::string& text) {
    std::string keys;
    int comments = 0;
    for (size_t at = 0, end; at < text.size(); at = end + 1) {
        end = std::min(text.find('\n', at), text.size());
        const std::string line = text.substr(at, text.find_first_of("\r\n", at) - at);
        if (line[0] == ';') comments++;
        else if (!line.empty()) keys += line + "\n";
    }
    return keys + std::to_string(comments) + " comments";
}

static void settings() {
    // No files at all: off, and no shortcuts.
    Config c = loadConfig();
    CHECK(c.eye == EyeSettings() && !c.eye.tracking && c.hotkeys == Hotkeys{}, "no files: the defaults");

    write(eyeConfigPath(), iniFile("1"));
    EyeSettings want;
    want.tracking = true;
    want.inner = 12, want.outer = 20, want.minMove = 1.5f, want.offsetY = -1;
    CHECK(loadConfig().eye == want, "the settings in eye-tracking.ini");

    // The shortcut: only for DCS. A keyboard.ini that doesn't name it has none.
    write(keysConfigPath(), "[keys]\r\ngeometry=Ctrl+F7\r\n");
    CHECK(!loadConfig().hotkeys[kKeyEye].bound(), "a shortcut from nowhere");
    write(keysConfigPath(), "[keys]\r\neye_tracking=Alt+Shift+E\r\n");
    c = loadConfig();
    CHECK(toString(c.hotkeys[kKeyEye]) == "Alt+Shift+E", "the shortcut: %s", toString(c.hotkeys[kKeyEye]).c_str());
    Config other = c;
    keepOnly(other, kAllFeatures & ~kDcsOnly);
    CHECK(!other.hotkeys[kKeyEye].bound(), "the shortcut in a game without eye tracking");
    keepOnly(c, kAllFeatures);
    CHECK(c.hotkeys[kKeyEye].bound(), "the shortcut in DCS");
}

static void shortcut() {
    write(eyeConfigPath(), iniFile("1"));
    Config c = loadConfig();
    std::optional<Config> changed;
    CHECK(pollHotkeys(c, changed).empty() && !changed, "nothing pressed");
    SetEnvironmentVariableA("BITXR_FAKE_KEYS", "18,16,69");  // Alt, Shift, E
    CHECK(pollHotkeys(c, changed) == "Eye tracking: Off" && changed && !changed->eye.tracking, "Alt+Shift+E");
    changed.reset();
    CHECK(pollHotkeys(c, changed).empty() && !changed, "held: once");
    SetEnvironmentVariableA("BITXR_FAKE_KEYS", "0");
    pollHotkeys(c, changed);
    // Its own thread saves it: the one key, everything else as it was, and nothing into bitxr.ini.
    CHECK(soon([] { return keysOf(read(eyeConfigPath())) == keysOf(iniFile("0")); }), "the file after the shortcut:\n%s", read(eyeConfigPath()).c_str());
    CHECK(!there(configPath()), "the shortcut wrote bitxr.ini");
    CHECK(!loadConfig().eye.tracking, "off after the shortcut");
}

static void liveReload() {
    ConfigWatcher watcher;
    watcher.start(loadConfig());
    Sleep(300);
    write(g_dir + L"\\other.txt", "x");  // wakes it, as the log does
    Sleep(1500);
    CHECK(watcher.generation() == 0, "reloaded without a change");
    CHECK(WritePrivateProfileStringW(L"eye", L"tracking", L"1", eyeConfigPath().c_str()), "write");
    CHECK(soon([&] { return watcher.generation() > 0; }), "eye-tracking.ini isn't watched");
    CHECK(watcher.take().eye.tracking && watcher.take().eye.inner == 12, "the reloaded settings");
    watcher.stop();
    DeleteFileW((g_dir + L"\\other.txt").c_str());
}

static void status() {
    EyeStatus s;
    CHECK(!readEyeStatus(s), "a status before there is one");
    withdrawEyeStatus();
    CHECK(!readEyeStatus(s), "withdrawing makes one");
    publishEyeStatus({eye::Status::kFollowing, 97, 12.5f});
    CHECK(readEyeStatus(s) && s.status == eye::Status::kFollowing && s.validPct == 97 && s.movesPerSec == 12.5f, "the status");
    withdrawEyeStatus();
    CHECK(!readEyeStatus(s), "a status after the instance is gone");
    publishEyeStatus({eye::Status::kNoGaze, 0, 0});
    CHECK(readEyeStatus(s) && s.status == eye::Status::kNoGaze, "a status from the next instance");
}

int main() {
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    g_dir = std::wstring(temp) + L"bitxr_eye_tests_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(g_dir.c_str(), nullptr);
    SetEnvironmentVariableW(L"BITXR_CONFIG", (g_dir + L"\\test.ini").c_str());
    SetEnvironmentVariableA("BITXR_FAKE_KEYS", "0");
    SetEnvironmentVariableW(L"BITXR_EYE_NAME", (L"Local\\BitXR.Eye.test" + std::to_wstring(GetCurrentProcessId())).c_str());
    for (const std::wstring& left : {configPath(), eyeConfigPath(), keysConfigPath()}) DeleteFileW(left.c_str());  // by a failed run
    settings();
    shortcut();
    liveReload();
    status();
    for (const std::wstring& ours : {eyeConfigPath(), keysConfigPath()}) DeleteFileW(ours.c_str());
    RemoveDirectoryW(g_dir.c_str());
    printf(g_failures ? "%d FAILURE(S)\n" : "ALL CHECKS PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
