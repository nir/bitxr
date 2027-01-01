#include "config.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <thread>

#include "log.h"
#include "ptt_shared.h"

namespace bitxr {
namespace {

std::string utf8(const wchar_t* s) {
    int len = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string out(len > 0 ? len - 1 : 0, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::string readString(const std::wstring& file, const wchar_t* key, const char* def,
                       const wchar_t* section = L"bitxr") {
    wchar_t buf[512];
    std::wstring wdef(def, def + strlen(def));
    GetPrivateProfileStringW(section, key, wdef.c_str(), buf, 512, file.c_str());
    return utf8(buf);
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

std::vector<std::string> splitList(const std::string& s) {
    std::vector<std::string> out;
    for (size_t start = 0; start <= s.size();) {
        const size_t comma = std::min(s.find(',', start), s.size());
        const std::string item = lower(trim(s.substr(start, comma - start)));
        if (!item.empty()) out.push_back(item);
        start = comma + 1;
    }
    return out;
}

std::string featureList(unsigned features) {
    if (features == kAllFeatures) return "all";
    std::string s;
    for (const FeatureName& f : kFeatureNames)
        if (features & f.feature) s += (s.empty() ? "" : ", ") + std::string(f.name);
    return s.empty() ? "nothing" : s;
}

// [games], a line for each: name=features. An ini from before it has [bitxr] apps, a list of
// names; each had every feature.
void readGames(const std::wstring& file, std::vector<Game>& games) {
    games.clear();
    std::wstring section(16384, L'\0');
    const DWORD len = GetPrivateProfileSectionW(L"games", section.data(), (DWORD)section.size(), file.c_str());
    if (!len) {
        for (const std::string& name : splitList(readString(file, L"apps", "DCS"))) games.push_back({name, kAllFeatures});
        return;
    }
    for (DWORD at = 0; at < len; at += (DWORD)wcslen(&section[at]) + 1) {
        const std::string line = utf8(&section[at]);
        const size_t eq = line.find('=');
        if (line[0] == ';' || eq == std::string::npos) continue;
        Game game{lower(trim(line.substr(0, eq)))};
        if (game.name.empty()) continue;
        for (const std::string& item : splitList(line.substr(eq + 1))) {
            unsigned f = item == "all" ? kAllFeatures : 0;
            for (const FeatureName& n : kFeatureNames)
                if (item == n.name) f = n.feature;
            if (!f) logf("config: [games] %s: unknown feature \"%s\"", game.name.c_str(), item.c_str());
            if ((f & kDcsOnly) && f != kAllFeatures && game.name.find("dcs") == std::string::npos)
                logf("config: [games] %s: %s works only in DCS", game.name.c_str(), item.c_str());
            game.features |= f;
        }
        games.push_back(game);
    }
}

}  // namespace

std::wstring configPath() {
    wchar_t over[MAX_PATH];  // used by tests
    if (GetEnvironmentVariableW(L"BITXR_CONFIG", over, MAX_PATH) > 0) return over;
    return dataDir() + L"\\bitxr.ini";
}

std::wstring pttConfigPath() {
    wchar_t over[MAX_PATH];
    if (GetEnvironmentVariableW(L"BITXR_CONFIG", over, MAX_PATH) > 0) return std::wstring(over) + L".ptt";
    return dataDir() + L"\\push-to-talk.ini";
}

std::wstring keysConfigPath() {
    wchar_t over[MAX_PATH];
    if (GetEnvironmentVariableW(L"BITXR_CONFIG", over, MAX_PATH) > 0) return std::wstring(over) + L".keys";
    return dataDir() + L"\\keyboard.ini";
}

std::wstring eyeConfigPath() {
    wchar_t over[MAX_PATH];
    if (GetEnvironmentVariableW(L"BITXR_CONFIG", over, MAX_PATH) > 0) return std::wstring(over) + L".eye";
    return dataDir() + L"\\eye-tracking.ini";
}

VrsRing parseRing(const std::string& s, VrsRing def) {
    std::string v = lower(trim(s));
    if (v == "1x1" || v == "full") return VrsRing::k1x1;
    if (v == "radial") return VrsRing::kRadial;
    if (v == "1x2") return VrsRing::k1x2;
    if (v == "2x1") return VrsRing::k2x1;
    if (v == "2x2") return VrsRing::k2x2;
    if (v == "4x4") return VrsRing::k4x4;
    if (v == "4x2") return VrsRing::k4x2;
    if (v == "2x4") return VrsRing::k2x4;
    logf("config: unknown rate \"%s\", using default", v.c_str());
    return def;
}

const char* toString(VrsRing r) {
    switch (r) {
        case VrsRing::k1x1: return "1x1";
        case VrsRing::kRadial: return "radial";
        case VrsRing::k1x2: return "1x2";
        case VrsRing::k2x1: return "2x1";
        case VrsRing::k2x2: return "2x2";
        case VrsRing::k4x4: return "4x4";
        case VrsRing::k4x2: return "4x2";
        case VrsRing::k2x4: return "2x4";
    }
    return "?";
}

void carrySettings(const std::wstring& from, const std::wstring& to) {
    static const struct {
        const wchar_t *section, *key;
        const char* def;
    } kKeep[] = {
        // Geometry: the switch and the mask's sliders and rates.
        {L"bitxr", L"vrs", "1"},                   {L"mask.binocular", L"inner_deg", "20"},
        {L"mask.binocular", L"outer_deg", "29"},   {L"mask.binocular", L"edge_deg", "40"},
        {L"mask.binocular", L"center_y_deg", "-13"}, {L"mask.binocular", L"near", "0.35"},
        {L"mask.binocular", L"mid_rate", "2x1"},   {L"mask.binocular", L"far_rate", "2x2"},
        {L"mask.binocular", L"center_x_deg", "0"}, {L"pacing", L"debug", "0"},
        {L"pacing", L"return_immediately", "0"},   {L"pacing", L"max_wait_auto", "0"},
        {L"pacing", L"max_wait_ms", "0"},          {L"effects", L"adaptive_ssao_off", "1"},
        // Field of view: the switch, the sliders, the edges they give and the two edge switches.
        {L"fov", L"on", "0"},                      {L"fov", L"edge_line", "0"},
        {L"fov", L"nose_fix", "0"},
        {L"fov", L"fade_deg", "0"},                {L"fov", L"horizontal", "-1"},
        {L"fov", L"overlap", "0"},                 {L"fov", L"vertical", "0"},
        {L"fov", L"offset_horizontal", "0"},       {L"fov", L"offset_vertical", "0"},
        {L"fov", L"left_eye_left", "0"},           {L"fov", L"left_eye_right", "0"},
        {L"fov", L"left_eye_up", "0"},             {L"fov", L"left_eye_down", "0"},
        {L"fov", L"right_eye_left", "0"},          {L"fov", L"right_eye_right", "0"},
        {L"fov", L"right_eye_up", "0"},            {L"fov", L"right_eye_down", "0"},
    };
    for (const auto& k : kKeep) {
        const std::string was = trim(readString(from, k.key, "", k.section));
        if (was.empty() || was == trim(readString(to, k.key, k.def, k.section))) continue;
        WritePrivateProfileStringW(k.section, k.key, std::wstring(was.begin(), was.end()).c_str(), to.c_str());
    }
}

// The MSI can't copy settings, so it only sets the old file aside.
static void carryAfterMsi(const std::wstring& file) {
    const std::wstring old = file + L".old";
    if (GetFileAttributesW(old.c_str()) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES)
        return;
    carrySettings(old, file);
    MoveFileExW(old.c_str(), (file + L".bak").c_str(), MOVEFILE_REPLACE_EXISTING);
}

Config loadConfig() {
    Config cfg;
    std::wstring file = configPath();
    carryAfterMsi(file);
    if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) {
        logf("config: %ls not found, using defaults", file.c_str());
    }

    cfg.statsIntervalSec = (float)atof(readString(file, L"stats_interval_sec", "0").c_str());

    cfg.vrs = readString(file, L"vrs", "1") != "0";
    // The mask's settings live in [mask.binocular].
    auto maskKey = [&](const wchar_t* key, const char* def) {
        std::string v = trim(readString(file, key, "", L"mask.binocular"));
        return v.empty() ? std::string(def) : v;
    };
    // Angles in degrees. The old fraction keys (inner, outer, center_y: fractions
    // of a Quest 3 view, half-FOV 0.922 in tangents) still work when the degree
    // keys aren't set.
    auto degKey = [&](const wchar_t* key, const wchar_t* oldKey, float oldScale, float def) {
        std::string v = trim(readString(file, key, "", L"mask.binocular"));
        if (!v.empty()) return (float)atof(v.c_str());
        std::string o = trim(readString(file, oldKey, "", L"mask.binocular"));
        if (!o.empty()) return std::atan((float)atof(o.c_str()) * oldScale) * 57.29578f;
        return def;
    };
    cfg.vrsInner = degKey(L"inner_deg", L"inner", 0.922f, 20.0f);
    cfg.vrsOuter = degKey(L"outer_deg", L"outer", 0.922f, 29.0f);
    cfg.vrsMid = parseRing(maskKey(L"mid_rate", "2x1"), VrsRing::k2x1);
    cfg.vrsFar = parseRing(maskKey(L"far_rate", "2x2"), VrsRing::k2x2);
    cfg.vrsEdge = degKey(L"edge_deg", L"edge_deg", 1.0f, 40.0f);
    cfg.vrsEdgeRate = parseRing(maskKey(L"edge_rate", "4x4"), VrsRing::k4x4);
    cfg.vrsCenterY = degKey(L"center_y_deg", L"center_y", 2 * 0.922f, -13.0f);
    cfg.vrsCenterX = (float)atof(readString(file, L"center_x_deg", "0", L"mask.binocular").c_str());
    cfg.vrsNear = (float)atof(maskKey(L"near", "0.35").c_str());
    cfg.vrsRequireDepth = readString(file, L"vrs_require_depth", "1") != "0";
    cfg.vrsArrayTargets = readString(file, L"vrs_array_targets", "1") != "0";
    cfg.vrsDebug = readString(file, L"vrs_debug", "0") != "0";
    cfg.vrsTrace = std::clamp(atoi(readString(file, L"vrs_trace", "0").c_str()), 0, 3);
    cfg.vrsCycle = readString(file, L"vrs_cycle", "0") != "0";
    {
        std::string list = readString(file, L"vrs_skip", "[RG8+RG8+RG8],[RG8+RG8+RG8+RG16F],[RGBA16F] depth=[D24S8],[R8] depth=[D32FS8]");
        size_t p = 0;
        while (p <= list.size()) {
            size_t c = list.find(',', p);
            std::string item = lower(trim(list.substr(p, c == std::string::npos ? std::string::npos : c - p)));
            if (!item.empty()) cfg.vrsSkip.push_back(item);
            if (c == std::string::npos) break;
            p = c + 1;
        }
    }
    cfg.vrsCycleSec = std::clamp((float)atof(readString(file, L"vrs_cycle_sec", "2").c_str()), 0.5f, 30.0f);
    cfg.vrsDebugAlpha = (float)atof(readString(file, L"vrs_debug_alpha", "0.12").c_str());
    cfg.downsample = readString(file, L"downsample", "0") != "0";
    cfg.downsampleScale = (float)atof(readString(file, L"downsample_scale", "0.667").c_str());
    cfg.dumpFrame = atoi(readString(file, L"dump_frame", "0").c_str());
    cfg.ssaoFoveate = readString(file, L"ssao_foveate", "1", L"effects") != "0";
    cfg.ssaoOff = readString(file, L"ssao_off", "0", L"effects") != "0";
    cfg.sslrOff = readString(file, L"sslr_off", "0", L"effects") != "0";
    // The water pass ("X" in the log); its keys were x_foveate / x_off.
    cfg.xFoveate = readString(file, L"water_foveate", readString(file, L"x_foveate", "1", L"effects").c_str(), L"effects") != "0";
    cfg.xOff = readString(file, L"water_off", readString(file, L"x_off", "0", L"effects").c_str(), L"effects") != "0";
    cfg.ssaoShowBorder = readString(file, L"show_border", "0", L"effects") != "0";
    cfg.fxMid = parseRing(trim(readString(file, L"mid_rate", "1x2", L"effects")), VrsRing::k1x2);
    cfg.fxFar = parseRing(trim(readString(file, L"far_rate", "2x2", L"effects")), VrsRing::k2x2);
    cfg.fxEdgeRate = parseRing(trim(readString(file, L"edge_rate", "4x4", L"effects")), VrsRing::k4x4);
    cfg.fxPerfInner = parseRing(trim(readString(file, L"perf_inner_rate", "1x2", L"effects")), VrsRing::k1x2);
    cfg.fxPerfMid = parseRing(trim(readString(file, L"perf_mid_rate", "2x2", L"effects")), VrsRing::k2x2);
    cfg.fxPerfFar = parseRing(trim(readString(file, L"perf_far_rate", "2x4", L"effects")), VrsRing::k2x4);
    // Not set (an ini from before 0.6.5): as edge_rate, which counted here too.
    cfg.fxPerfEdge = parseRing(trim(readString(file, L"perf_edge_rate", toString(cfg.fxEdgeRate), L"effects")), VrsRing::k4x4);
    cfg.fxPerfForce = readString(file, L"perf_force", "0", L"effects") != "0";
    cfg.adaptive = readString(file, L"adaptive", "1", L"effects") != "0";
    // Percent of the frame budget.
    cfg.adaptiveOn =
        std::clamp((float)atof(readString(file, L"adaptive_load_high", "94", L"effects").c_str()), 30.0f, 200.0f) / 100;
    cfg.adaptiveOff = std::clamp((float)atof(readString(file, L"adaptive_load_low", "92", L"effects").c_str()) / 100,
                                 0.2f, cfg.adaptiveOn);
    cfg.adaptiveQuietSec =
        std::clamp((float)atof(readString(file, L"adaptive_quiet_sec", "1", L"effects").c_str()), 0.1f, 30.0f);
    cfg.adaptiveSsaoOff = readString(file, L"adaptive_ssao_off", "1", L"effects") != "0";
    cfg.fovOn = readString(file, L"on", "0", L"fov") != "0";
    for (int e = 0; e < 2; e++)
        for (int k = 0; k < 4; k++) {
            static const wchar_t* keys[2][4] = {{L"left_eye_left", L"left_eye_right", L"left_eye_up", L"left_eye_down"},
                                                {L"right_eye_left", L"right_eye_right", L"right_eye_up", L"right_eye_down"}};
            cfg.fovEdge[e][k] = std::clamp((float)atof(readString(file, keys[e][k], "0", L"fov").c_str()), 0.0f, 89.0f);
        }
    auto deg = [&](const wchar_t* key, const char* def, float lo, float hi) {
        return std::clamp((float)atof(readString(file, key, def, L"fov").c_str()), lo, hi);
    };
    cfg.fovH = deg(L"horizontal", "-1", -1.0f, 178.0f);
    cfg.fovOverlap = deg(L"overlap", "0", 0.0f, 178.0f);
    cfg.fovV = deg(L"vertical", "0", 0.0f, 178.0f);
    cfg.fovOffH = deg(L"offset_horizontal", "0", -45.0f, 45.0f);
    cfg.fovOffV = deg(L"offset_vertical", "0", -45.0f, 45.0f);
    cfg.fovLine = readString(file, L"edge_line", "0", L"fov") != "0";
    cfg.fovNoseFix = readString(file, L"nose_fix", "0", L"fov") != "0";
    // Soft edges: the picture fades to black over this many degrees inside each edge; 0: off.
    cfg.fovSmear = std::clamp((float)atof(readString(file, L"fade_deg", "0", L"fov").c_str()), 0.0f, 5.0f);
    cfg.fovSmearColour = true;
    cfg.fovSmearNarrow = false;
    cfg.fovSmearInside = cfg.fovSmearBlur = cfg.fovSmearBlurEnd = 0;
#if 0
    cfg.fovSmearNarrow = readString(file, L"smear_narrow", "0", L"fov") != "0";
    cfg.fovSmearColour = readString(file, L"smear_colour", "0", L"fov") != "0";
    cfg.fovSmearInside = std::clamp((float)atof(readString(file, L"smear_inside_px", "4", L"fov").c_str()), 0.0f, 32.0f);
    cfg.fovSmearBlurEnd = std::clamp((float)atof(readString(file, L"smear_blur_end", "50", L"fov").c_str()), 0.0f, 100.0f);
    cfg.fovSmearBlur = std::clamp((float)atof(readString(file, L"smear_blur", "50", L"fov").c_str()), 0.0f, 100.0f);
    cfg.fovSmear = std::clamp((float)atof(readString(file, L"smear_deg", "0", L"fov").c_str()), 0.0f, 20.0f);
#endif
    cfg.panelShow = readString(file, L"show", "0", L"panel") != "0";
    cfg.panelMemory = readString(file, L"memory", "0", L"panel") != "0";
    cfg.panelLightsMin = atoi(readString(file, L"lights_size_min", "1560", L"panel").c_str());
    cfg.panelLightsMax = atoi(readString(file, L"lights_size_max", "1570", L"panel").c_str());
    cfg.panelXDeg = std::clamp((float)atof(readString(file, L"x_deg", "-16", L"panel").c_str()), -45.0f, 45.0f);
    cfg.panelYDeg = std::clamp((float)atof(readString(file, L"y_deg", "2", L"panel").c_str()), -45.0f, 45.0f);
    cfg.panelScale = std::clamp((float)atof(readString(file, L"size", "1", L"panel").c_str()), 0.4f, 3.0f);
    cfg.pacingDebug = readString(file, L"debug", "0", L"pacing") != "0";
    cfg.pacingOn = readString(file, L"on", "0", L"pacing") != "0";
    cfg.pacingLive = readString(file, L"live", "0", L"pacing") != "0";
    cfg.pacingRecord = readString(file, L"record", "0", L"pacing") != "0";
    cfg.pacingTrace = readString(file, L"trace", "0", L"pacing") != "0";
    cfg.pacingReturnNow = readString(file, L"return_immediately", "0", L"pacing") != "0";
    cfg.pacingMaxWaitMs = std::clamp((float)atof(readString(file, L"max_wait_ms", "0", L"pacing").c_str()), 0.0f, 10.0f);
    cfg.pacingMaxWaitAuto = readString(file, L"max_wait_auto", "0", L"pacing") != "0";
    cfg.pacingAutoMaxMs = std::clamp((float)atof(readString(file, L"auto_max_ms", "10", L"pacing").c_str()), 0.0f, 20.0f);
    cfg.pacingAutoFall =
        std::clamp((float)atof(readString(file, L"auto_fall_percent", "90", L"pacing").c_str()), 10.0f, 99.0f) / 100;
    cfg.pacingAutoClimbMs =
        std::clamp((float)atof(readString(file, L"auto_climb_ms", "0.5", L"pacing").c_str()), 0.05f, 5.0f);
    cfg.pacingAutoRetrySec =
        std::clamp((float)atof(readString(file, L"auto_retry_sec", "60", L"pacing").c_str()), 2.0f, 3600.0f);
    if (readString(file, L"shifts", "0", L"pacing") != "0") {
        cfg.pacingWaitShiftMs =
            std::clamp((float)atof(readString(file, L"wait_shift_ms", "0", L"pacing").c_str()), -10.0f, 10.0f);
        cfg.pacingDisplayShiftMs =
            std::clamp((float)atof(readString(file, L"display_shift_ms", "0", L"pacing").c_str()), -10.0f, 10.0f);
    }

    const std::wstring eyeFile = eyeConfigPath();  // made by the app with the first change
    cfg.eye = parseEyeSettings([&](const char* key) {
        return readString(eyeFile, std::wstring(key, key + strlen(key)).c_str(), "", L"eye");
    });

    // Made by the app with the first change, with every key in it. No file: no
    // shortcuts. A file from up to 0.8.0 has only the keys that were changed.
    const std::wstring keysFile = keysConfigPath();
    const bool haveKeys = GetFileAttributesW(keysFile.c_str()) != INVALID_FILE_ATTRIBUTES;
    for (int i = 0; i < kKeyActions; i++)
        cfg.hotkeys[i] = parseHotkey(trim(readString(keysFile, kHotkeyIni[i], haveKeys ? kHotkeyLegacy[i] : "", L"keys")));
    // The app doesn't show the keys after kKeysInApp, so one chosen there wins.
    for (int i = kKeysInApp; i < kKeyActions; i++)
        for (int j = 0; j < kKeysInApp; j++)
            if (cfg.hotkeys[i] == cfg.hotkeys[j]) cfg.hotkeys[i] = {};
    for (int h = 0; h < 2; h++) {
        const std::string v = lower(trim(readString(file, h ? L"right" : L"left", "0", L"tilt")));
        cfg.tilt.on[h] = v != "0";
    }
    auto tiltDeg = [&](const wchar_t* key, const char* def, float lo, float hi) {
        return std::clamp((float)atof(readString(file, key, def, L"tilt").c_str()), lo, hi);
    };
    cfg.tilt.rangeDeg = tiltDeg(L"range_deg", "30", 5, 90);
    cfg.tilt.deadZonePct[0] = tiltDeg(L"left_dead_zone_percent", "0", 0, 50);
    cfg.tilt.deadZonePct[1] = tiltDeg(L"right_dead_zone_percent", "0", 0, 50);
    cfg.tilt.switchButton[0] = readString(file, L"left_switch_button", "thumbrest_touch", L"tilt");
    cfg.tilt.switchButton[1] = readString(file, L"right_switch_button", "thumbrest_touch", L"tilt");
    cfg.tilt.triggerFires = atoi(readString(file, L"right_trigger_fires", "1", L"tilt").c_str()) != 0;
    cfg.tilt.switchMs = tiltDeg(L"switch_ms", "500", 0, 5000);
    cfg.tilt.dampeningMs = tiltDeg(L"dampening_ms", "80", 0, 200);
    cfg.tilt.centerForwardDeg[0] = tiltDeg(L"left_center_forward_deg", "10", -90, 90);
    cfg.tilt.centerRightDeg[0] = tiltDeg(L"left_center_right_deg", "0", -90, 90);
    cfg.tilt.centerForwardDeg[1] = tiltDeg(L"right_center_forward_deg", "10", -90, 90);
    cfg.tilt.centerRightDeg[1] = tiltDeg(L"right_center_right_deg", "0", -90, 90);
    const std::wstring pttFile = pttConfigPath();  // made by the app with the first change
    cfg.ptt = readString(pttFile, L"enabled", "0", L"ptt") != "0";
    cfg.pttKey = pttKey(trim(readString(pttFile, L"key", "Space", L"ptt")).c_str()).name;
    // Any aircraft can be in the section, so all its "name=0/1" lines are read.
    std::wstring section(16384, L'\0');
    const DWORD len = GetPrivateProfileSectionW(L"ptt.aircraft", section.data(), (DWORD)section.size(), pttFile.c_str());
    for (DWORD at = 0; at < len; at += (DWORD)wcslen(&section[at]) + 1) {
        std::wstring line = &section[at];
        const size_t eq = line.find(L'=');
        if (line[0] == L';' || eq == std::wstring::npos) continue;
        line.resize(eq);
        const std::string name = trim(utf8(line.c_str()));
        if (!name.empty()) cfg.pttAircraft[name] = readString(pttFile, line.c_str(), "0", L"ptt.aircraft") != "0";
    }

    readGames(file, cfg.games);

    cfg.statsIntervalSec = std::max(cfg.statsIntervalSec, 0.0f);
    cfg.vrsInner = std::clamp(cfg.vrsInner, 0.0f, 80.0f);
    cfg.vrsOuter = std::clamp(cfg.vrsOuter, cfg.vrsInner, 80.0f);
    cfg.vrsEdge = std::clamp(cfg.vrsEdge, cfg.vrsOuter, 90.0f);
    cfg.vrsDebugAlpha = std::clamp(cfg.vrsDebugAlpha, 0.01f, 1.0f);
    cfg.vrsCenterY = std::clamp(cfg.vrsCenterY, -45.0f, 45.0f);
    cfg.vrsCenterX = std::isfinite(cfg.vrsCenterX) ? std::clamp(cfg.vrsCenterX, -45.0f, 45.0f) : 0.0f;
    cfg.downsampleScale = std::clamp(cfg.downsampleScale, 0.25f, 1.0f);
    cfg.vrsNear = std::clamp(cfg.vrsNear, 0.2f, 100.0f);

    std::string games;
    for (const Game& game : cfg.games) games += (games.empty() ? "" : "; ") + game.name + ": " + featureList(game.features);
    logf("config: games %s", games.empty() ? "(none)" : games.c_str());
    logf("config: stats_interval_sec=%.1f", cfg.statsIntervalSec);
    logf("config: fov on=%d left eye %.2f/%.2f/%.2f/%.2f right eye %.2f/%.2f/%.2f/%.2f (left/right/up/down, 0 = headset's)",
         cfg.fovOn, cfg.fovEdge[0][0], cfg.fovEdge[0][1], cfg.fovEdge[0][2], cfg.fovEdge[0][3], cfg.fovEdge[1][0],
         cfg.fovEdge[1][1], cfg.fovEdge[1][2], cfg.fovEdge[1][3]);
    logf("config: vrs=%d inner=%.1fdeg outer=%.1fdeg mid_rate=%s far_rate=%s require_depth=%d array_targets=%d debug=%d debug_alpha=%.2f "
         "center_x=%.1fdeg center_y=%.1fdeg near=%.2f",
         cfg.vrs, cfg.vrsInner, cfg.vrsOuter, toString(cfg.vrsMid), toString(cfg.vrsFar), cfg.vrsRequireDepth, cfg.vrsArrayTargets, cfg.vrsDebug,
         cfg.vrsDebugAlpha, cfg.vrsCenterX, cfg.vrsCenterY, cfg.vrsNear);
    {
        std::string skip;
        for (auto& s : cfg.vrsSkip) skip += (skip.empty() ? "" : ",") + s;
        logf("config: vrs_skip=%s vrs_cycle=%d vrs_cycle_sec=%.1f", skip.empty() ? "(none)" : skip.c_str(), cfg.vrsCycle,
             cfg.vrsCycleSec);
    }
    logf("config: downsample=%d downsample_scale=%.3f dump_frame=%d", cfg.downsample, cfg.downsampleScale,
         cfg.dumpFrame);
    logf("config: ssao_foveate=%d ssao_off=%d water_foveate=%d water_off=%d sslr_off=%d show_border=%d effects rates %s/%s/%s perf %s/%s/%s/%s force=%d adaptive=%d "
         "(load high %.0f%%, low %.0f%%, quiet %.1fs, ssao off %d)",
         cfg.ssaoFoveate, cfg.ssaoOff, cfg.xFoveate, cfg.xOff, cfg.sslrOff, cfg.ssaoShowBorder, toString(cfg.fxMid), toString(cfg.fxFar),
         toString(cfg.fxEdgeRate), toString(cfg.fxPerfInner), toString(cfg.fxPerfMid), toString(cfg.fxPerfFar),
         toString(cfg.fxPerfEdge), cfg.fxPerfForce, cfg.adaptive, 100 * cfg.adaptiveOn,
         100 * cfg.adaptiveOff, cfg.adaptiveQuietSec, cfg.adaptiveSsaoOff);
    logf("config: pacing on=%d live=%d record=%d trace=%d return_immediately=%d max_wait_ms=%.1f max_wait_auto=%d wait_shift_ms=%.1f display_shift_ms=%.1f", cfg.pacingOn,
         cfg.pacingLive, cfg.pacingRecord, cfg.pacingTrace, cfg.pacingReturnNow, cfg.pacingMaxWaitMs,
         cfg.pacingMaxWaitAuto, cfg.pacingWaitShiftMs, cfg.pacingDisplayShiftMs);
    logf("config: panel=%d memory=%d x=%.0fdeg y=%.0fdeg size=%.2f lights_size=%d-%d", cfg.panelShow, cfg.panelMemory,
         cfg.panelXDeg, cfg.panelYDeg, cfg.panelScale, cfg.panelLightsMin, cfg.panelLightsMax);
    std::string eye;
    for (const auto& [key, value] : eyeSettingsKeys(cfg.eye)) eye += std::string(" ") + key + "=" + value;
    logf("config: eye%s", eye.c_str());
    std::string keys;
    for (int i = 0; i < kKeyActions; i++)
        if (cfg.hotkeys[i].bound()) keys += " " + utf8(kHotkeyIni[i]) + "=" + toString(cfg.hotkeys[i]);
    logf("config: keys%s", keys.empty() ? " (none)" : keys.c_str());
    std::string pttOn;
    for (auto& [name, on] : cfg.pttAircraft)
        if (on) pttOn += " " + name;
    logf("config: ptt=%d key=%s aircraft=%s", cfg.ptt, cfg.pttKey.c_str(), pttOn.empty() ? " (none)" : pttOn.c_str());
    return cfg;
}

// ------------------------------------------------------------ live reload

struct ConfigWatcher::Impl {
    std::thread thread;
    HANDLE stopEvent = nullptr;
    std::atomic<uint64_t> generation{0};
    std::mutex mutex;
    Config latest;
    FILETIME lastWrite{}, lastPttWrite{}, lastKeysWrite{}, lastEyeWrite{};
};

namespace {
FILETIME fileWriteTime(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return {};
    return a.ftLastWriteTime;
}
}  // namespace

void ConfigWatcher::start(const Config& initial) {
    if (m_impl) return;
    m_impl = new Impl;
    m_impl->latest = initial;
    m_impl->lastWrite = fileWriteTime(configPath());
    m_impl->lastPttWrite = fileWriteTime(pttConfigPath());
    m_impl->lastKeysWrite = fileWriteTime(keysConfigPath());
    m_impl->lastEyeWrite = fileWriteTime(eyeConfigPath());
    m_impl->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_impl->thread = std::thread([this] { run(); });
}

void ConfigWatcher::stop() {
    if (!m_impl) return;
    SetEvent(m_impl->stopEvent);
    if (m_impl->thread.joinable()) m_impl->thread.join();
    CloseHandle(m_impl->stopEvent);
    delete m_impl;
    m_impl = nullptr;
}

uint64_t ConfigWatcher::generation() const {
    return m_impl ? m_impl->generation.load(std::memory_order_acquire) : 0;
}

Config ConfigWatcher::take() {
    std::lock_guard lock(m_impl->mutex);
    return m_impl->latest;
}

void ConfigWatcher::run() {
    const std::wstring path = configPath(), pttPath = pttConfigPath(), keysPath = keysConfigPath(),
                       eyePath = eyeConfigPath();  // in the same folder
    std::wstring dir = path.substr(0, path.find_last_of(L"\\/"));
    HANDLE change = FindFirstChangeNotificationW(dir.c_str(), FALSE,
                                                 FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME);
    if (change == INVALID_HANDLE_VALUE) {
        logf("config: cannot watch %ls (error %lu); live reload off", dir.c_str(), GetLastError());
        return;
    }
    HANDLE handles[] = {m_impl->stopEvent, change};
    while (WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        // Editors often save in several steps; let the burst settle.
        do {
            FindNextChangeNotification(change);
        } while (WaitForMultipleObjects(2, handles, FALSE, 300) == WAIT_OBJECT_0 + 1);
        if (WaitForSingleObject(m_impl->stopEvent, 0) == WAIT_OBJECT_0) break;

        // The log lives in the same folder, so most wake-ups are log writes: ignore
        // them unless an ini changed.
        const FILETIME t = fileWriteTime(path), pt = fileWriteTime(pttPath), kt = fileWriteTime(keysPath),
                       et = fileWriteTime(eyePath);
        const bool changed = CompareFileTime(&t, &m_impl->lastWrite) != 0;
        const bool pttChanged = CompareFileTime(&pt, &m_impl->lastPttWrite) != 0;
        const bool eyeChanged = CompareFileTime(&et, &m_impl->lastEyeWrite) != 0;
        if (!changed && !pttChanged && !eyeChanged && CompareFileTime(&kt, &m_impl->lastKeysWrite) == 0) continue;
        m_impl->lastWrite = t;
        m_impl->lastPttWrite = pt;
        m_impl->lastKeysWrite = kt;
        m_impl->lastEyeWrite = et;

        logf("config: %ls changed, reloading", (changed ? path : pttChanged ? pttPath : eyeChanged ? eyePath : keysPath).c_str());
        Config cfg = loadConfig();
        {
            std::lock_guard lock(m_impl->mutex);
            m_impl->latest = cfg;
        }
        m_impl->generation.fetch_add(1, std::memory_order_release);
    }
    FindCloseChangeNotification(change);
}

bool isDcs(const std::string& exeName, const std::string& appName) {
    return (lower(exeName) + "\n" + lower(appName)).find("dcs") != std::string::npos;
}

unsigned gameFeatures(const Config& cfg, const std::string& exeName, const std::string& appName) {
    const std::string exe = lower(exeName), app = lower(appName);
    auto in = [&](const std::string& name) {
        return exe.find(name) != std::string::npos || app.find(name) != std::string::npos;
    };
    const unsigned can = isDcs(exeName, appName) ? kAllFeatures : kAllFeatures & ~kDcsOnly;
    for (const Game& game : cfg.games)
        if (game.name != "*" && in(game.name)) return game.features & can;
    for (const Game& game : cfg.games)
        if (game.name == "*") return game.features & can;
    return 0;
}

void keepOnly(Config& c, unsigned features) {
    if (!(features & kCanFov)) c.fovOn = false;
    if (!(features & kCanGeometry)) {
        c.vrs = c.vrsDebug = c.vrsCycle = c.downsample = false;
        c.vrsTrace = 0;
        c.hotkeys[kKeyGeometry] = {};
    }
    if (!(features & kCanEffects)) {
        c.ssaoFoveate = c.ssaoOff = c.xFoveate = c.xOff = c.sslrOff = false;
        c.ssaoShowBorder = c.fxPerfForce = c.adaptive = c.adaptiveSsaoOff = false;
        c.hotkeys[kKeySsaoOff] = c.hotkeys[kKeyEffects] = c.hotkeys[kKeySslrOff] = {};
    }
    if (!(features & kDcsOnly)) c.hotkeys[kKeyEye] = {};
    if (!(features & kCanPacing)) {
        c.pacingOn = c.pacingLive = c.pacingRecord = c.pacingTrace = c.pacingReturnNow = c.pacingMaxWaitAuto = false;
        c.pacingMaxWaitMs = c.pacingWaitShiftMs = c.pacingDisplayShiftMs = 0;
        c.hotkeys[kKeyPacing] = {};
    }
    if (!(features & kCanPushToTalk)) c.ptt = false;
    if (!(features & kCanOverlay)) {
        c.panelShow = false;
        c.hotkeys[kKeyOverlay] = {};
    }
    if (!(features & kCanKeyboard)) c.hotkeys = {};
    if (!(features & kCanThumbstick)) c.tilt.on[0] = c.tilt.on[1] = false;
}

}  // namespace bitxr
