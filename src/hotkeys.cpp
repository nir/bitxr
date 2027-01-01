#include "hotkeys.h"

#include <condition_variable>
#include <cstring>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>

#include "config.h"
#include "log.h"

namespace bitxr {
namespace {

// The ini is written on a thread of its own, to not hold up a frame.
struct Write {
    const wchar_t *section, *key;
    bool on;
};
std::mutex g_mutex;
std::condition_variable g_cv;
std::vector<Write> g_writes;
bool g_started = false;

void writer() {
    for (;;) {
        std::vector<Write> todo;
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait(lock, [] { return !g_writes.empty(); });
            todo.swap(g_writes);
        }
        const std::wstring ini = configPath(), eye = eyeConfigPath();
        for (const Write& w : todo) {
            const std::wstring& path = wcscmp(w.section, L"eye") ? ini : eye;
            if (!WritePrivateProfileStringW(w.section, w.key, w.on ? L"1" : L"0", path.c_str()))
                logf("keys: couldn't write %ls to the ini (error %lu)", w.key, GetLastError());
        }
    }
}

void save(std::initializer_list<Write> w) {
    {
        std::lock_guard lock(g_mutex);
        g_writes.insert(g_writes.end(), w);
        if (!g_started) {
            g_started = true;
            std::thread(writer).detach();  // logInit pinned the DLL, so it never unloads under the thread
        }
    }
    g_cv.notify_one();
}

bool isDown(int vk) {
    // Tests: the keys held, as "17,120", instead of the keyboard.
    static const bool fake = GetEnvironmentVariableA("BITXR_FAKE_KEYS", nullptr, 0) > 0;
    if (fake) {
        char keys[64] = "", want[8];
        GetEnvironmentVariableA("BITXR_FAKE_KEYS", keys, sizeof(keys));
        snprintf(want, sizeof(want), ",%d,", vk);
        return strstr((std::string(",") + keys + ",").c_str(), want) != nullptr;
    }
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

bool inFront() {
    static const bool fake = GetEnvironmentVariableA("BITXR_FAKE_KEYS", nullptr, 0) > 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return fake || pid == GetCurrentProcessId();
}

// Returns what it is now, for the headset.
const char* flip(int action, Config& c) {
    const wchar_t* fx = L"effects";
    switch (action) {
        case kKeyGeometry:
            c.vrs = !c.vrs;
            save({{L"bitxr", L"vrs", c.vrs}});
            return c.vrs ? "Geometry: Foveated" : "Geometry: Full detail";
        case kKeyEffects:  // one switch for both, as in the app
            c.ssaoFoveate = c.xFoveate = !(c.ssaoFoveate || c.xFoveate);
            save({{fx, L"ssao_foveate", c.ssaoFoveate}, {fx, L"water_foveate", c.xFoveate}});
            return c.ssaoFoveate ? "SSAO and water: Foveated" : "SSAO and water: Full detail";
        case kKeySsaoOff:
            c.ssaoOff = !c.ssaoOff;
            save({{fx, L"ssao_off", c.ssaoOff}});
            return c.ssaoOff ? "SSAO: Disabled" : "SSAO: Enabled";
        case kKeySslrOff:
            c.sslrOff = !c.sslrOff;
            save({{fx, L"sslr_off", c.sslrOff}});
            return c.sslrOff ? "SSLR: Disabled" : "SSLR: Enabled";
        case kKeyPacing:
            c.pacingReturnNow = !c.pacingReturnNow;
            if (c.pacingReturnNow) {
                c.pacingMaxWaitAuto = true;
                save({{L"pacing", L"max_wait_auto", true}});
            }
            save({{L"pacing", L"return_immediately", c.pacingReturnNow}});
            return c.pacingReturnNow ? "Pacing: On" : "Pacing: Off";
        case kKeyOverlay:
            c.panelShow = !c.panelShow;
            save({{L"panel", L"show", c.panelShow}});
            return c.panelShow ? "Overlay: On" : "Overlay: Off";
        case kKeyEye:
            c.eye.tracking = !c.eye.tracking;
            save({{L"eye", L"tracking", c.eye.tracking}});
            return c.eye.tracking ? "Eye tracking: On" : "Eye tracking: Off";
    }
    return "";
}

}  // namespace

std::string toString(const Hotkey& k) {
    if (!k.bound()) return "";
    return std::string(k.ctrl ? "Ctrl+" : "") + (k.alt ? "Alt+" : "") + (k.shift ? "Shift+" : "") + kHotkeyNames[k.key].name;
}

Hotkey parseHotkey(const std::string& s) {
    Hotkey k;
    size_t at = 0;
    auto take = [&](const char* mod) {
        const size_t n = strlen(mod);
        if (_strnicmp(s.c_str() + at, mod, n)) return false;
        at += n;
        return true;
    };
    for (bool more = true; more;) {
        more = false;
        if (take("Ctrl+")) k.ctrl = more = true;
        if (take("Alt+")) k.alt = more = true;
        if (take("Shift+")) k.shift = more = true;
    }
    for (int i = 1; i < (int)std::size(kHotkeyNames); i++)
        if (!_stricmp(kHotkeyNames[i].name, s.c_str() + at)) k.key = i;
    return k.bound() ? k : Hotkey{};
}

std::string pollHotkeys(const Config& cfg, std::optional<Config>& changed) {
    static bool held[kKeyActions] = {};
    std::string said;
    int mods = -1;  // read once, only when a key goes down
    const Hotkeys& keys = cfg.hotkeys;
    for (int i = 0; i < kKeyActions; i++) {
        const bool down = keys[i].bound() && isDown(kHotkeyNames[keys[i].key].vk);
        const bool pressed = down && !held[i];
        held[i] = down;
        if (!pressed) continue;
        if (mods < 0) mods = !inFront() ? 8 : int(isDown(VK_CONTROL)) | int(isDown(VK_MENU)) << 1 | int(isDown(VK_SHIFT)) << 2;
        if (mods != (int(keys[i].ctrl) | int(keys[i].alt) << 1 | int(keys[i].shift) << 2)) continue;
        if (!changed) changed = cfg;
        said = flip(i, *changed);
        logf("keys: %s pressed, %s", toString(keys[i]).c_str(), said.c_str());
    }
    return said;
}

}  // namespace bitxr
