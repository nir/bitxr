#include "dcs_binding.h"

#include <shlobj.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#include "dcs_keys.h"

namespace bitxr {
namespace {

constexpr const char* kDevice = "Oculus Touch";  // what DCS calls the controllers, Quest 3 included
// iCommandVoIPRadioPushToTalkEnableDisableVoice, pressed: the same in every language.
constexpr const char* kCommand = "d1731p";

std::wstring wide(const std::string& s) {
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
    return w;
}

std::string narrow(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, 0);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

// Last write time mixed with the size; 0 when there is no such file.
uint64_t stamp(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
    return (((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime) * 31 + d.nFileSizeLow + 1;
}

// From 'pos' to the end. DCS may write or replace the file meanwhile.
bool readFrom(const std::wstring& path, uint64_t& pos, std::string& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size = {}, at = {};
    GetFileSizeEx(f, &size);
    if ((uint64_t)size.QuadPart < pos) pos = 0;  // a new log
    at.QuadPart = (LONGLONG)pos;
    SetFilePointerEx(f, at, nullptr, FILE_BEGIN);
    char buf[16384];
    DWORD n = 0;
    while (ReadFile(f, buf, sizeof(buf), &n, nullptr) && n) {
        out.append(buf, n);
        pos += n;
    }
    CloseHandle(f);
    return true;
}

// The Saved Games folder of the DCS that runs (or ran last): the newest log.
std::wstring findDcsDir() {
    wchar_t over[MAX_PATH];  // tests
    if (DWORD n = GetEnvironmentVariableW(L"BITXR_DCS_DIR", over, MAX_PATH); n && n < MAX_PATH) return over;
    PWSTR saved = nullptr;
    std::wstring best;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_SavedGames, 0, nullptr, &saved))) {
        const std::wstring root = std::wstring(saved) + L"\\";
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((root + L"DCS*").c_str(), &fd);
        FILETIME newest = {};
        if (h != INVALID_HANDLE_VALUE) {
            do {
                WIN32_FILE_ATTRIBUTE_DATA d;
                const std::wstring dir = root + fd.cFileName;
                if (GetFileAttributesExW((dir + L"\\Logs\\dcs.log").c_str(), GetFileExInfoStandard, &d) &&
                    CompareFileTime(&d.ftLastWriteTime, &newest) > 0) {
                    newest = d.ftLastWriteTime;
                    best = dir;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    CoTaskMemFree(saved);
    return best;
}

// The table of one of DCS's "local x = { ["key"] = value, ... } return x"
// files. Numbers and booleans are kept as text. Throws on anything else, such
// as half a file.
struct Lua {
    std::string text;
    std::vector<std::pair<std::string, Lua>> table;

    const Lua* get(const char* key) const {
        for (auto& [k, v] : table)
            if (k == key) return &v;
        return nullptr;
    }
    std::string str(const char* key) const {
        const Lua* v = get(key);
        return v ? v->text : std::string();
    }
};

class LuaParser {
public:
    explicit LuaParser(const std::string& s) : s_(s), p_(s.find('{')) {
        if (p_ == std::string::npos) throw std::runtime_error("no table");
    }
    Lua value(int depth = 0) {
        Lua v;
        const char c = next();
        if (c == '"') {
            for (p_++; at() != '"'; p_++) {
                if (at() == '\\') p_++;
                v.text += at();
            }
            p_++;
        } else if (c == '{') {
            if (depth > 32) throw std::runtime_error("too deep");
            p_++;
            while (next() != '}') {
                if (at() == ',') {
                    p_++;
                    continue;
                }
                expect('[');
                std::string key = value(depth + 1).text;
                expect(']');
                expect('=');
                v.table.emplace_back(std::move(key), value(depth + 1));
            }
            p_++;
        } else {
            while (std::isalnum((unsigned char)at()) || strchr("+-._", at())) v.text += s_[p_++];
            if (v.text.empty()) throw std::runtime_error("unexpected character");
        }
        return v;
    }

private:
    char at() const {
        if (p_ >= s_.size() || !s_[p_]) throw std::runtime_error("ends early");
        return s_[p_];
    }
    char next() {
        while (std::isspace((unsigned char)at())) p_++;
        return at();
    }
    void expect(char c) {
        if (next() != c) throw std::runtime_error("unexpected character");
        p_++;
    }
    const std::string& s_;
    size_t p_;
};

// A missing file is an empty table.
Lua readLua(const std::wstring& path) {
    std::string s;
    uint64_t pos = 0;
    if (!stamp(path)) return {};
    if (!readFrom(path, pos, s)) throw std::runtime_error("can't open");
    return LuaParser(s).value();
}

// "JOY_BTN17" -> "Right stick click", the names ptt.cpp gives the buttons.
// DCS numbers them in pairs, left and right. While a hand holds the virtual
// stick or throttle its buttons have other numbers; which hand that is can't
// be told, so it's taken to be the stick in the right hand, the throttle in
// the left. Empty for other buttons (such as the AH-64's sight).
std::string buttonName(const std::string& key) {
    if (key.rfind("JOY_BTN", 0) != 0) return {};
    const int n = atoi(key.c_str() + 7);
    if (n < 1 || n > 18) return {};
    const bool left = n <= 10 ? n % 2 == 1 : n % 2 == 0;  // 11.. stick (odd), throttle (even)
    static const char* kLeft[] = {"Left trigger", "Left X", "Left Y", "Left stick click", "Left menu"};
    static const char* kRight[] = {"Right trigger", "Right A", "Right B", "Right stick click", "Right menu"};
    return (left ? kLeft : kRight)[(n <= 10 ? n - 1 : n - 11) / 2];
}

// The aircraft whose bindings this one uses, and the folders they are in.
struct Profile {
    std::string name;
    std::vector<std::string> folders;
};
Profile profileFor(const std::wstring& inputs, const std::string& aircraft) {
    static const struct {
        const char *aircraft, *profile;
    } kVariants[] = {{"SpitfireLFMkIXCW", "SpitfireLFMkIX"},
                     {"P-51D-30-NA", "P-51D"},
                     {"P-47D-30bl1", "P-47D-30"},
                     {"P-47D-40", "P-47D-30"}};
    for (auto& v : kVariants)
        if (aircraft == v.aircraft) return {v.profile, {v.profile}};
    // A variant not listed: the folder its name starts with. The AH-64 has a
    // folder for each seat.
    std::string best;
    std::vector<std::string> seats;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((inputs + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {aircraft, {}};
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        std::string name = narrow(fd.cFileName);
        if (aircraft.rfind(name, 0) == 0 && name.size() > best.size()) best = name;
        if (name == aircraft + "_PLT" || name == aircraft + "_CPG") seats.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!seats.empty()) return {aircraft, seats};
    if (best.empty()) return {aircraft, {}};
    return {best, {best}};
}

std::wstring bindingsFile(const std::wstring& folder) { return folder + L"\\joystick\\" + wide(kDevice) + L".diff.lua"; }
std::wstring keyboardFile(const std::wstring& folder) { return folder + L"\\keyboard\\Keyboard.diff.lua"; }
std::wstring modifiersFile(const std::wstring& folder) { return folder + L"\\modifiers.lua"; }

void readCombos(const std::wstring& folder, std::vector<ButtonCombo>& out) {
    const Lua bindings = readLua(bindingsFile(folder)), modifiers = readLua(modifiersFile(folder));
    const Lua* keys = bindings.get("keyDiffs");
    if (!keys) return;
    for (auto& [command, entry] : keys->table) {
        const Lua* added = command.rfind(kCommand, 0) == 0 ? entry.get("added") : nullptr;
        if (!added) continue;
        for (auto& [i, combo] : added->table) {
            ButtonCombo c;
            c.button = buttonName(combo.str("key"));
            bool ok = !c.button.empty();
            if (const Lua* held = combo.get("reformers")) {
                for (auto& [j, name] : held->table) {
                    const Lua* m = modifiers.get(name.text.c_str());
                    // Not a keyboard key, nor one that switches on and off.
                    std::string b = m && m->str("device") == kDevice && m->str("switch") != "true" ? buttonName(m->str("key"))
                                                                                                 : std::string();
                    ok = ok && !b.empty();
                    c.modifiers.push_back(std::move(b));
                }
            }
            // The same buttons with the virtual stick or throttle in hand, or not.
            if (ok && std::find(out.begin(), out.end(), c) == out.end()) out.push_back(std::move(c));
        }
    }
}

// The keys added to a command that need nothing else held.
std::vector<std::string> plainKeys(const Lua& entry) {
    std::vector<std::string> out;
    if (const Lua* added = entry.get("added"))
        for (auto& [i, combo] : added->table) {
            const Lua* held = combo.get("reformers");
            if (!held || held->table.empty()) out.push_back(combo.str("key"));
        }
    return out;
}

// The first control on "Stick: Trigger" that has a keyboard key too; else the first on it.
void readTrigger(const std::wstring& folder, DcsBinding& b) {
    if (!b.triggerKey.empty()) return;
    const Lua bindings = readLua(bindingsFile(folder)), keyboard = readLua(keyboardFile(folder));
    const Lua *buttons = bindings.get("keyDiffs"), *keys = keyboard.get("keyDiffs");
    if (!buttons) return;
    for (auto& [command, entry] : buttons->table) {
        const auto on = plainKeys(entry);
        if (std::find(on.begin(), on.end(), "JOY_BTN11") == on.end()) continue;  // "Stick: Trigger"
        if (b.trigger.empty()) b.trigger = entry.str("name");
        const Lua* same = keys ? keys->get(command.c_str()) : nullptr;
        if (!same) continue;
        for (const std::string& key : plainKeys(*same))
            if (dcsKey(key.c_str())) {
                b.trigger = entry.str("name");
                b.triggerKey = key;
                return;
            }
    }
}

}  // namespace

void DcsWatcher::readLog() {
    const uint64_t before = pos_;
    if (!readFrom(dir_ + L"\\Logs\\dcs.log", pos_, rest_)) return;
    if (pos_ < before) aircraft_.clear();
    size_t start = 0;
    for (size_t nl; (nl = rest_.find('\n', start)) != std::string::npos; start = nl + 1) {
        std::string line = rest_.substr(start, nl - start);
        static constexpr char kSpawn[] = "MissionSpawn:spawnLocalPlayer ";
        if (size_t at = line.find(kSpawn); at != std::string::npos) {
            at = line.find(',', at);
            if (at == std::string::npos) continue;
            aircraft_ = line.substr(at + 1);
            while (!aircraft_.empty() && std::isspace((unsigned char)aircraft_.back())) aircraft_.pop_back();
            flights_++;
        } else if (line.find("Dispatcher (Main): Stop") != std::string::npos) {  // the mission ended
            aircraft_.clear();
            flights_++;
        }
    }
    rest_.erase(0, start);
}

bool DcsWatcher::readBinding(DcsBinding& b) const {
    const std::wstring inputs = dir_ + L"\\Config\\Input\\";
    b.state = DcsBinding::kNotBound;
    try {
        const Profile p = profileFor(inputs, b.aircraft);
        b.profile = p.name;
        for (const std::string& folder : p.folders) {
            readCombos(inputs + wide(folder), b.combos);
            readTrigger(inputs + wide(folder), b);
        }
    } catch (const std::exception&) {
        return false;
    }
    if (!b.combos.empty()) b.state = DcsBinding::kBound;
    for (auto& c : b.combos) {
        if (!b.text.empty()) b.text += ", or ";
        for (auto& m : c.modifiers) b.text += m + " + ";
        b.text += c.button;
    }
    return true;
}

bool DcsWatcher::poll() {
    if (dir_.empty()) dir_ = findDcsDir();
    if (dir_.empty()) return false;
    readLog();
    DcsBinding b;
    b.aircraft = aircraft_;
    if (!aircraft_.empty()) {
        std::vector<uint64_t> stamps;
        const std::wstring inputs = dir_ + L"\\Config\\Input\\";
        for (const std::string& f : profileFor(inputs, aircraft_).folders) {
            stamps.push_back(stamp(bindingsFile(inputs + wide(f))));
            stamps.push_back(stamp(modifiersFile(inputs + wide(f))));
            stamps.push_back(stamp(keyboardFile(inputs + wide(f))));
        }
        if (read_ && stamps == stamps_ && aircraft_ == cur_.aircraft) return false;
        if (!readBinding(b)) return false;
        stamps_ = std::move(stamps);
    }
    read_ = true;
    if (b == cur_) return false;
    cur_ = std::move(b);
    return true;
}

}  // namespace bitxr
