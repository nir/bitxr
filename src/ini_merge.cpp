#include "ini_merge.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <set>

#include "config.h"

namespace bitxr {
namespace {

std::string trimmed(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char)s[a])) a++;
    while (b > a && isspace((unsigned char)s[b - 1])) b--;
    return s.substr(a, b - a);
}

std::string lowered(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

struct Line {
    enum Kind { kOther, kSection, kKey } kind = kOther;
    std::string raw, section, key, value;  // section: the one it is in, or starts
};

// As Windows reads an ini: names in any case, ; starts a comment line.
std::vector<Line> parse(const std::string& text) {
    std::vector<Line> out;
    std::string section;
    size_t pos = text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        Line l;
        l.raw = text.substr(pos, end - pos);
        pos = end + 1;
        while (!l.raw.empty() && l.raw.back() == '\r') l.raw.pop_back();
        const std::string t = trimmed(l.raw);
        const size_t close = t.find(']'), eq = t.find('=');
        if (!t.empty() && t[0] == '[' && close != std::string::npos) {
            l.kind = Line::kSection;
            section = trimmed(t.substr(1, close - 1));
        } else if (!t.empty() && t[0] != ';' && eq != std::string::npos && eq > 0) {
            l.kind = Line::kKey;
            l.key = trimmed(t.substr(0, eq));
            l.value = trimmed(t.substr(eq + 1));
        }
        l.section = section;
        out.push_back(l);
    }
    return out;
}

using Id = std::pair<std::string, std::string>;
Id idOf(const Line& l) { return {lowered(l.section), lowered(l.key)}; }

// The first of a repeated key counts, as for Windows.
std::map<Id, std::string> values(const std::vector<Line>& lines) {
    std::map<Id, std::string> m;
    for (const Line& l : lines)
        if (l.kind == Line::kKey) m.emplace(idOf(l), l.value);
    return m;
}

// 1 and 1.0 are the same value: the app writes numbers its own way.
bool same(const std::string& a, const std::string& b) {
    if (lowered(a) == lowered(b)) return true;
    char *ea = nullptr, *eb = nullptr;
    const double x = strtod(a.c_str(), &ea), y = strtod(b.c_str(), &eb);
    return !a.empty() && !b.empty() && !*ea && !*eb && x == y;
}

std::string show(const Line& l, const std::string& value) { return "[" + l.section + "] " + l.key + "=" + value; }

// The water pass's keys had other names in 0.4.0.
void renameOldKeys(std::vector<Line>& lines) {
    const auto have = values(lines);
    for (Line& l : lines) {
        if (l.kind != Line::kKey || lowered(l.section) != "effects") continue;
        for (const auto& [from, to] : {std::pair{"x_foveate", "water_foveate"}, std::pair{"x_off", "water_off"}})
            if (lowered(l.key) == from && !have.count({"effects", to})) l.key = to;
    }
}

// [tilt] dead_zone_percent became one for each thumbstick.
void splitDeadZone(std::vector<Line>& lines) {
    const auto have = values(lines);
    std::vector<Line> out;
    for (const Line& l : lines) {
        if (l.kind != Line::kKey || idOf(l) != Id{"tilt", "dead_zone_percent"}) {
            out.push_back(l);
            continue;
        }
        for (const char* key : {"left_dead_zone_percent", "right_dead_zone_percent"}) {
            if (have.count({"tilt", key})) continue;
            out.push_back(l);
            out.back().key = key;
        }
    }
    lines = out;
}

// [bitxr] apps, a list of names, became [games], a line for each. Each name keeps every feature.
void appsToGames(std::vector<Line>& lines) {
    const auto have = values(lines);
    const auto apps = have.find({"bitxr", "apps"});
    if (apps == have.end()) return;
    std::erase_if(lines, [](const Line& l) { return l.kind == Line::kKey && idOf(l) == Id{"bitxr", "apps"}; });
    for (const Line& l : lines)
        if (lowered(l.section) == "games") return;
    auto add = [&](const std::string& name, const char* features) {
        Line l;
        l.kind = Line::kKey;
        l.section = "games";
        l.key = name;
        l.value = features;
        lines.push_back(l);
    };
    bool dcs = false;
    for (size_t start = 0; start <= apps->second.size();) {
        const size_t comma = std::min(apps->second.find(',', start), apps->second.size());
        const std::string name = lowered(trimmed(apps->second.substr(start, comma - start)));
        start = comma + 1;
        if (name.empty()) continue;
        dcs |= name == "*" || name.find("dcs") != std::string::npos;
        if (name.find("dcs") == std::string::npos) add(name, "all");
    }
    add("dcs", dcs ? "all" : "");
}

bool readFile(const std::wstring& path, std::string& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart < (4 << 20);
    if (ok) {
        out.resize((size_t)size.QuadPart);
        DWORD got = 0;
        ok = out.empty() || (ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size());
    }
    CloseHandle(f);
    return ok;
}

