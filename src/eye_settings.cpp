#include "eye_settings.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>

#include "log.h"

namespace bitxr {
namespace {

// Without a comment behind it, and without spaces around it.
std::string valueOnly(std::string s) {
    s = s.substr(0, s.find_first_of(";#"));
    const size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::string shown(float v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%g", v);
    return buf;
}

}  // namespace

EyeSettings parseEyeSettings(const std::function<std::string(const char* key)>& get) {
    EyeSettings s;
    auto read = [&](const char* key, float def, float lo, float hi) {
        const std::string text = valueOnly(get(key));
        if (text.empty()) return def;
        float v = 0;
        const char *begin = text.data() + (text[0] == '+'), *end = text.data() + text.size();
        const auto r = std::from_chars(begin, end, v);
        if (r.ec != std::errc() || r.ptr != end || !std::isfinite(v)) {
            logf("config: eye-tracking.ini: %s=%s is not a number; using the default", key, text.c_str());
            return def;
        }
        return std::clamp(v, lo, hi);
    };
    if (const std::string text = valueOnly(get("tracking")); !text.empty()) {
        s.tracking = text == "1";
        if (text != "0" && text != "1") logf("config: eye-tracking.ini: tracking=%s is neither 0 nor 1; off", text.c_str());
    }
    s.inner = read("inner_deg", s.inner, 0, 80);
    s.outer = read("outer_deg", s.outer, 0, 80);
    s.edge = read("edge_deg", s.edge, 0, 90);
    s.minMove = read("min_move_deg", s.minMove, 0.1f, 10);
    s.updateEvery = (int)std::lround(read("update_every_frames", (float)s.updateEvery, 1, 10));
    s.jumpDeg = read("jump_deg", s.jumpDeg, 1, 45);
    s.holdMs = read("hold_ms", s.holdMs, 0, 5000);
    s.offsetX = read("offset_x_deg", s.offsetX, -20, 20);
    s.offsetY = read("offset_y_deg", s.offsetY, -20, 20);
    s.maxDeg = read("max_deg", s.maxDeg, 5, 60);
    return s;
}

std::vector<std::pair<const char*, std::string>> eyeSettingsKeys(const EyeSettings& s) {
    auto radius = [](float v) { return v < 0 ? std::string() : shown(v); };
    return {{"tracking", s.tracking ? "1" : "0"},
            {"inner_deg", radius(s.inner)},
            {"outer_deg", radius(s.outer)},
            {"edge_deg", radius(s.edge)},
            {"min_move_deg", shown(s.minMove)},
            {"update_every_frames", std::to_string(s.updateEvery)},
            {"jump_deg", shown(s.jumpDeg)},
            {"hold_ms", shown(s.holdMs)},
            {"offset_x_deg", shown(s.offsetX)},
            {"offset_y_deg", shown(s.offsetY)},
            {"max_deg", shown(s.maxDeg)}};
}

}  // namespace bitxr
