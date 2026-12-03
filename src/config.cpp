#include "config.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>

#include "log.h"

namespace oxring {
namespace {

std::string readString(const std::wstring& file, const wchar_t* key, const char* def) {
    wchar_t buf[512];
    std::wstring wdef(def, def + strlen(def));
    GetPrivateProfileStringW(L"oxring", key, wdef.c_str(), buf, 512, file.c_str());
    int len = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
    std::string out(len > 0 ? len - 1 : 0, '\0');
    WideCharToMultiByte(CP_UTF8, 0, buf, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::string trim(std::string s) {
    auto ws = [](unsigned char c) { return std::isspace(c); };
    s.erase(s.begin(), std::find_if_not(s.begin(), s.end(), ws));
    s.erase(std::find_if_not(s.rbegin(), s.rend(), ws).base(), s.end());
    return s;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

}  // namespace

Config loadConfig() {
    Config cfg;
    std::wstring file = dataDir() + L"\\oxring.ini";
    wchar_t over[MAX_PATH];  // used by tests
    if (GetEnvironmentVariableW(L"OXRING_CONFIG", over, MAX_PATH) > 0) file = over;
    if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) {
        logf("config: %ls not found, using defaults", file.c_str());
    }

    cfg.enabled = readString(file, L"enabled", "1") != "0";
    cfg.renderScale = (float)atof(readString(file, L"render_scale", "0.6667").c_str());
    cfg.renderWidth = (unsigned)atoi(readString(file, L"render_width", "0").c_str());
    cfg.renderHeight = (unsigned)atoi(readString(file, L"render_height", "0").c_str());
    cfg.outputScale = (float)atof(readString(file, L"output_scale", "1.0").c_str());
    cfg.sharpness = (float)atof(readString(file, L"sharpness", "0.4").c_str());
    cfg.statsIntervalSec = (float)atof(readString(file, L"stats_interval_sec", "0").c_str());

    cfg.apps.clear();
    std::string apps = readString(file, L"apps", "DCS");
    size_t start = 0;
    while (start <= apps.size()) {
        size_t comma = apps.find(',', start);
        if (comma == std::string::npos) comma = apps.size();
        std::string item = trim(apps.substr(start, comma - start));
        if (!item.empty()) cfg.apps.push_back(lower(item));
        start = comma + 1;
    }

    cfg.renderScale = std::clamp(cfg.renderScale, 0.25f, 1.0f);
    cfg.outputScale = std::clamp(cfg.outputScale, 0.25f, 2.0f);
    cfg.sharpness = std::clamp(cfg.sharpness, 0.0f, 1.0f);
    cfg.statsIntervalSec = std::max(cfg.statsIntervalSec, 0.0f);

    logf("config: enabled=%d apps=%s render_scale=%.3f render=%ux%u output_scale=%.3f sharpness=%.2f "
         "stats_interval_sec=%.1f",
         cfg.enabled, apps.c_str(), cfg.renderScale, cfg.renderWidth, cfg.renderHeight,
         cfg.outputScale, cfg.sharpness, cfg.statsIntervalSec);
    return cfg;
}

bool appMatches(const Config& cfg, const std::string& exeName, const std::string& appName) {
    std::string exe = lower(exeName), app = lower(appName);
    for (const auto& pattern : cfg.apps) {
        if (pattern == "*") return true;
        if (exe.find(pattern) != std::string::npos || app.find(pattern) != std::string::npos) return true;
    }
    return false;
}

}  // namespace oxring