// Whole or not at all: written next to it, then swapped in.
bool writeFile(const std::wstring& path, const std::string& data) {
    const std::wstring tmp = path + L".new";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(f, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size();
    ok = FlushFileBuffers(f) && ok;
    CloseHandle(f);
    ok = ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

bool exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::string withoutCr(std::string s) {
    s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
    return s;
}

}  // namespace

IniMerge mergeIni(const std::string& user, const std::string* base, const std::string& example) {
    IniMerge r;
    std::vector<Line> mine = parse(user), old = base ? parse(*base) : std::vector<Line>();
    renameOldKeys(mine);
    renameOldKeys(old);
    splitDeadZone(mine);
    splitDeadZone(old);
    appsToGames(mine);
    appsToGames(old);
    std::vector<Line> out = parse(example);
    const auto was = values(mine), before = values(old), now = values(out);

    for (Line& l : out) {
        if (l.kind != Line::kKey) continue;
        const auto u = was.find(idOf(l)), b = before.find(idOf(l));
        if (u == was.end()) {
            r.added.push_back(show(l, l.value));
        } else if (same(u->second, l.value)) {
            // nothing to choose
        } else if (b != before.end() && same(u->second, b->second)) {
            r.updated.push_back(show(l, l.value) + " (was " + u->second + ")");
        } else {
            r.kept.push_back(show(l, u->second) + " (default " + l.value + ")");
            l.value = u->second;
            l.raw = l.key + "=" + l.value;
        }
    }

    // The user's keys that the example doesn't have: dropped if the old one had
    // them, else kept, at the end of their section.
    std::set<Id> done;
    for (const Line& l : mine) {
        if (l.kind != Line::kKey || now.count(idOf(l)) || !done.insert(idOf(l)).second) continue;
        if (before.count(idOf(l))) {
            r.dropped.push_back(show(l, l.value));
            continue;
        }
        r.kept.push_back(show(l, l.value));
        size_t at = 0;
        for (size_t i = 0; i < out.size(); i++)
            if (out[i].kind != Line::kOther && lowered(out[i].section) == lowered(l.section)) at = i + 1;
        Line add = l;
        add.raw = l.key + "=" + l.value;
        if (!at && !l.section.empty()) {
            Line blank, head;
            head.kind = Line::kSection;
            head.section = l.section;
            head.raw = "[" + l.section + "]";
            out.push_back(blank);
            out.push_back(head);
            at = out.size();
        }
        out.insert(out.begin() + at, add);
    }

    for (const Line& l : out) r.text += l.raw + "\r\n";
    return r;
}

std::vector<std::string> updateIni(const std::wstring& exampleDir) {
    std::wstring from = exampleDir + L"\\bitxr.ini.example";
    wchar_t over[MAX_PATH];
    if (GetEnvironmentVariableW(L"BITXR_INI_EXAMPLE", over, MAX_PATH) > 0) from = over;
    else if (GetEnvironmentVariableW(L"BITXR_CONFIG", over, MAX_PATH) > 0) return {};

    // DCS and the settings app may start together.
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\BitXR.IniMerge");
    if (mutex) {
        const DWORD w = WaitForSingleObject(mutex, 3000);
        if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
            CloseHandle(mutex);
            return {};
        }
    }
    std::vector<std::string> log;
    const std::wstring ini = configPath(), basePath = ini + L".base";
    std::string example, base, user;
    const bool haveExample = readFile(from, example) && !example.empty();  // none with a BitXR before this
    const bool haveBase = readFile(basePath, base);
    const bool haveIni = exists(ini);
    if (!haveExample) {
    } else if (!haveIni) {
        if (writeFile(ini, example) && writeFile(basePath, example))
            log.push_back("settings: bitxr.ini created from the example");
        else
            log.push_back("settings: couldn't create bitxr.ini");
    } else if (haveBase && withoutCr(base) == withoutCr(example)) {
    } else if (!readFile(ini, user)) {
        log.push_back("settings: couldn't read bitxr.ini to update it");
    } else if (user.find('\0') != std::string::npos) {
        log.push_back("settings: bitxr.ini is saved as UTF-16, so it isn't updated; save it as UTF-8 or ANSI");
    } else {
        const IniMerge m = mergeIni(user, haveBase ? &base : nullptr, example);
        // In this order, so that a merge cut short is only done again.
        if (CopyFileW(ini.c_str(), (ini + L".bak").c_str(), FALSE) && writeFile(ini, m.text) &&
            writeFile(basePath, example)) {
            char head[160];
            snprintf(head, sizeof(head),
                     "settings: bitxr.ini updated to the new example: %zu added, %zu updated, %zu of yours kept, %zu dropped",
                     m.added.size(), m.updated.size(), m.kept.size(), m.dropped.size());
            log.push_back(head);
            for (const auto& s : m.added) log.push_back("settings: added   " + s);
            for (const auto& s : m.updated) log.push_back("settings: updated " + s);
            for (const auto& s : m.kept) log.push_back("settings: kept    " + s);
            for (const auto& s : m.dropped) log.push_back("settings: dropped " + s);
        } else {
            log.push_back("settings: couldn't write bitxr.ini to update it");
        }
    }
    if (mutex) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
    return log;
}

}  // namespace bitxr
